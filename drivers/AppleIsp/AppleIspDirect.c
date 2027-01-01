/* SPDX-License-Identifier: MIT */
/*
 * AppleIspDirect.c -- Shared direct-hardware Apple Silicon ISP runtime.
 *
 * Implements the common logging, PMGR, live ADT snapshot, setfile loader,
 * chunked DMA surface allocator, mailbox/IPC ring servicing, CISP CommandSend,
 * and AVStream buffer management shared across ISP15 (T6031) and ISP17a (T8142).
 */

#include "AppleIsp.h"

/* ----------------------------------------------------- Backend Registry */

const NTASI_ISP_DIRECT_BACKEND *
AppleIspDirectBackendForKind(_In_ APPLE_ISP_BACKEND_KIND Kind)
{
    switch (Kind) {
    case APPLE_ISP_BACKEND_DIRECT_T6030:
        return &g_AppleIspBackendT6030;
    case APPLE_ISP_BACKEND_DIRECT_T6031:
        return &g_AppleIspBackendT6031;
    case APPLE_ISP_BACKEND_DIRECT_T6034:
        return &g_AppleIspBackendT6034;
    case APPLE_ISP_BACKEND_DIRECT_T6050:
        return &g_AppleIspBackendT6050;
    case APPLE_ISP_BACKEND_DIRECT_T8142:
        return &g_AppleIspBackendT8142;
    default:
        return NULL;
    }
}

VOID
AppleIspDirectResolveRoute(_In_opt_ PCM_RESOURCE_LIST Translated,
                           _Out_ APPLE_ISP_ADT_DECISION *OutDecision)
{
    uint64_t memBases[16];
    uint64_t memLens[16];
    uint32_t memCount = 0u;
    APPLE_ISP_ADT_MMIO adtMmio;
    int adtOk = 0;

    RtlZeroMemory(memBases, sizeof(memBases));
    RtlZeroMemory(memLens, sizeof(memLens));
    RtlZeroMemory(&adtMmio, sizeof(adtMmio));

    if (Translated != NULL && Translated->Count > 0u) {
        PCM_PARTIAL_RESOURCE_LIST partial = &Translated->List[0].PartialResourceList;
        for (ULONG i = 0u; i < partial->Count; ++i) {
            PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &partial->PartialDescriptors[i];
            if (d->Type == CmResourceTypeMemory ||
                d->Type == CmResourceTypeMemoryLarge) {
                ULONGLONG start64 = 0ULL;
                ULONGLONG len64 = RtlCmDecodeMemIoResource(d, &start64);
                if (memCount < RTL_NUMBER_OF(memBases)) {
                    memBases[memCount] = start64;
                    memLens[memCount] = len64;
                }
                memCount++;
            }
        }
    }

#if defined(_M_ARM64) || defined(__aarch64__)
    {
        APPLE_ADT_WIN_MAP adtMap;
        if (AppleAdtWinMapLive(&adtMap)) {
            adtOk = AppleIspAdtQueryMmio(adtMap.Bytes, adtMap.Size, &adtMmio);
            AppleAdtWinUnmap(&adtMap);
        }
    }
#endif

    AppleIspAdtResolveBackend(
        adtOk,
        adtOk ? &adtMmio : NULL,
        memCount ? memBases : NULL,
        memCount ? memLens : NULL,
        memCount,
        OutDecision);
}

const NTASI_ISP_DIRECT_BACKEND *
AppleIspDirectDetectBackend(_In_opt_ PCM_RESOURCE_LIST Translated)
{
    APPLE_ISP_ADT_DECISION route;
    AppleIspDirectResolveRoute(Translated, &route);
    return AppleIspDirectBackendForKind(route.Backend);
}

/* ----------------------------------------------------- Rolling FwLog Ring */

VOID AppleIspDirectLogAppend(_Inout_ APPLE_ISP_DIRECT_STATE *S,
                             _In_reads_bytes_(Len) const CHAR *Text,
                             _In_ ULONG Len)
{
    if (!Text || Len == 0u)
        return;
    for (ULONG i = 0; i < Len; ++i) {
        CHAR c = Text[i];
        if (c == '\0')
            continue;
        if (S->FwLogLen + 1u >= NTASI_ISP_DIRECT_FWLOG_MAX) {
            const ULONG keep = NTASI_ISP_DIRECT_FWLOG_MAX / 2u;
            RtlMoveMemory(S->FwLog, S->FwLog + (S->FwLogLen - keep), keep);
            S->FwLogLen = keep;
        }
        S->FwLog[S->FwLogLen++] = c;
    }
    S->FwLog[S->FwLogLen] = '\0';
}

VOID AppleIspDirectLogStr(_Inout_ APPLE_ISP_DIRECT_STATE *S, _In_z_ const CHAR *Str)
{
    ULONG n = 0;
    while (Str[n] != '\0')
        ++n;
    AppleIspDirectLogAppend(S, Str, n);
}

VOID AppleIspDirectLogHex(_Inout_ APPLE_ISP_DIRECT_STATE *S, _In_ ULONGLONG Val)
{
    static const CHAR hex[] = "0123456789abcdef";
    CHAR buf[17];
    ULONG n = 0;
    if (Val == 0ULL) {
        buf[n++] = '0';
    } else {
        CHAR tmp[16];
        ULONG k = 0;
        while (Val != 0ULL && k < 16u) {
            tmp[k++] = hex[Val & 0xfu];
            Val >>= 4;
        }
        while (k > 0u)
            buf[n++] = tmp[--k];
    }
    AppleIspDirectLogAppend(S, buf, n);
}

VOID AppleIspDirectLogTagHex(_Inout_ PNTASI_ISP_DEVICE Device,
                             _In_z_ const CHAR *Tag,
                             _In_ ULONGLONG Val)
{
    if (!Device || !Device->Backend)
        return;
    AppleIspDirectLogStr(&Device->Direct, Tag);
    AppleIspDirectLogHex(&Device->Direct, Val);
}

/* ----------------------------------------------------- MMIO / PMGR / GPIO */

PUCHAR AppleIspDirectMapPa(_In_ PHYSICAL_ADDRESS Pa, _In_ SIZE_T Len)
{
    return (PUCHAR)MmMapIoSpaceEx(Pa, Len, PAGE_READWRITE | PAGE_NOCACHE);
}

PUCHAR AppleIspDirectMapPhys(_In_ ULONGLONG Phys, _In_ SIZE_T Len)
{
    PHYSICAL_ADDRESS pa;
    pa.QuadPart = (LONGLONG)Phys;
    return AppleIspDirectMapPa(pa, Len);
}

NTSTATUS AppleIspDirectPmgrSet(_In_z_ const CHAR *Tag,
                               _In_ PUCHAR Base,
                               _In_ ULONG Offset,
                               _In_ ULONG Target)
{
    ULONG val = AppleIspRd32(Base, Offset);
    val = (val & ~0x0fu) | (Target & 0x0fu);
    AppleIspWr32(Base, Offset, val);

    for (ULONG i = 0; i < 2000u; ++i) {
        val = AppleIspRd32(Base, Offset);
        if (((val >> 4) & 0x0fu) == (Target & 0x0fu))
            return STATUS_SUCCESS;
        KeStallExecutionProcessor(10);
    }
    NTASI_ISP_ERR("%s PMGR+%04lx failed target %lu (reg=%08lx)", Tag, Offset, Target, val);
    return STATUS_DEVICE_POWER_FAILURE;
}

static VOID DirectSubDomainsGate(_In_z_ const CHAR *Tag,
                                 _In_ PUCHAR Pmgr,
                                 _In_reads_(Count) const ULONG *Domains,
                                 _In_ ULONG Count)
{
    for (ULONG i = Count; i > 0u; --i)
        (VOID)AppleIspDirectPmgrSet(Tag, Pmgr, Domains[i - 1u], NTASI_ISP_PMGR_PS_PWRGATE);
}

NTSTATUS AppleIspDirectSubDomainsUp(_Inout_ PNTASI_ISP_DEVICE Device,
                                    _In_z_ const CHAR *Tag,
                                    _In_ PUCHAR Pmgr,
                                    _In_reads_(Count) const ULONG *Domains,
                                    _In_ ULONG Count)
{
    for (ULONG i = 0; i < Count; ++i) {
        NTSTATUS st = AppleIspDirectPmgrSet(Tag, Pmgr, Domains[i], NTASI_ISP_PMGR_PS_ACTIVE);
        if (!NT_SUCCESS(st)) {
            DirectSubDomainsGate(Tag, Pmgr, Domains, i + 1u);
            return st;
        }
    }
    Device->Direct.PmgrSubUp = TRUE;
    return STATUS_SUCCESS;
}

VOID AppleIspDirectSubDomainsDown(_Inout_ PNTASI_ISP_DEVICE Device,
                                  _In_z_ const CHAR *Tag,
                                  _In_ PUCHAR Pmgr,
                                  _In_reads_(Count) const ULONG *Domains,
                                  _In_ ULONG Count)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;
    KIRQL irql;

    if (!s->PmgrSubUp || Pmgr == NULL)
        return;

    /*
     * Say the registers are gone before they are.  The service thread reads the
     * mailbox under CommandLock (it keeps running through a cold restart) and
     * the ISR reads it under the interrupt's lock; either one touching a gated
     * mailbox is an SError.
     */
    (VOID)KeWaitForSingleObject(&Device->CommandLock, Executive, KernelMode, FALSE, NULL);
    if (Device->InterruptConnected) {
        irql = KeAcquireInterruptSpinLock(Device->Interrupt);
        s->PmgrSubUp = FALSE;
        KeReleaseInterruptSpinLock(Device->Interrupt, irql);
    } else {
        s->PmgrSubUp = FALSE;
    }
    (VOID)KeReleaseMutex(&Device->CommandLock, FALSE);

    DirectSubDomainsGate(Tag, Pmgr, Domains, Count);
}

NTSTATUS AppleIspDirectPollGpio(_In_z_ const CHAR *Tag,
                                _In_ PUCHAR Gpio,
                                _In_ ULONG Idx,
                                _In_ ULONG Want,
                                _In_ ULONG Ms)
{
    for (ULONG i = 0; i < Ms; ++i) {
        if (AppleIspRd32(Gpio, Idx * 4u) == Want)
            return STATUS_SUCCESS;
        AppleIspDelayMs(1);
    }
    NTASI_ISP_ERR("%s gpio[%lu]=0x%08lx want=0x%08lx", Tag, Idx, AppleIspRd32(Gpio, Idx * 4u), Want);
    return STATUS_IO_TIMEOUT;
}

/* ----------------------------------------------------- Live ADT & Setfile */

NTSTATUS AppleIspDirectLoadAdtAndSnapshot(_Inout_ PNTASI_ISP_DEVICE Device)
{
    const NTASI_ISP_DIRECT_BACKEND *b = Device->Backend;
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;
    APPLE_ADT_WIN_MAP adt;

    if (s->Adt.Valid && s->Adt.IspFound && s->PristineData != NULL)
        return STATUS_SUCCESS;

    /* ARM64: map EL2 ADT cacheable (PAGE_READONLY) with PARange-aware PA */
    if (!AppleAdtWinMapForChip(b->ChipId, &adt)) {
        NTASI_ISP_ERR("%s: failed to map Aura EL2 ADT", b->Name);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(&s->Adt, sizeof(s->Adt));
    int ok = AppleAdtParseBuffer(adt.Bytes, adt.Size, adt.PhysAddr, &s->Adt);
    AppleAdtWinUnmap(&adt);

    if (!ok || !s->Adt.Valid || !s->Adt.IspFound) {
        NTASI_ISP_ERR("%s: live ADT missing /arm-io/isp0 segment-ranges", b->Name);
        AppleIspDirectLogStr(s, "ADT_MISSING\n");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    if (s->Adt.IspPlatformId == 0u)
        s->Adt.IspPlatformId = b->DefaultPlatformId;

    Device->Telemetry.FirmwareMappingChecked = 1u;
    Device->Telemetry.ExpectedIova0Physical = s->Adt.IspText.Phys;
    Device->Telemetry.InheritedIova0Physical = s->Adt.IspText.Phys;
    Device->Telemetry.FirmwareMappingIntact = 1u;

    /* Map and snapshot pristine __DATA so repeated boots always start cleanly */
    if (s->FwDataMap == NULL) {
        PHYSICAL_ADDRESS dataPa;
        dataPa.QuadPart = (LONGLONG)s->Adt.IspData.Phys;
        s->FwDataMapSize = (SIZE_T)s->Adt.IspData.Size;
        s->FwDataMap = (PUCHAR)MmMapIoSpaceEx(dataPa, s->FwDataMapSize,
                                              PAGE_READWRITE | PAGE_WRITECOMBINE);
        if (s->FwDataMap == NULL)
            return STATUS_INSUFFICIENT_RESOURCES;
    }
    if (s->PristineData == NULL) {
        s->PristineDataSize = s->FwDataMapSize;
        s->PristineData = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                                  s->PristineDataSize,
                                                  NTASI_ISP_POOL_TAG);
        if (s->PristineData == NULL)
            return STATUS_INSUFFICIENT_RESOURCES;
        RtlCopyMemory(s->PristineData, s->FwDataMap, s->PristineDataSize);
    }

    AppleIspDirectLogStr(s, "ADT plat=0x"); AppleIspDirectLogHex(s, s->Adt.IspPlatformId);
    AppleIspDirectLogStr(s, " T=0x"); AppleIspDirectLogHex(s, s->Adt.IspText.Phys);
    AppleIspDirectLogStr(s, "+0x"); AppleIspDirectLogHex(s, s->Adt.IspText.Size);
    AppleIspDirectLogStr(s, " D=0x"); AppleIspDirectLogHex(s, s->Adt.IspData.Phys);
    AppleIspDirectLogStr(s, "+0x"); AppleIspDirectLogHex(s, s->Adt.IspData.Size);
    AppleIspDirectLogStr(s, " dapf=0x"); AppleIspDirectLogHex(s, s->Adt.IspDapfCount);
    AppleIspDirectLogStr(s, "\n");
    return STATUS_SUCCESS;
}

NTSTATUS AppleIspDirectReadSetfileFromDisk(_In_ PNTASI_ISP_DEVICE Device,
                                           _In_reads_(PathCount) const PCWSTR *Paths,
                                           _In_ ULONG PathCount,
                                           _In_ NTASI_ISP_SETFILE_VALIDATE_FN Validate,
                                           _In_opt_ NTASI_ISP_SETFILE_FIXUP_FN Fixup,
                                           _Out_ ULONG *OutSize)
{
    NTSTATUS lastStatus = STATUS_OBJECT_NAME_NOT_FOUND;

    *OutSize = 0u;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL || !Device->DataSurface.Virtual ||
        Device->DataSurface.Size < NTASI_ISP_SETFILE_MIN_SIZE)
        return STATUS_INVALID_DEVICE_STATE;

    for (ULONG i = 0u; i < PathCount; ++i) {
        UNICODE_STRING path;
        OBJECT_ATTRIBUTES oa;
        IO_STATUS_BLOCK iosb;
        FILE_STANDARD_INFORMATION fsi;
        HANDLE hFile = NULL;
        NTSTATUS st;
        ULONG fileBytes;

        RtlInitUnicodeString(&path, Paths[i]);
        InitializeObjectAttributes(&oa, &path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);

        st = ZwCreateFile(&hFile,
                          GENERIC_READ | SYNCHRONIZE,
                          &oa,
                          &iosb,
                          NULL,
                          FILE_ATTRIBUTE_NORMAL,
                          FILE_SHARE_READ,
                          FILE_OPEN,
                          FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT,
                          NULL,
                          0u);
        if (!NT_SUCCESS(st)) {
            lastStatus = st;
            continue;
        }

        RtlZeroMemory(&fsi, sizeof(fsi));
        st = ZwQueryInformationFile(hFile, &iosb, &fsi, sizeof(fsi), FileStandardInformation);
        if (!NT_SUCCESS(st)) {
            ZwClose(hFile);
            lastStatus = st;
            continue;
        }

        if (fsi.EndOfFile.QuadPart < (LONGLONG)NTASI_ISP_SETFILE_MIN_SIZE ||
            (ULONGLONG)fsi.EndOfFile.QuadPart > (ULONGLONG)Device->DataSurface.Size) {
            ZwClose(hFile);
            lastStatus = STATUS_INVALID_BUFFER_SIZE;
            continue;
        }

        fileBytes = (ULONG)fsi.EndOfFile.QuadPart;
        RtlZeroMemory(Device->DataSurface.Virtual, (SIZE_T)Device->DataSurface.Size);
        st = ZwReadFile(hFile, NULL, NULL, NULL, &iosb,
                        Device->DataSurface.Virtual, fileBytes, NULL, NULL);
        ZwClose(hFile);
        if (!NT_SUCCESS(st) || iosb.Information != fileBytes) {
            lastStatus = NT_SUCCESS(st) ? STATUS_END_OF_FILE : st;
            continue;
        }

        if (Validate && !Validate((const uint8_t *)Device->DataSurface.Virtual, fileBytes)) {
            NTASI_ISP_ERR("%s setfile candidate %lu rejected (bad magic)", Device->Backend->Name, i);
            lastStatus = STATUS_INVALID_IMAGE_FORMAT;
            continue;
        }

        if (Fixup)
            Fixup((uint8_t *)Device->DataSurface.Virtual, fileBytes);

        *OutSize = fileBytes;
        return STATUS_SUCCESS;
    }

    return lastStatus;
}

/* ----------------------------------------------------- DART Table & Chunks */

NTSTATUS AppleIspDirectDartAllocTable(_Out_ PVOID *OutAlloc,
                                      _Out_ volatile ULONGLONG **OutTable,
                                      _Out_ ULONGLONG *OutPhys)
{
    PHYSICAL_ADDRESS low, high, bound;
    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)((1ULL << 42) - 1ULL);
    bound.QuadPart = 0;

    PVOID raw = MmAllocateContiguousMemorySpecifyCache(
        NTASI_ISP_DART_PAGE_SIZE * 2u, low, high, bound, MmNonCached);
    if (!raw)
        return STATUS_INSUFFICIENT_RESOURCES;

    PHYSICAL_ADDRESS pa = MmGetPhysicalAddress(raw);
    ULONGLONG alignedPa = AppleIspAlignUp((ULONGLONG)pa.QuadPart, NTASI_ISP_DART_PAGE_SIZE);
    SIZE_T delta = (SIZE_T)(alignedPa - (ULONGLONG)pa.QuadPart);
    volatile ULONGLONG *tbl = (volatile ULONGLONG *)((PUCHAR)raw + delta);
    RtlZeroMemory((PVOID)tbl, NTASI_ISP_DART_PAGE_SIZE);

    *OutAlloc = raw;
    *OutTable = tbl;
    *OutPhys = alignedPa;
    return STATUS_SUCCESS;
}

VOID AppleIspDirectFreeChunkList(_Inout_ APPLE_ISP_CHUNK_LIST *List)
{
    if (!List)
        return;
    for (ULONG i = 0; i < List->Count; ++i) {
        if (List->Alloc && List->Alloc[i])
            MmFreeContiguousMemorySpecifyCache(List->Alloc[i], List->AllocSize[i], MmCached);
    }
    if (List->Alloc)
        ExFreePoolWithTag(List->Alloc, NTASI_ISP_POOL_TAG);
    if (List->AllocSize)
        ExFreePoolWithTag(List->AllocSize, NTASI_ISP_POOL_TAG);
    if (List->Phys)
        ExFreePoolWithTag(List->Phys, NTASI_ISP_POOL_TAG);
    if (List->MappedSize)
        ExFreePoolWithTag(List->MappedSize, NTASI_ISP_POOL_TAG);
    RtlZeroMemory(List, sizeof(*List));
}

static NTSTATUS DirectAllocChunks(_In_ ULONGLONG AlignedSize,
                                  _Inout_ APPLE_ISP_CHUNK_LIST *Chunks)
{
    PHYSICAL_ADDRESS low, high, bound;
    const ULONGLONG maxChunk = 256ULL * 1024ULL;
    ULONG maxChunks = (ULONG)((AlignedSize + NTASI_ISP_DART_PAGE_SIZE - 1ULL) /
                              NTASI_ISP_DART_PAGE_SIZE);
    if (maxChunks > NTASI_ISP_DIRECT_MAX_CHUNKS)
        maxChunks = NTASI_ISP_DIRECT_MAX_CHUNKS;

    RtlZeroMemory(Chunks, sizeof(*Chunks));
    Chunks->Alloc = (PVOID *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                             maxChunks * sizeof(PVOID),
                                             NTASI_ISP_POOL_TAG);
    Chunks->AllocSize = (SIZE_T *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                                  maxChunks * sizeof(SIZE_T),
                                                  NTASI_ISP_POOL_TAG);
    Chunks->Phys = (ULONGLONG *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                                maxChunks * sizeof(ULONGLONG),
                                                NTASI_ISP_POOL_TAG);
    Chunks->MappedSize = (ULONGLONG *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                                      maxChunks * sizeof(ULONGLONG),
                                                      NTASI_ISP_POOL_TAG);
    if (!Chunks->Alloc || !Chunks->AllocSize || !Chunks->Phys || !Chunks->MappedSize) {
        AppleIspDirectFreeChunkList(Chunks);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)((1ULL << 42) - 1ULL);
    bound.QuadPart = 0;

    ULONGLONG allocated = 0;
    NTSTATUS st = STATUS_SUCCESS;
    while (allocated < AlignedSize) {
        if (Chunks->Count >= maxChunks) {
            st = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }
        ULONGLONG rem = AlignedSize - allocated;
        ULONGLONG want = (rem > maxChunk) ? maxChunk : rem;
        PVOID raw = NULL;
        SIZE_T allocSz = 0;

        while (want >= NTASI_ISP_DART_PAGE_SIZE) {
            allocSz = (SIZE_T)want + NTASI_ISP_DART_PAGE_SIZE;
            raw = MmAllocateContiguousMemorySpecifyCache(allocSz, low, high, bound, MmCached);
            if (raw)
                break;
            want >>= 1;
            want &= ~(ULONGLONG)(NTASI_ISP_DART_PAGE_SIZE - 1ULL);
        }
        if (!raw) {
            st = STATUS_INSUFFICIENT_RESOURCES;
            break;
        }

        PHYSICAL_ADDRESS rawPa = MmGetPhysicalAddress(raw);
        ULONGLONG alignedPa = AppleIspAlignUp((ULONGLONG)rawPa.QuadPart, NTASI_ISP_DART_PAGE_SIZE);
        SIZE_T delta = (SIZE_T)(alignedPa - (ULONGLONG)rawPa.QuadPart);
        RtlZeroMemory((PUCHAR)raw + delta, (SIZE_T)want);

        Chunks->Alloc[Chunks->Count] = raw;
        Chunks->AllocSize[Chunks->Count] = allocSz;
        Chunks->Phys[Chunks->Count] = alignedPa;
        Chunks->MappedSize[Chunks->Count] = want;
        Chunks->Count++;
        allocated += want;
    }

    __dsb(_ARM64_BARRIER_SY);
    if (!NT_SUCCESS(st)) {
        AppleIspDirectFreeChunkList(Chunks);
        return st;
    }
    return STATUS_SUCCESS;
}

/* Caller holds Device->CommandLock. */
static NTSTATUS DirectMapChunksLocked(_Inout_ PNTASI_ISP_DEVICE Device,
                                      _In_ ULONGLONG BaseIova,
                                      _In_ const APPLE_ISP_CHUNK_LIST *Chunks)
{
    const NTASI_ISP_DIRECT_BACKEND *b = Device->Backend;
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;
    BOOLEAN prevActive = s->DartActive;
    ULONGLONG mapped = 0;
    NTSTATUS st = STATUS_SUCCESS;

    s->DartActive = FALSE; /* Batch TLB flush once at the end */
    for (ULONG i = 0; i < Chunks->Count; ++i) {
        st = b->DartMapRange(s, BaseIova + mapped, Chunks->Phys[i],
                             Chunks->MappedSize[i], 0ULL);
        if (!NT_SUCCESS(st))
            break;
        mapped += Chunks->MappedSize[i];
    }

    __dsb(_ARM64_BARRIER_SY);
    s->DartActive = prevActive;
    if (!NT_SUCCESS(st)) {
        if (mapped > 0ULL)
            b->DartUnmapRange(s, BaseIova, mapped);
        return st;
    }

    if (prevActive)
        b->DartFlushSid0(s);
    return STATUS_SUCCESS;
}

NTSTATUS AppleIspDirectAllocChunkedAtIova(_Inout_ PNTASI_ISP_DEVICE Device,
                                          _In_ ULONGLONG BaseIova,
                                          _In_ ULONGLONG AlignedSize,
                                          _Inout_ APPLE_ISP_CHUNK_LIST *Chunks)
{
    NTSTATUS st = DirectAllocChunks(AlignedSize, Chunks);
    if (!NT_SUCCESS(st))
        return st;

    (VOID)KeWaitForSingleObject(&Device->CommandLock, Executive, KernelMode, FALSE, NULL);
    st = DirectMapChunksLocked(Device, BaseIova, Chunks);
    (VOID)KeReleaseMutex(&Device->CommandLock, FALSE);

    if (!NT_SUCCESS(st)) {
        AppleIspDirectFreeChunkList(Chunks);
        return st;
    }
    return STATUS_SUCCESS;
}

/* ----------------------------------------------------- Surface Allocation */

/*
 * Memory as DART pages that need not lie next to each other.  The DART maps
 * 16 KiB pages, so the firmware does not care.  For long runs Windows may have
 * to search all memory: that took 5 s of a single camera start.  Windows hands
 * the pages out zeroed.
 */
static VOID DirectFreePages(_In_ PMDL Mdl)
{
    MmFreePagesFromMdl(Mdl);
    ExFreePool(Mdl);
}

static PMDL DirectAllocPages(_In_ ULONGLONG AlignedSize)
{
    const ULONG perPage = (ULONG)(NTASI_ISP_DART_PAGE_SIZE / PAGE_SIZE);
    PHYSICAL_ADDRESS low, high, skip;
    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)((1ULL << 42) - 1ULL);
    skip.QuadPart = NTASI_ISP_DART_PAGE_SIZE;

    PMDL mdl = MmAllocatePagesForMdlEx(low, high, skip, (SIZE_T)AlignedSize, MmCached,
                                       MM_ALLOCATE_REQUIRE_CONTIGUOUS_CHUNKS |
                                           MM_ALLOCATE_FULLY_REQUIRED);
    if (!mdl)
        return NULL;

    BOOLEAN ok = MmGetMdlByteCount(mdl) == AlignedSize;
    const PFN_NUMBER *pfn = MmGetMdlPfnArray(mdl);
    for (ULONGLONG i = 0; ok && i < AlignedSize / PAGE_SIZE; ++i) {
        ok = (i % perPage == 0) ? (pfn[i] % perPage == 0) : (pfn[i] == pfn[i - 1] + 1);
    }
    if (!ok) {
        DirectFreePages(mdl);
        return NULL;
    }
    return mdl;
}

static NTSTATUS DirectMapPages(_Inout_ PNTASI_ISP_DEVICE Device,
                               _In_ ULONGLONG Iova,
                               _In_ PMDL Mdl,
                               _In_ ULONGLONG AlignedSize)
{
    const NTASI_ISP_DIRECT_BACKEND *b = Device->Backend;
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;
    const PFN_NUMBER *pfn = MmGetMdlPfnArray(Mdl);
    const ULONGLONG count = AlignedSize / PAGE_SIZE;
    NTSTATUS st = STATUS_SUCCESS;
    ULONGLONG at = 0;

    BOOLEAN prevActive = s->DartActive;
    s->DartActive = FALSE; /* Batch TLB flush once at the end */
    while (at < count) {
        ULONGLONG run = 1;
        while (at + run < count && pfn[at + run] == pfn[at] + run)
            ++run;
        st = b->DartMapRange(s, Iova + at * PAGE_SIZE, (ULONGLONG)pfn[at] * PAGE_SIZE,
                             run * PAGE_SIZE, 0ULL);
        if (!NT_SUCCESS(st))
            break;
        at += run;
    }
    __dsb(_ARM64_BARRIER_SY);
    s->DartActive = prevActive;
    if (!NT_SUCCESS(st)) {
        b->DartUnmapRange(s, Iova, AlignedSize);
        return st;
    }
    if (prevActive)
        b->DartFlushSid0(s);
    return STATUS_SUCCESS;
}

/* NeedCpu: the driver reads or writes the surface itself, through Virtual. */
static NTSTATUS DirectSurfaceCreatePagesImpl(_Inout_ PNTASI_ISP_DEVICE Device,
                                             _In_ ULONGLONG Size,
                                             _In_ BOOLEAN NeedCpu,
                                             _Out_ NTASI_ISP_SURFACE *Surface,
                                             _In_ BOOLEAN LockCommand)
{
    ULONGLONG alignedSize = AppleIspAlignUp(Size, NTASI_ISP_DART_PAGE_SIZE);
    ULONGLONG iova = 0;
    PVOID virt = NULL;
    NTSTATUS st;

    RtlZeroMemory(Surface, sizeof(*Surface));
    PMDL mdl = DirectAllocPages(alignedSize);
    if (!mdl) {
        InterlockedIncrement(&Device->Direct.PagesRefused);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    if (NeedCpu) {
        virt = MmMapLockedPagesSpecifyCache(mdl, KernelMode, MmCached, NULL, FALSE,
                                            NormalPagePriority | MdlMappingNoExecute);
        if (!virt) {
            DirectFreePages(mdl);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    /* The service thread maps what the firmware asks for under this lock. */
    if (LockCommand)
        (VOID)KeWaitForSingleObject(&Device->CommandLock, Executive, KernelMode, FALSE, NULL);
    if (ntasi_isp_iova_alloc(&Device->Iova, alignedSize, &iova) != NTASI_ISP_IOVA_OK) {
        st = STATUS_INSUFFICIENT_RESOURCES;
    } else {
        st = DirectMapPages(Device, iova, mdl, alignedSize);
        if (!NT_SUCCESS(st))
            (VOID)ntasi_isp_iova_free(&Device->Iova, iova);
    }
    if (LockCommand)
        (VOID)KeReleaseMutex(&Device->CommandLock, FALSE);
    if (!NT_SUCCESS(st)) {
        if (virt)
            MmUnmapLockedPages(virt, mdl);
        DirectFreePages(mdl);
        return st;
    }

    Surface->Pages = mdl;
    Surface->Virtual = virt;
    Surface->Iova = iova;
    Surface->Size = alignedSize;
    Surface->Mapped = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS DirectSurfaceCreateChunkedImpl(_Inout_ PNTASI_ISP_DEVICE Device,
                                               _In_ ULONGLONG Size,
                                               _Out_ NTASI_ISP_SURFACE *Surface,
                                               _Inout_ APPLE_ISP_CHUNK_LIST *Chunks,
                                               _In_ BOOLEAN LockCommand)
{
    ULONGLONG alignedSize = AppleIspAlignUp(Size, NTASI_ISP_DART_PAGE_SIZE);
    ULONGLONG iova = 0;
    NTSTATUS st;

    RtlZeroMemory(Chunks, sizeof(*Chunks));
    if (NT_SUCCESS(DirectSurfaceCreatePagesImpl(Device, Size, FALSE, Surface, LockCommand)))
        return STATUS_SUCCESS;

    RtlZeroMemory(Surface, sizeof(*Surface));
    st = DirectAllocChunks(alignedSize, Chunks);
    if (!NT_SUCCESS(st))
        return st;

    if (LockCommand)
        (VOID)KeWaitForSingleObject(&Device->CommandLock, Executive, KernelMode, FALSE, NULL);
    if (ntasi_isp_iova_alloc(&Device->Iova, alignedSize, &iova) != NTASI_ISP_IOVA_OK) {
        st = STATUS_INSUFFICIENT_RESOURCES;
    } else {
        st = DirectMapChunksLocked(Device, iova, Chunks);
        if (!NT_SUCCESS(st))
            (VOID)ntasi_isp_iova_free(&Device->Iova, iova);
    }
    if (LockCommand)
        (VOID)KeReleaseMutex(&Device->CommandLock, FALSE);
    if (!NT_SUCCESS(st)) {
        AppleIspDirectFreeChunkList(Chunks);
        return st;
    }

    Surface->Iova = iova;
    Surface->Size = alignedSize;
    Surface->Mapped = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS DirectSurfaceCreateImpl(_Inout_ PNTASI_ISP_DEVICE Device,
                                        _In_ ULONGLONG Size,
                                        _Out_ NTASI_ISP_SURFACE *Surface,
                                        _In_ BOOLEAN LockCommand)
{
    const NTASI_ISP_DIRECT_BACKEND *b = Device->Backend;
    PHYSICAL_ADDRESS low, high, bound;
    ULONGLONG alignedSize = AppleIspAlignUp(Size, NTASI_ISP_DART_PAGE_SIZE);
    ULONGLONG iova = 0;
    NTSTATUS st;

    RtlZeroMemory(Surface, sizeof(*Surface));

    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)((1ULL << 42) - 1ULL);
    bound.QuadPart = 0;

    SIZE_T allocSize = (SIZE_T)alignedSize + NTASI_ISP_DART_PAGE_SIZE;
    PVOID raw = MmAllocateContiguousMemorySpecifyCache(allocSize, low, high, bound, MmCached);
    if (!raw)
        return STATUS_INSUFFICIENT_RESOURCES;

    PHYSICAL_ADDRESS rawPa = MmGetPhysicalAddress(raw);
    ULONGLONG alignedPa = AppleIspAlignUp((ULONGLONG)rawPa.QuadPart, NTASI_ISP_DART_PAGE_SIZE);
    SIZE_T delta = (SIZE_T)(alignedPa - (ULONGLONG)rawPa.QuadPart);
    PVOID virt = (PUCHAR)raw + delta;
    RtlZeroMemory(virt, (SIZE_T)alignedSize);
    __dsb(_ARM64_BARRIER_SY);

    if (LockCommand)
        (VOID)KeWaitForSingleObject(&Device->CommandLock, Executive, KernelMode, FALSE, NULL);
    if (ntasi_isp_iova_alloc(&Device->Iova, alignedSize, &iova) != NTASI_ISP_IOVA_OK) {
        st = STATUS_INSUFFICIENT_RESOURCES;
    } else {
        st = b->DartMapRange(&Device->Direct, iova, alignedPa, alignedSize, 0ULL);
        if (!NT_SUCCESS(st))
            (VOID)ntasi_isp_iova_free(&Device->Iova, iova);
    }
    if (LockCommand)
        (VOID)KeReleaseMutex(&Device->CommandLock, FALSE);
    if (!NT_SUCCESS(st)) {
        MmFreeContiguousMemorySpecifyCache(raw, allocSize, MmCached);
        return st;
    }

    Surface->Allocation = raw;
    Surface->AllocationSize = allocSize;
    Surface->Virtual = virt;
    Surface->Physical.QuadPart = (LONGLONG)alignedPa;
    Surface->Iova = iova;
    Surface->Size = alignedSize;
    Surface->Mapped = TRUE;
    return STATUS_SUCCESS;
}

static VOID DirectSurfaceDestroyImpl(_Inout_ PNTASI_ISP_DEVICE Device,
                                     _Inout_ NTASI_ISP_SURFACE *Surface,
                                     _In_ BOOLEAN LockCommand)
{
    NTASI_ISP_SURFACE old;

    if (LockCommand)
        (VOID)KeWaitForSingleObject(&Device->CommandLock, Executive, KernelMode, FALSE, NULL);
    old = *Surface;
    RtlZeroMemory(Surface, sizeof(*Surface));
    if (old.Mapped) {
        Device->Backend->DartUnmapRange(&Device->Direct, old.Iova, old.Size);
        (VOID)ntasi_isp_iova_free(&Device->Iova, old.Iova);
    }
    if (LockCommand)
        (VOID)KeReleaseMutex(&Device->CommandLock, FALSE);

    if (old.Allocation)
        MmFreeContiguousMemorySpecifyCache(old.Allocation, old.AllocationSize, MmCached);
    if (old.Pages) {
        if (old.Virtual)
            MmUnmapLockedPages(old.Virtual, old.Pages);
        DirectFreePages(old.Pages);
    }
}

NTSTATUS AppleIspDirectSurfaceCreateChunked(_Inout_ PNTASI_ISP_DEVICE Device,
                                            _In_ ULONGLONG Size,
                                            _Out_ NTASI_ISP_SURFACE *Surface,
                                            _Inout_ APPLE_ISP_CHUNK_LIST *Chunks)
{
    return DirectSurfaceCreateChunkedImpl(Device, Size, Surface, Chunks, TRUE);
}

NTSTATUS AppleIspDirectSurfaceCreate(_Inout_ PNTASI_ISP_DEVICE Device,
                                     _In_ ULONGLONG Size,
                                     _Out_ NTASI_ISP_SURFACE *Surface)
{
    return DirectSurfaceCreateImpl(Device, Size, Surface, TRUE);
}

/* For what the driver touches but nobody needs in one run. */
NTSTATUS AppleIspDirectSurfaceCreateMapped(_Inout_ PNTASI_ISP_DEVICE Device,
                                           _In_ ULONGLONG Size,
                                           _Out_ NTASI_ISP_SURFACE *Surface)
{
    if (NT_SUCCESS(DirectSurfaceCreatePagesImpl(Device, Size, TRUE, Surface, TRUE)))
        return STATUS_SUCCESS;
    return DirectSurfaceCreateImpl(Device, Size, Surface, TRUE);
}

VOID AppleIspDirectSurfaceDestroy(_Inout_ PNTASI_ISP_DEVICE Device,
                                  _Inout_ NTASI_ISP_SURFACE *Surface)
{
    DirectSurfaceDestroyImpl(Device, Surface, TRUE);
}

/* Internal helpers for callers that already hold Device->CommandLock. */
static NTSTATUS DirectSurfaceCreateMappedLocked(_Inout_ PNTASI_ISP_DEVICE Device,
                                                _In_ ULONGLONG Size,
                                                _Out_ NTASI_ISP_SURFACE *Surface)
{
    if (NT_SUCCESS(DirectSurfaceCreatePagesImpl(Device, Size, TRUE, Surface, FALSE)))
        return STATUS_SUCCESS;
    return DirectSurfaceCreateImpl(Device, Size, Surface, FALSE);
}

static NTSTATUS DirectSurfaceCreateChunkedLocked(_Inout_ PNTASI_ISP_DEVICE Device,
                                                 _In_ ULONGLONG Size,
                                                 _Out_ NTASI_ISP_SURFACE *Surface,
                                                 _Inout_ APPLE_ISP_CHUNK_LIST *Chunks)
{
    return DirectSurfaceCreateChunkedImpl(Device, Size, Surface, Chunks, FALSE);
}

static VOID DirectSurfaceDestroyLocked(_Inout_ PNTASI_ISP_DEVICE Device,
                                       _Inout_ NTASI_ISP_SURFACE *Surface)
{
    DirectSurfaceDestroyImpl(Device, Surface, FALSE);
}

/* ----------------------------------------------------- Mailbox & IPC Engine */

static __forceinline ULONGLONG DirectFwIova(_In_ const NTASI_ISP_DIRECT_BACKEND *B,
                                            _In_ ULONGLONG Raw)
{
    return Raw & B->FwIovaMask;
}

PUCHAR AppleIspDirectRingSlot(_In_ PNTASI_ISP_DEVICE Device,
                              _In_ const struct ntasi_isp_channel *Chan,
                              _In_ ULONG Slot)
{
    return (PUCHAR)Device->IpcSurface.Virtual +
           ntasi_isp_channel_message_offset(Chan, Slot);
}

VOID AppleIspDirectRingDoorbell(_In_ PNTASI_ISP_DEVICE Device,
                                _In_ const struct ntasi_isp_channel *Chan)
{
    KeMemoryBarrier();
    __dsb(_ARM64_BARRIER_SY);
    AppleIspWr32(Device->Direct.Mbox2, Device->Backend->Mbox2DoorbellOff, Chan->doorbell);
}

static VOID DirectReadMsg(_In_ PNTASI_ISP_DEVICE Device,
                          _In_ const struct ntasi_isp_channel *Chan,
                          _In_ ULONG Slot,
                          _Out_ struct ntasi_isp_message *Msg)
{
    __dsb(_ARM64_BARRIER_SY);
    ntasi_isp_message_decode(AppleIspDirectRingSlot(Device, Chan, Slot), Msg);
}

VOID AppleIspDirectWriteMsg(_In_ PNTASI_ISP_DEVICE Device,
                            _In_ const struct ntasi_isp_channel *Chan,
                            _In_ ULONG Slot,
                            _In_ const struct ntasi_isp_message *Msg)
{
    PUCHAR dst = AppleIspDirectRingSlot(Device, Chan, Slot);
    ntasi_isp_message_encode_tail(dst, Msg);
    KeMemoryBarrier();
    __dsb(_ARM64_BARRIER_SY);
    ntasi_isp_message_encode_arg0(dst, Msg->arg[0]);
    KeMemoryBarrier();
    __dsb(_ARM64_BARRIER_SY);
}

static BOOLEAN DirectTxAcked(_In_ const NTASI_ISP_DIRECT_BACKEND *B,
                             _In_ ULONGLONG SentArg0,
                             _In_ ULONGLONG RspArg0)
{
    return DirectFwIova(B, RspArg0) == DirectFwIova(B, SentArg0 | NTASI_ISP_IPC_FLAG_ACK);
}

static PVOID DirectResolveIova(_In_ PNTASI_ISP_DEVICE Device,
                               _In_ ULONGLONG RawIova,
                               _In_ ULONGLONG Size)
{
    ULONGLONG iova = DirectFwIova(Device->Backend, RawIova);
    const NTASI_ISP_SURFACE *surfs[5] = {
        &Device->IpcSurface, &Device->DataSurface,
        &Device->ExtraSurface, &Device->MetaSurface,
        &Device->CapMetaSurface
    };
    for (ULONG i = 0; i < RTL_NUMBER_OF(surfs); ++i) {
        if (surfs[i]->Virtual && iova >= surfs[i]->Iova &&
            iova - surfs[i]->Iova < surfs[i]->Size &&
            Size <= surfs[i]->Size - (iova - surfs[i]->Iova))
            return (PUCHAR)surfs[i]->Virtual + (iova - surfs[i]->Iova);
    }
    for (ULONG i = 0; i < Device->SharedSurfaceCount; ++i) {
        const NTASI_ISP_SURFACE *sf = &Device->SharedSurface[i];
        if (sf->Virtual && iova >= sf->Iova &&
            iova - sf->Iova < sf->Size &&
            Size <= sf->Size - (iova - sf->Iova))
            return (PUCHAR)sf->Virtual + (iova - sf->Iova);
    }
    return NULL;
}

static VOID DirectHandleSharedMalloc(_Inout_ PNTASI_ISP_DEVICE Device,
                                     _In_ const struct ntasi_isp_message *Req,
                                     _Out_ struct ntasi_isp_message *Rsp)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;

    if (Req->arg[0] != 0ULL) {
        /*
         * A release.  The firmware frees what it allocated for a stream when
         * the stream is set up again.  The surface is only marked here, so
         * the ANE no longer looks it up; it is freed with the device, as on
         * the base.  Freeing released surfaces once a stream has stopped is
         * left to a later change.
         */
        ULONGLONG iova = DirectFwIova(Device->Backend, Req->arg[0]);
        KIRQL irql;
        KeAcquireSpinLock(&s->PeerSurfLock, &irql);
        for (ULONG i = 0; i < Device->SharedSurfaceCount; ++i) {
            const NTASI_ISP_SURFACE *sf = &Device->SharedSurface[i];
            if (!sf->Mapped || DirectFwIova(Device->Backend, sf->Iova) != iova)
                continue;
            if (sf->Iova == s->LogIova || sf->Iova == s->BtIova)
                break;
            if (!s->SharedReleased[i]) {
                s->SharedReleased[i] = TRUE;
                s->SharedReleasedCount++;
            }
            break;
        }
        KeReleaseSpinLock(&s->PeerSurfLock, irql);
        ntasi_isp_sm_reply_ack(Rsp, Req->arg[0]);
        return;
    }

    ULONGLONG reqSize = Req->arg[1];
    ULONGLONG reqType = Req->arg[2];

    if (reqSize == 0ULL || reqSize > (512ULL * 1024ULL * 1024ULL) ||
        Device->SharedSurfaceCount >= NTASI_ISP_DIRECT_SHARED_MAX) {
        AppleIspDirectLogStr(s, "SM_REFUSE sz=0x"); AppleIspDirectLogHex(s, reqSize);
        AppleIspDirectLogStr(s, "\n");
        ntasi_isp_sm_reply_ack(Rsp, Req->arg[0]);
        return;
    }

    NTASI_ISP_SURFACE surf;
    APPLE_ISP_CHUNK_LIST chunks;
    NTSTATUS st;
    ULONGLONG start100ns = KeQueryInterruptTime();
    BOOLEAN needsCpuVa = (reqType == 0x4c4f47ULL) ||
                         (reqType == 0x4d495343ULL && reqSize <= 0x100000ULL) ||
                         (reqSize <= 0x100000ULL);
    RtlZeroMemory(&surf, sizeof(surf));
    RtlZeroMemory(&chunks, sizeof(chunks));
    if (needsCpuVa)
        st = DirectSurfaceCreateMappedLocked(Device, reqSize, &surf);
    else
        st = DirectSurfaceCreateChunkedLocked(Device, reqSize, &surf, &chunks);
    if (!NT_SUCCESS(st)) {
        AppleIspDirectLogStr(s, "SM_FAIL t=0x"); AppleIspDirectLogHex(s, reqType);
        AppleIspDirectLogStr(s, " sz=0x"); AppleIspDirectLogHex(s, reqSize);
        AppleIspDirectLogStr(s, " st=0x"); AppleIspDirectLogHex(s, (ULONG)st);
        AppleIspDirectLogStr(s, "\n");
        NTASI_ISP_ERR("%s SHAREDMALLOC alloc 0x%I64x failed 0x%08lx",
                      Device->Backend->Name, reqSize, st);
        ntasi_isp_sm_reply_ack(Rsp, Req->arg[0]);
        return;
    }

    ULONG surfId = 0u;
    KIRQL irql;
    KeAcquireSpinLock(&s->PeerSurfLock, &irql);
    ULONG idx = Device->SharedSurfaceCount;
    if (idx < NTASI_ISP_DIRECT_SHARED_MAX) {
        if (Device->Backend->PeerDoorbell != 0ULL) {
            surfId = ++s->NextSharedId;
            if (surfId == 0u)
                surfId = ++s->NextSharedId;
        }
        Device->SharedSurface[idx] = surf;
        s->SharedChunks[idx] = chunks;
        s->SharedId[idx] = surfId;
        s->SharedAneRef[idx] = 0u;
        s->SharedReleased[idx] = FALSE;
        Device->SharedSurfaceCount++;
    }
    KeReleaseSpinLock(&s->PeerSurfLock, irql);
    if (idx >= NTASI_ISP_DIRECT_SHARED_MAX) {
        DirectSurfaceDestroyLocked(Device, &surf);
        AppleIspDirectFreeChunkList(&chunks);
        ntasi_isp_sm_reply_ack(Rsp, Req->arg[0]);
        return;
    }

    s->SmAllocCount++;
    s->SmAlloc100ns += KeQueryInterruptTime() - start100ns;
    if (reqType == 0x4c4f47ULL) { /* "LOG" */
        s->LogVirt = surf.Virtual;
        s->LogIova = surf.Iova;
        s->LogSize = surf.Size;
    } else if (reqType == 0x4d495343ULL && surf.Size == 0xc000ULL) { /* "MISC" 0xc000 */
        s->BtVirt = surf.Virtual;
        s->BtIova = surf.Iova;
        s->BtSize = surf.Size;
    }

    ntasi_isp_sm_reply_allocated_id(Rsp, surf.Iova, surfId);
    AppleIspDirectLogStr(s, "SM t=0x"); AppleIspDirectLogHex(s, reqType);
    AppleIspDirectLogStr(s, " sz=0x"); AppleIspDirectLogHex(s, surf.Size);
    AppleIspDirectLogStr(s, " -> 0x"); AppleIspDirectLogHex(s, surf.Iova);
    AppleIspDirectLogStr(s, "\n");
}

static VOID DirectHandleBufReturn(_Inout_ PNTASI_ISP_DEVICE Device,
                                  _In_ const struct ntasi_isp_message *Req,
                                  _Out_ struct ntasi_isp_message *Rsp)
{
    const NTASI_ISP_DIRECT_BACKEND *b = Device->Backend;

    ntasi_isp_stream_bt_reply(Rsp, Req->arg[0]);

    if (!Device->SurfacesAllocated)
        return;

    ULONGLONG declared = Req->arg[1];
    const uint8_t *list = (const uint8_t *)DirectResolveIova(Device, Req->arg[0], declared);
    if (!list) {
        Device->Telemetry.ReturnsUnmatched++;
        return;
    }

    uint64_t type = 0, count = 0;
    if (!ntasi_isp_buflist_read_header(list, (size_t)declared, &type, &count) ||
        !ntasi_isp_buflist_return_is_sane(declared, count, declared)) {
        Device->Telemetry.ReturnsUnmatched++;
        return;
    }

    AppleIspAdvancePhase(Device, NtasiIspPhaseFirstBufferReturned);
    BOOLEAN rendered = ntasi_isp_stream_return_is_rendered(Req->arg[2]) ? TRUE : FALSE;
    if (rendered)
        AppleIspAdvancePhase(Device, NtasiIspPhaseFirstFrameRendered);

    BOOLEAN woke = FALSE;
    KIRQL irql;
    for (uint64_t i = 0; i < count; ++i) {
        struct ntasi_isp_buflist_entry entry;
        if (!ntasi_isp_buflist_read_entry(list, (size_t)declared, (uint32_t)i, &entry))
            break;

        Device->Telemetry.BuffersReturned++;

        if (entry.pool_type == b->MetaPoolType) {
            uint32_t idx = ntasi_isp_stream_find_slot(Device->MetaSlot,
                                                      NTASI_ISP_META_BUFFERS,
                                                      entry.iova[0]);
            if (idx == NTASI_ISP_STREAM_NO_SLOT) {
                Device->Telemetry.ReturnsUnmatched++;
                continue;
            }
            KeAcquireSpinLock(&Device->StateLock, &irql);
            Device->MetaSlot[idx].submitted = false;
            KeReleaseSpinLock(&Device->StateLock, irql);
            woke = TRUE;
            continue;
        }

        if (b->HasCapMeta && entry.pool_type == b->CapMetaPoolType) {
            uint32_t idx = ntasi_isp_stream_find_slot(Device->CapMetaSlot,
                                                      b->CapMetaBuffers,
                                                      entry.iova[0]);
            if (idx == NTASI_ISP_STREAM_NO_SLOT) {
                Device->Telemetry.ReturnsUnmatched++;
                continue;
            }
            KeAcquireSpinLock(&Device->StateLock, &irql);
            Device->CapMetaSlot[idx].submitted = false;
            KeReleaseSpinLock(&Device->StateLock, irql);
            woke = TRUE;
            continue;
        }

        /* Rendered frame buffer */
        uint32_t idx = ntasi_isp_stream_find_slot(Device->FrameSlot,
                                                  NTASI_ISP_FRAME_BUFFERS,
                                                  entry.iova[0]);
        if (idx == NTASI_ISP_STREAM_NO_SLOT) {
            Device->Telemetry.ReturnsUnmatched++;
            continue;
        }

        if (!rendered || !Device->Streaming) {
            KeAcquireSpinLock(&Device->StateLock, &irql);
            Device->FrameSlot[idx].submitted = false;
            Device->FrameSlot[idx].held = false;
            KeReleaseSpinLock(&Device->StateLock, irql);
            if (!rendered)
                Device->Telemetry.FramesDropped++;
            woke = TRUE;
            continue;
        }

        Device->Telemetry.FramesRendered++;

        if (Device->Frame[idx].Virtual) {
            struct ntasi_isp_luma_stats stats;
            if (ntasi_isp_frame_luma_stats((const uint8_t *)Device->Frame[idx].Virtual,
                                           (size_t)Device->Frame[idx].Size,
                                           Device->Geometry.width,
                                           Device->Geometry.height,
                                           Device->Geometry.stride[0],
                                           16u, &stats)) {
                Device->Telemetry.LumaValid = 1u;
                Device->Telemetry.LumaMean = stats.mean;
                Device->Telemetry.LumaMin = stats.min;
                Device->Telemetry.LumaMax = stats.max;
            }
        }

        KeAcquireSpinLock(&Device->StateLock, &irql);
        Device->FrameSlot[idx].submitted = false;
        if (Device->ReadyCount < NTASI_ISP_FRAME_BUFFERS) {
            Device->FrameSlot[idx].held = true;
            Device->ReadyQueue[(Device->ReadyHead + Device->ReadyCount) %
                               NTASI_ISP_FRAME_BUFFERS] = idx;
            Device->ReadyCount++;
            KeReleaseSpinLock(&Device->StateLock, irql);
        } else {
            Device->FrameSlot[idx].held = false;
            KeReleaseSpinLock(&Device->StateLock, irql);
            Device->Telemetry.FramesDropped++;
        }
        woke = TRUE;
    }

    if (declared >= NTASI_ISP_BUFEXC_STAT_SIZE) {
        struct ntasi_isp_bufexc_stat stat;
        if (ntasi_isp_bufexc_stat_decode(list, (size_t)declared, &stat)) {
            Device->Telemetry.BesWidth = stat.bes_width;
            Device->Telemetry.BesHeight = stat.bes_height;
        }
    }

    if (woke && Device->Streaming) {
        InterlockedExchange(&Device->ResubmitPending, 1);
        if (Device->CapturePin != NULL)
            (VOID)KsPinAttemptProcessing(Device->CapturePin, TRUE);
    }
}

static BOOLEAN DirectDrainChannel(_Inout_ PNTASI_ISP_DEVICE Device,
                                  _In_ enum ntasi_isp_chan_role Role)
{
    ULONG idx = Device->Channels.role_index[Role];
    if (idx >= Device->Channels.count)
        return FALSE;

    struct ntasi_isp_channel *ch = &Device->Channels.channels[idx];
    BOOLEAN handledAny = FALSE;

    for (ULONG guard = 0; guard < ch->num; ++guard) {
        struct ntasi_isp_message req, rsp;
        DirectReadMsg(Device, ch, ch->cursor, &req);
        if (ntasi_isp_message_rx_done(req.arg[0]))
            break;

        RtlZeroMemory(&rsp, sizeof(rsp));
        switch (Role) {
        case NTASI_ISP_CHAN_TERMINAL: {
            ULONGLONG logIova = DirectFwIova(Device->Backend, req.arg[0] & ~0x3ULL);
            ULONGLONG logLen = req.arg[1];
            if (logLen > 512ULL)
                logLen = 512ULL;
            if (logIova && logLen) {
                const CHAR *line = (const CHAR *)DirectResolveIova(Device, logIova, logLen);
                if (line)
                    AppleIspDirectLogAppend(&Device->Direct, line, (ULONG)logLen);
            }
            ntasi_isp_tm_reply(&rsp);
            break;
        }
        case NTASI_ISP_CHAN_SHAREDMALLOC:
            DirectHandleSharedMalloc(Device, &req, &rsp);
            break;
        case NTASI_ISP_CHAN_BUF_T2H:
            DirectHandleBufReturn(Device, &req, &rsp);
            break;
        default:
            ntasi_isp_sm_reply_ack(&rsp, req.arg[0]);
            break;
        }

        AppleIspDirectWriteMsg(Device, ch, ch->cursor, &rsp);
        AppleIspDirectRingDoorbell(Device, ch);
        ch->cursor = ntasi_isp_channel_next_cursor(ch->cursor, ch->num);
        handledAny = TRUE;
    }

    return handledAny;
}

VOID AppleIspDirectServiceChannels(_Inout_ PNTASI_ISP_DEVICE Device)
{
    const NTASI_ISP_DIRECT_BACKEND *b = Device->Backend;
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;

    PAGED_CODE();

    (VOID)KeWaitForSingleObject(&Device->CommandLock, Executive, KernelMode, FALSE, NULL);

    /*
     * While the firmware is down (cold restart or teardown) isp_sys or its
     * sub-domains are gated and the IPC rings are freed: a late wake must
     * touch neither the mailbox nor the IPC rings.
     */
    if (!s->PmgrSysUp || !s->PmgrSubUp || Device->IpcSurface.Virtual == NULL ||
        Device->CommandBlock == NULL) {
        (VOID)KeReleaseMutex(&Device->CommandLock, FALSE);
        return;
    }

    if (s->Mbox && s->Mbox2) {
        ULONG pending = AppleIspRd32(s->Mbox, b->MboxIrqIntOff);
        if (pending != 0u)
            AppleIspWr32(s->Mbox2, b->Mbox2AckOff, pending);
    }

    for (ULONG pass = 0; pass < 4u; ++pass) {
        BOOLEAN more = FALSE;
        more |= DirectDrainChannel(Device, NTASI_ISP_CHAN_SHAREDMALLOC);
        more |= DirectDrainChannel(Device, NTASI_ISP_CHAN_TERMINAL);
        more |= DirectDrainChannel(Device, NTASI_ISP_CHAN_BUF_T2H);
        if (!more)
            break;
    }

    (VOID)KeReleaseMutex(&Device->CommandLock, FALSE);
}

NTSTATUS AppleIspDirectCommandSend(_Inout_ PNTASI_ISP_DEVICE Device,
                                   _In_ ULONG InSize,
                                   _In_ ULONG OutSize)
{
    const NTASI_ISP_DIRECT_BACKEND *b = Device->Backend;
    const struct ntasi_isp_channel *chan =
        ntasi_isp_channel_for_role(&Device->Channels, NTASI_ISP_CHAN_IO);
    if (!chan)
        return STATUS_DEVICE_NOT_READY;
    if (InSize == 0u || InSize > Device->Layout.cmd_space || OutSize > Device->Layout.cmd_space)
        return STATUS_INVALID_PARAMETER;

    (VOID)KeWaitForSingleObject(&Device->CommandLock, Executive, KernelMode, FALSE, NULL);

    struct ntasi_isp_channel *mut =
        &Device->Channels.channels[Device->Channels.role_index[NTASI_ISP_CHAN_IO]];
    ULONG slot = mut->cursor;

    if (InSize >= 8u && Device->CommandBlock) {
        ULONG hi = (ULONG)Device->CommandBlock[4] |
                   ((ULONG)Device->CommandBlock[5] << 8) |
                   ((ULONG)Device->CommandBlock[6] << 16) |
                   ((ULONG)Device->CommandBlock[7] << 24);
        Device->Direct.LastCispOpcode = hi;
    }

    struct ntasi_isp_message req, rsp;
    ntasi_isp_cisp_request(&req, Device->CommandIova, InSize, OutSize);
    AppleIspDirectWriteMsg(Device, mut, slot, &req);
    AppleIspDirectRingDoorbell(Device, mut);

    NTSTATUS status = STATUS_IO_TIMEOUT;
    const BOOLEAN chStart = Device->Direct.LastCispOpcode == NTASI_ISP_CMD_CH_START;
    const ULONGLONG limit100ns = (ULONGLONG)NTASI_ISP_CISP_TIMEOUT_MS * 10000ULL;
    const ULONG smFirst = Device->Direct.SmAllocCount;
    const ULONGLONG sm100ns = Device->Direct.SmAlloc100ns;
    const ULONGLONG start100ns = KeQueryInterruptTime();
    ULONGLONG deadline100ns = start100ns + limit100ns;
    ULONG smSeen = smFirst;
    ULONG spins = 0;
    for (;;) {
        /* Before the look: this thread may not have run for a long time. */
        BOOLEAN late = KeQueryInterruptTime() >= deadline100ns;

        DirectReadMsg(Device, mut, slot, &rsp);
        if (DirectTxAcked(b, req.arg[0], rsp.arg[0])) {
            status = STATUS_SUCCESS;
            break;
        }
        if (late)
            break;
        AppleIspDirectServiceChannels(Device);
        if (chStart && b->WdtKick)
            b->WdtKick(Device);
        if (chStart && Device->Direct.SmAllocCount != smSeen) {
            /*
             * It got a buffer and goes on, so it is alive, and the next
             * request is likely to follow at once: look fast again.
             */
            const ULONGLONG last100ns = start100ns +
                (ULONGLONG)NTASI_ISP_CH_START_LIMIT_MS * 10000ULL;
            smSeen = Device->Direct.SmAllocCount;
            spins = 0;
            deadline100ns = KeQueryInterruptTime() + limit100ns;
            if (deadline100ns > last100ns)
                deadline100ns = last100ns;
        }
        if (spins < 10u) {
            KeStallExecutionProcessor(200u);
            spins++;
        } else {
            AppleIspDelayMs(1);
        }
    }

    if (chStart) {
        APPLE_ISP_DIRECT_STATE *s = &Device->Direct;
        AppleIspDirectLogStr(s, "CH_START ms=0x");
        AppleIspDirectLogHex(s, (KeQueryInterruptTime() - start100ns) / 10000ULL);
        AppleIspDirectLogStr(s, " sm=0x"); AppleIspDirectLogHex(s, s->SmAllocCount - smFirst);
        AppleIspDirectLogStr(s, " smms=0x");
        AppleIspDirectLogHex(s, (s->SmAlloc100ns - sm100ns) / 10000ULL);
        AppleIspDirectLogStr(s, " bufms=0x");
        AppleIspDirectLogHex(s, s->StreamAlloc100ns / 10000ULL);
        AppleIspDirectLogStr(s, " nopages=0x"); AppleIspDirectLogHex(s, (ULONG)s->PagesRefused);
        AppleIspDirectLogStr(s, "\n");
    }

    if (NT_SUCCESS(status)) {
        mut->cursor = ntasi_isp_channel_next_cursor(mut->cursor, mut->num);
    } else {
        APPLE_ISP_DIRECT_STATE *s = &Device->Direct;
        Device->Telemetry.CommandTimeouts++;
        b->DartCaptureErrors(s);
        AppleIspDirectLogStr(s, "CISP_TO op=0x"); AppleIspDirectLogHex(s, s->LastCispOpcode);
        AppleIspDirectLogStr(s, " req0=0x"); AppleIspDirectLogHex(s, req.arg[0]);
        AppleIspDirectLogStr(s, " rsp0=0x"); AppleIspDirectLogHex(s, rsp.arg[0]);
        AppleIspDirectLogStr(s, " db=0x"); AppleIspDirectLogHex(s, mut->doorbell);
        AppleIspDirectLogStr(s, " mbox=0x"); AppleIspDirectLogHex(s, AppleIspRd32(s->Mbox, b->MboxIrqIntOff));
        AppleIspDirectLogStr(s, " st=0x"); AppleIspDirectLogHex(s, AppleIspRd32(s->Coproc, b->CoprocStatusOff));
        AppleIspDirectLogStr(s, " derr=0x"); AppleIspDirectLogHex(s, s->DartErr[0]);
        AppleIspDirectLogStr(s, "/0x"); AppleIspDirectLogHex(s, s->DartErr[1]);
        AppleIspDirectLogStr(s, "/0x"); AppleIspDirectLogHex(s, s->DartErr[2]);
        AppleIspDirectLogStr(s, "\n");
        NTASI_ISP_ERR("%s CISP cmd 0x%04lx timed out (in=%lu out=%lu)",
                      b->Name, s->LastCispOpcode, InSize, OutSize);
    }

    (VOID)KeReleaseMutex(&Device->CommandLock, FALSE);
    return status;
}

/* ----------------------------------------------------- Streaming Buffers */

NTSTATUS AppleIspDirectStreamAllocate(_Inout_ PNTASI_ISP_DEVICE Device,
                                      _In_ const struct ntasi_isp_frame_geometry *Geometry)
{
    const NTASI_ISP_DIRECT_BACKEND *b = Device->Backend;
    NTSTATUS st;

    AppleIspDirectStreamRelease(Device);

    ULONGLONG start100ns = KeQueryInterruptTime();
    st = AppleIspDirectSurfaceCreateMapped(Device,
                                           (ULONGLONG)NTASI_ISP_META_BUFFERS * b->MetaStride,
                                           &Device->MetaSurface);
    if (!NT_SUCCESS(st))
        return st;

    for (ULONG i = 0; i < NTASI_ISP_META_BUFFERS; ++i) {
        Device->MetaSlot[i].iova = Device->MetaSurface.Iova +
                                   (ULONGLONG)i * b->MetaStride;
        Device->MetaSlot[i].submitted = false;
        Device->MetaSlot[i].held = false;
    }

    if (b->HasCapMeta && b->CapMetaBuffers > 0u) {
        st = AppleIspDirectSurfaceCreateMapped(Device,
                                               (ULONGLONG)b->CapMetaBuffers * b->CapMetaStride,
                                               &Device->CapMetaSurface);
        if (!NT_SUCCESS(st))
            goto fail;

        for (ULONG i = 0; i < b->CapMetaBuffers; ++i) {
            Device->CapMetaSlot[i].iova = Device->CapMetaSurface.Iova +
                                          (ULONGLONG)i * b->CapMetaStride;
            Device->CapMetaSlot[i].submitted = false;
            Device->CapMetaSlot[i].held = false;
        }
    }

    for (ULONG i = 0; i < NTASI_ISP_FRAME_BUFFERS; ++i) {
        st = AppleIspDirectSurfaceCreateMapped(Device, Geometry->total_size, &Device->Frame[i]);
        if (!NT_SUCCESS(st))
            goto fail;
        Device->FrameSlot[i].iova = Device->Frame[i].Iova;
        Device->FrameSlot[i].submitted = false;
        Device->FrameSlot[i].held = false;
    }

    Device->Direct.StreamAlloc100ns = KeQueryInterruptTime() - start100ns;
    Device->Geometry = *Geometry;
    Device->ReadyHead = 0;
    Device->ReadyCount = 0;
    Device->SurfacesAllocated = TRUE;
    return STATUS_SUCCESS;

fail:
    AppleIspDirectStreamRelease(Device);
    return st;
}

VOID AppleIspDirectStreamRelease(_Inout_ PNTASI_ISP_DEVICE Device)
{
    KIRQL irql;
    (VOID)KeWaitForSingleObject(&Device->CommandLock, Executive, KernelMode, FALSE, NULL);
    KeAcquireSpinLock(&Device->StateLock, &irql);
    Device->SurfacesAllocated = FALSE;
    Device->ReadyHead = 0;
    Device->ReadyCount = 0;
    RtlZeroMemory(Device->MetaSlot, sizeof(Device->MetaSlot));
    RtlZeroMemory(Device->CapMetaSlot, sizeof(Device->CapMetaSlot));
    RtlZeroMemory(Device->FrameSlot, sizeof(Device->FrameSlot));
    KeReleaseSpinLock(&Device->StateLock, irql);
    (VOID)KeReleaseMutex(&Device->CommandLock, FALSE);

    for (ULONG i = 0; i < NTASI_ISP_FRAME_BUFFERS; ++i)
        AppleIspDirectSurfaceDestroy(Device, &Device->Frame[i]);
    if (Device->CapMetaSurface.Mapped || Device->CapMetaSurface.Allocation ||
        Device->CapMetaSurface.Pages)
        AppleIspDirectSurfaceDestroy(Device, &Device->CapMetaSurface);
    AppleIspDirectSurfaceDestroy(Device, &Device->MetaSurface);
}

NTSTATUS AppleIspDirectStreamSubmit(_Inout_ PNTASI_ISP_DEVICE Device,
                                    _In_ BOOLEAN PreStart)
{
    const NTASI_ISP_DIRECT_BACKEND *b = Device->Backend;
    const struct ntasi_isp_channel *chan =
        ntasi_isp_channel_for_role(&Device->Channels, NTASI_ISP_CHAN_BUF_H2T);
    if (!chan || !Device->SurfacesAllocated)
        return STATUS_DEVICE_NOT_READY;

    (VOID)KeWaitForSingleObject(&Device->CommandLock, Executive, KernelMode, FALSE, NULL);

    struct ntasi_isp_channel *mut =
        &Device->Channels.channels[Device->Channels.role_index[NTASI_ISP_CHAN_BUF_H2T]];

    struct ntasi_isp_stream_slot meta[NTASI_ISP_META_BUFFERS];
    struct ntasi_isp_stream_slot capmeta[NTASI_ISP_DIRECT_CAPMETA_MAX];
    struct ntasi_isp_stream_slot frames[NTASI_ISP_FRAME_BUFFERS];
    KIRQL irql;

    KeAcquireSpinLock(&Device->StateLock, &irql);
    RtlCopyMemory(meta, Device->MetaSlot, sizeof(meta));
    RtlCopyMemory(capmeta, Device->CapMetaSlot, sizeof(capmeta));
    RtlCopyMemory(frames, Device->FrameSlot, sizeof(frames));
    KeReleaseSpinLock(&Device->StateLock, irql);

    uint8_t *raw = Device->CommandBlock;
    size_t rawLen = (size_t)Device->Layout.cmd_space;
    ULONG maxEntries = NTASI_ISP_META_BUFFERS +
                       (b->HasCapMeta ? b->CapMetaBuffers : 0u) +
                       NTASI_ISP_FRAME_BUFFERS;
    size_t areaClear = NTASI_ISP_BUFLIST_HEADER_SIZE +
                       (size_t)maxEntries * NTASI_ISP_BUFLIST_ENTRY_SIZE;
    if (areaClear > rawLen) {
        (VOID)KeReleaseMutex(&Device->CommandLock, FALSE);
        return STATUS_BUFFER_OVERFLOW;
    }
    RtlZeroMemory(raw, areaClear);

    ULONG metaIdx[NTASI_ISP_META_BUFFERS];
    ULONG capIdx[NTASI_ISP_DIRECT_CAPMETA_MAX];
    ULONG frameIdx[NTASI_ISP_FRAME_BUFFERS];
    ULONG nMeta = 0, nCap = 0, nFrame = 0, written = 0;

    for (ULONG i = 0; i < NTASI_ISP_META_BUFFERS; ++i) {
        if (meta[i].submitted || meta[i].iova == 0ULL)
            continue;
        struct ntasi_isp_buflist_entry e;
        RtlZeroMemory(&e, sizeof(e));
        e.iova[0] = meta[i].iova;
        e.flags[0] = NTASI_ISP_BUFLIST_PLANE_FLAG;
        e.num_planes = 1u;
        e.pool_type = b->MetaPoolType;
        ntasi_isp_buflist_write_entry(raw, rawLen, written++, &e);
        metaIdx[nMeta++] = i;
    }

    if (!PreStart || !b->DeferFramesUntilStart) {
        if (b->HasCapMeta) {
            for (ULONG i = 0; i < b->CapMetaBuffers; ++i) {
                if (capmeta[i].submitted || capmeta[i].iova == 0ULL)
                    continue;
                struct ntasi_isp_buflist_entry e;
                RtlZeroMemory(&e, sizeof(e));
                e.iova[0] = capmeta[i].iova;
                e.flags[0] = NTASI_ISP_BUFLIST_PLANE_FLAG;
                e.num_planes = 1u;
                e.pool_type = b->CapMetaPoolType;
                ntasi_isp_buflist_write_entry(raw, rawLen, written++, &e);
                capIdx[nCap++] = i;
            }
        }

        for (ULONG i = 0; i < NTASI_ISP_FRAME_BUFFERS; ++i) {
            if (frames[i].submitted || frames[i].held || frames[i].iova == 0ULL)
                continue;
            struct ntasi_isp_buflist_entry e;
            RtlZeroMemory(&e, sizeof(e));
            for (ULONG p = 0; p < Device->Geometry.plane_count; ++p) {
                e.iova[p] = frames[i].iova + Device->Geometry.plane_offset[p];
                e.flags[p] = NTASI_ISP_BUFLIST_PLANE_FLAG;
            }
            e.num_planes = Device->Geometry.plane_count;
            e.pool_type = b->RenderedPoolType;
            ntasi_isp_buflist_write_entry(raw, rawLen, written++, &e);
            frameIdx[nFrame++] = i;
        }
    }

    if (written == 0u) {
        (VOID)KeReleaseMutex(&Device->CommandLock, FALSE);
        return STATUS_SUCCESS;
    }

    ntasi_isp_buflist_write_header(raw, rawLen, written);

    /* Commit before doorbell (firmware can return before ACKing submit) */
    KeAcquireSpinLock(&Device->StateLock, &irql);
    for (ULONG i = 0; i < nMeta; ++i)  Device->MetaSlot[metaIdx[i]].submitted = true;
    for (ULONG i = 0; i < nCap; ++i)   Device->CapMetaSlot[capIdx[i]].submitted = true;
    for (ULONG i = 0; i < nFrame; ++i) Device->FrameSlot[frameIdx[i]].submitted = true;
    KeReleaseSpinLock(&Device->StateLock, irql);

    ULONG slot = mut->cursor;
    struct ntasi_isp_message req, rsp;
    ntasi_isp_stream_submit_request(&req, Device->CommandIova,
                                    ntasi_isp_buflist_request_length(written));
    AppleIspDirectWriteMsg(Device, mut, slot, &req);
    AppleIspDirectRingDoorbell(Device, mut);

    NTSTATUS status = STATUS_IO_TIMEOUT;
    ULONGLONG deadline100ns = KeQueryInterruptTime() + (ULONGLONG)NTASI_ISP_SUBMIT_TIMEOUT_MS * 10000ULL;
    ULONG spins = 0;
    for (;;) {
        /* Before the look: this thread may not have run for a long time. */
        BOOLEAN late = KeQueryInterruptTime() >= deadline100ns;

        DirectReadMsg(Device, mut, slot, &rsp);
        if (DirectTxAcked(b, req.arg[0], rsp.arg[0])) {
            status = STATUS_SUCCESS;
            break;
        }
        if (late)
            break;
        AppleIspDirectServiceChannels(Device);
        if (!PreStart && b->WdtKick)
            b->WdtKick(Device);
        if (spins < 10u) {
            KeStallExecutionProcessor(200u);
            spins++;
        } else {
            AppleIspDelayMs(1);
        }
    }

    if (NT_SUCCESS(status)) {
        mut->cursor = ntasi_isp_channel_next_cursor(mut->cursor, mut->num);
        Device->Telemetry.BuffersSubmitted += written;
    } else {
        APPLE_ISP_DIRECT_STATE *s = &Device->Direct;
        Device->Telemetry.SubmitFailures++;
        b->DartCaptureErrors(s);
        AppleIspDirectLogStr(s, "SUB_TO sl=0x"); AppleIspDirectLogHex(s, slot);
        AppleIspDirectLogStr(s, " n=0x"); AppleIspDirectLogHex(s, written);
        AppleIspDirectLogStr(s, " req0=0x"); AppleIspDirectLogHex(s, req.arg[0]);
        AppleIspDirectLogStr(s, " rsp0=0x"); AppleIspDirectLogHex(s, rsp.arg[0]);
        AppleIspDirectLogStr(s, "\n");
        KeAcquireSpinLock(&Device->StateLock, &irql);
        for (ULONG i = 0; i < nMeta; ++i)  Device->MetaSlot[metaIdx[i]].submitted = false;
        for (ULONG i = 0; i < nCap; ++i)   Device->CapMetaSlot[capIdx[i]].submitted = false;
        for (ULONG i = 0; i < nFrame; ++i) Device->FrameSlot[frameIdx[i]].submitted = false;
        KeReleaseSpinLock(&Device->StateLock, irql);
    }

    (VOID)KeReleaseMutex(&Device->CommandLock, FALSE);
    return status;
}

/*
 * The service thread gives the free buffers of a running stream back.  Whoever
 * stops the stream writes its commands into the block that holds the buffer
 * list here, so Streaming only counts under CommandLock.
 */
VOID AppleIspDirectStreamRefill(_Inout_ PNTASI_ISP_DEVICE Device)
{
    (VOID)KeWaitForSingleObject(&Device->CommandLock, Executive, KernelMode, FALSE, NULL);
    if (Device->Streaming)
        (VOID)AppleIspDirectStreamSubmit(Device, FALSE);
    (VOID)KeReleaseMutex(&Device->CommandLock, FALSE);
}

static ULONG DirectCountSubmittedLocked(_In_ PNTASI_ISP_DEVICE Device)
{
    const NTASI_ISP_DIRECT_BACKEND *b = Device->Backend;
    ULONG out = 0u;
    for (ULONG i = 0; i < NTASI_ISP_FRAME_BUFFERS; ++i)
        out += Device->FrameSlot[i].submitted ? 1u : 0u;
    for (ULONG i = 0; i < NTASI_ISP_META_BUFFERS; ++i)
        out += Device->MetaSlot[i].submitted ? 1u : 0u;
    if (b && b->HasCapMeta) {
        for (ULONG i = 0; i < b->CapMetaBuffers; ++i)
            out += Device->CapMetaSlot[i].submitted ? 1u : 0u;
    }
    return out;
}

VOID AppleIspDirectStreamHalt(_Inout_ PNTASI_ISP_DEVICE Device)
{
    KIRQL irql;
    BOOLEAN wasStreaming;
    ULONG out;

    AppleIspPollStop(Device);

    /* Waits for a refill; there is none after this. */
    (VOID)KeWaitForSingleObject(&Device->CommandLock, Executive, KernelMode, FALSE, NULL);
    wasStreaming = Device->Streaming;
    Device->Streaming = FALSE;
    (VOID)KeReleaseMutex(&Device->CommandLock, FALSE);
    Device->Direct.StreamLost = FALSE;
    InterlockedExchange(&Device->ResubmitPending, 0);

    KeAcquireSpinLock(&Device->StateLock, &irql);
    out = DirectCountSubmittedLocked(Device);
    KeReleaseSpinLock(&Device->StateLock, irql);

    if (!wasStreaming && out == 0u)
        return;

    if (Device->CommandBlock && !Device->Direct.FwDead) {
        size_t len;
        if (wasStreaming) {
            len = ntasi_isp_cmd_ch_stop(Device->CommandBlock, (size_t)Device->Layout.cmd_space, 0u);
            if (len && !NT_SUCCESS(AppleIspDirectCommandSend(Device, (ULONG)len, 0u)))
                Device->Direct.FwDead = TRUE;
        }

        if (!Device->Direct.FwDead) {
            len = ntasi_isp_cmd_ch_buffer_return(Device->CommandBlock, (size_t)Device->Layout.cmd_space, 0u);
            if (len && !NT_SUCCESS(AppleIspDirectCommandSend(Device, (ULONG)len, 0u)))
                Device->Direct.FwDead = TRUE;
        }
    }

    /* Nobody is left to hand the buffers back; the cold restart takes them. */
    if (Device->Direct.FwDead) {
        Device->Direct.NeedColdRestart = TRUE;
        return;
    }

    for (ULONG w = 0; w < NTASI_ISP_STREAM_DRAIN_MS; ++w) {
        AppleIspDirectServiceChannels(Device);
        KeAcquireSpinLock(&Device->StateLock, &irql);
        out = DirectCountSubmittedLocked(Device);
        KeReleaseSpinLock(&Device->StateLock, irql);
        if (out == 0u)
            return;
        AppleIspDelayMs(1);
    }

    /* Firmware still holds in-flight buffers after CH_BUFFER_RETURN; force a
     * clean cold restart on the next ConfigureCapture so CH_OUTPUT_CONFIG_SET
     * cannot trip CDSControllerBase ASSERT(hPoolMan->InFlight == 0). */
    Device->Direct.NeedColdRestart = TRUE;
    AppleIspDirectLogStr(&Device->Direct, "HALT_LEAK out=0x");
    AppleIspDirectLogHex(&Device->Direct, out);
    AppleIspDirectLogStr(&Device->Direct, "\n");
    NTASI_ISP_ERR("direct halt: firmware still holds %lu buffers %u ms after CH_BUFFER_RETURN; scheduling cold restart",
                  out, NTASI_ISP_STREAM_DRAIN_MS);
}

/* No picture for too long, although the firmware has every buffer. */
static BOOLEAN DirectStreamSilent(_Inout_ PNTASI_ISP_DEVICE Device)
{
    KIRQL irql;
    ULONG ready;

    KeAcquireSpinLock(&Device->StateLock, &irql);
    ready = Device->ReadyCount;
    KeReleaseSpinLock(&Device->StateLock, irql);

    return ntasi_isp_watch_look(&Device->Direct.Watch, KeQueryInterruptTime(),
                                Device->Telemetry.FramesRendered, ready != 0u)
               ? TRUE : FALSE;
}

/*
 * The firmware is dead, or it could not be started again a moment ago.  The pin
 * stays in RUN: the program sees a gap instead of a picture that stands still
 * until it closes the camera.
 */
static VOID DirectStreamRestart(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;
    NTSTATUS st;

    if (Device->Streaming) {
        Device->Telemetry.StreamsLost++;
        AppleIspDirectLogStr(s, "STREAM_LOST n=0x");
        AppleIspDirectLogHex(s, Device->Telemetry.StreamsLost);
        AppleIspDirectLogStr(s, " ren=0x");
        AppleIspDirectLogHex(s, Device->Telemetry.FramesRendered);
        AppleIspDirectLogStr(s, "\n");
    }

    /* The poll also kicks the watchdog of the ISP, which goes off now. */
    AppleIspPollStop(Device);
    Device->Streaming = FALSE;
    InterlockedExchange(&Device->ResubmitPending, 0);
    s->StreamLost = FALSE;
    s->FwDead = TRUE;
    s->NeedColdRestart = TRUE;

    if (!ntasi_isp_watch_take_restart(&s->Watch)) {
        AppleIspDirectLogStr(s, "STREAM_GAVE_UP\n");
        NTASI_ISP_ERR("%s sends no pictures after %u restarts: gave up",
                      Device->Backend->Name, NTASI_ISP_WATCH_RESTARTS);
        return;
    }
    NTASI_ISP_ERR("%s sends no pictures: restart %u", Device->Backend->Name,
                  s->Watch.restarts);

    /* Not the first time: try it without the neural engine. */
    if (s->Watch.restarts > 1u)
        AppleIspAneFirmwareFailed(Device);

    st = AppleIspDirectPinRun(Device, Device->CapturePin->ConnectionFormat, FALSE);
    if (NT_SUCCESS(st)) {
        Device->Telemetry.StreamsRestarted++;
        return;
    }
    /* Again, but let a pin that wants to stop go first. */
    s->NeedColdRestart = TRUE;
    s->StreamLost = TRUE;
    AppleIspServiceSignal(Device);
}

VOID AppleIspDirectWatchStream(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;
    BOOLEAN again = s->StreamLost;
    LARGE_INTEGER now;

    if (!Device->Streaming && !again)
        return;

    /* Whoever holds it starts, stops or reads the stream; the next look is
     * 4 ms away.  A restart that failed has no next look. */
    now.QuadPart = 0;
    if (KeWaitForSingleObject(&Device->RestartLock, Executive, KernelMode, FALSE,
                              again ? NULL : &now) != STATUS_SUCCESS)
        return;
    if (Device->RuntimeUp && Device->CapturePin != NULL &&
        (s->StreamLost || (Device->Streaming && DirectStreamSilent(Device))))
        DirectStreamRestart(Device);
    (VOID)KeReleaseMutex(&Device->RestartLock, FALSE);
}

NTSTATUS AppleIspDirectColdRestart(_Inout_ PNTASI_ISP_DEVICE Device)
{
    const NTASI_ISP_DIRECT_BACKEND *b = Device->Backend;
    PKSPIN savedPin;
    KIRQL irql;
    NTSTATUS st;

    if (b == NULL)
        return STATUS_INVALID_DEVICE_REQUEST;
    /* Out of D0: SetPower brings the firmware back, not a capture client. */
    if (!Device->RuntimeUp)
        return STATUS_DEVICE_NOT_READY;

    savedPin = Device->CapturePin;
    b->Teardown(Device);

    KeAcquireSpinLock(&Device->StateLock, &irql);
    Device->CapturePin = savedPin;
    KeReleaseSpinLock(&Device->StateLock, irql);

    st = AppleIspDirectBring(Device);
    return st;
}

/* ------------------------------------------------------- idle power-off */

/*
 * The firmware and its domains used to stay up from device start to device
 * stop.  Modern Standby never takes the device out of D0, so they were still up
 * when the SoC was told to sleep, and an ISP domain left on resets the machine
 * there.  Linux and macOS power the camera off 5 s after its last use.
 */
NTSTATUS AppleIspDirectBring(_Inout_ PNTASI_ISP_DEVICE Device)
{
    NTSTATUS st;

    Device->Direct.NeedColdRestart = FALSE;
    Device->Direct.FwDead = FALSE;
    Device->Direct.IdleOff = FALSE;
    /* What the old firmware did does not count, also not after a sleep. */
    Device->Telemetry.Phase = (ULONG)NtasiIspPhaseResourcesMapped;
    Device->Telemetry.FailureStatus = STATUS_SUCCESS;
    Device->Telemetry.CommandTimeouts = 0u;
    st = Device->Backend->Bring(Device);
    /* The next one who wants the camera tries again. */
    if (!NT_SUCCESS(st))
        Device->Direct.NeedColdRestart = TRUE;
    /* A failed bring-up as well: it can leave domains up. */
    AppleIspDirectIdleUpdate(Device);
    return st;
}

VOID AppleIspDirectIdleUpdate(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;

    if (Device->Backend == NULL || Device->Backend->FwIdleMs == 0u)
        return;
    if (Device->Streaming || Device->CapturePin != NULL || s->IdleOff) {
        s->IdleSince = 0ULL;
        return;
    }
    s->IdleSince = KeQueryInterruptTime();
    /* It may be waiting without a limit. */
    AppleIspServiceSignal(Device);
}

BOOLEAN AppleIspDirectIdleTimeout(_In_ const NTASI_ISP_DEVICE *Device,
                                  _Out_ PLARGE_INTEGER Timeout)
{
    ULONGLONG since = Device->Direct.IdleSince;
    ULONGLONG limit, spent;

    Timeout->QuadPart = 0;
    if (Device->Backend == NULL || since == 0ULL)
        return FALSE;
    limit = (ULONGLONG)Device->Backend->FwIdleMs * 10000ULL;
    spent = KeQueryInterruptTime() - since;
    if (spent < limit)
        Timeout->QuadPart = -(LONGLONG)(limit - spent);
    return TRUE;
}

VOID AppleIspDirectIdlePowerOff(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;
    LARGE_INTEGER left;

    (VOID)KeWaitForSingleObject(&Device->RestartLock, Executive, KernelMode, FALSE, NULL);
    if (!Device->RuntimeUp || Device->Streaming || Device->CapturePin != NULL) {
        /* In use, or going down anyway.  The end of that use starts it again. */
        s->IdleSince = 0ULL;
    } else if (AppleIspDirectIdleTimeout(Device, &left) && left.QuadPart == 0) {
        /* Telemetry.Phase stays: it says how far the last bring-up came. */
        Device->Backend->Teardown(Device);
        s->IdleSince = 0ULL;
        s->NeedColdRestart = TRUE;
        s->IdleOff = TRUE;
        s->IdleOffCount++;
        AppleIspDirectLogStr(s, "IDLE_OFF n=0x");
        AppleIspDirectLogHex(s, s->IdleOffCount);
        AppleIspDirectLogStr(s, "\n");
        NTASI_ISP_INFO("%s idle for %lu ms: powered off (%lu)", Device->Backend->Name,
                       Device->Backend->FwIdleMs, s->IdleOffCount);
    }
    (VOID)KeReleaseMutex(&Device->RestartLock, FALSE);
}
