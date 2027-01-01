/* SPDX-License-Identifier: MIT */
/*
 * Updating the running driver without a restart (AppleAgxWddmHandover.h;
 * failure list: ../FAILURE-MODES-live-update.md).
 */

#include "../../../common/handover/AppleHandoverKey.h" /* before ntddk.h */

#include "AppleAgxWddmHandover.h"

#if APPLE_DISPLAY_DIRECT_SESSION

#define HANDOVER_TAG 'oHGA'
#define HANDOVER_PATH_CHARS 260u

/* The diagnosis of the last hand-over, one per direction, in the driver key. */
typedef enum _HANDOVER_STEP {
    HANDOVER_STEP_QUERY = 1,   /* Detail: enum agxw_handover_update */
    HANDOVER_STEP_STATE,       /* the GPU, the screen or the driver is not ready */
    HANDOVER_STEP_HOLD,
    HANDOVER_STEP_STOP,        /* another part of the stop failed; Detail: its stage << 8 | plan */
    HANDOVER_STEP_DISPLAY,
    HANDOVER_STEP_RENDER,
    HANDOVER_STEP_SESSION,
    HANDOVER_STEP_POINTER,     /* Detail: region << 32 | offset */
    HANDOVER_STEP_RECORD,
    HANDOVER_STEP_SAVED,
    HANDOVER_STEP_CLAIM,
    HANDOVER_STEP_ARM,
    HANDOVER_STEP_START,
    HANDOVER_STEP_DONE
} HANDOVER_STEP;

typedef struct _HANDOVER_NOTE {
    ULONG Step;
    LONG Status;
    ULONG64 Detail;
} HANDOVER_NOTE;

typedef enum _HANDOVER_PLAN {
    HANDOVER_PLAN_NONE = 0,
    HANDOVER_PLAN_ACCEPTED, /* the query-remove was accepted for an update */
    HANDOVER_PLAN_HELD      /* the GPU session is held, the DCP is read on */
} HANDOVER_PLAN;

typedef struct _HANDOVER_PATHS {
    WCHAR Service[HANDOVER_PATH_CHARS];
    WCHAR Named[HANDOVER_PATH_CHARS];
} HANDOVER_PATHS;

static PDRIVER_OBJECT HandoverDriver;
static WCHAR HandoverServiceKey[HANDOVER_PATH_CHARS]; /* empty: no hand-over */
static WCHAR HandoverOwnImage[HANDOVER_PATH_CHARS];
static volatile LONG HandoverPlan;
static volatile LONG HandoverHasDisplay; /* latched at Query: Direct DCP owner was active */

/* The service's key, or the volatile one below it that a record waits in. */
#define HANDOVER_KEY_NAME L"Handover"
#define HANDOVER_VALUE_NAME L"Record"

static VOID HandoverNote(PAGXW_ADAPTER Adapter, PCWSTR Name, HANDOVER_STEP Step, NTSTATUS Status,
                         ULONG64 Detail)
{
    HANDOVER_NOTE note = {(ULONG)Step, (LONG)Status, Detail};
    UNICODE_STRING name;
    HANDLE key = NULL;

    if (Adapter->PhysicalDeviceObject == NULL ||
        !NT_SUCCESS(IoOpenDeviceRegistryKey(Adapter->PhysicalDeviceObject,
                                            PLUGPLAY_REGKEY_DRIVER, KEY_WRITE, &key)))
        return;
    RtlInitUnicodeString(&name, Name);
    (VOID)ZwSetValueKey(key, &name, 0, REG_BINARY, &note, sizeof(note));
    ZwClose(key);
}

#define HANDOVER_LEAVE(Adapter, Step, Status, Detail) \
    HandoverNote((Adapter), L"AgxwHandoverLeft", (Step), (Status), (Detail))
#define HANDOVER_ARRIVE(Adapter, Step, Status, Detail) \
    HandoverNote((Adapter), L"AgxwHandoverTaken", (Step), (Status), (Detail))

/* One string value, always terminated. */
static BOOLEAN HandoverReadPath(HANDLE Key, PCWSTR Name, WCHAR Out[HANDOVER_PATH_CHARS])
{
    const ULONG bytes = FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data) +
                        HANDOVER_PATH_CHARS * sizeof(WCHAR);
    PKEY_VALUE_PARTIAL_INFORMATION info;
    UNICODE_STRING name;
    ULONG length = 0;
    BOOLEAN read = FALSE;

    Out[0] = L'\0';
    info = (PKEY_VALUE_PARTIAL_INFORMATION)ExAllocatePool2(POOL_FLAG_NON_PAGED, bytes,
                                                           HANDOVER_TAG);
    if (info == NULL)
        return FALSE;
    RtlInitUnicodeString(&name, Name);
    if (NT_SUCCESS(ZwQueryValueKey(Key, &name, KeyValuePartialInformation, info, bytes,
                                   &length)) &&
        (info->Type == REG_SZ || info->Type == REG_EXPAND_SZ) &&
        info->DataLength >= sizeof(WCHAR) && info->DataLength % sizeof(WCHAR) == 0u &&
        info->DataLength < HANDOVER_PATH_CHARS * sizeof(WCHAR))
    {
        RtlCopyMemory(Out, info->Data, info->DataLength);
        Out[info->DataLength / sizeof(WCHAR)] = L'\0';
        read = TRUE;
    }
    ExFreePoolWithTag(info, HANDOVER_TAG);
    return read;
}

static HANDLE HandoverOpenService(ACCESS_MASK Access)
{
    OBJECT_ATTRIBUTES attributes;
    UNICODE_STRING path;
    HANDLE key = NULL;

    if (HandoverServiceKey[0] == L'\0')
        return NULL;
    RtlInitUnicodeString(&path, HandoverServiceKey);
    InitializeObjectAttributes(&attributes, &path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL,
                               NULL);
    return NT_SUCCESS(ZwOpenKey(&key, Access, &attributes)) ? key : NULL;
}

VOID AgxwHandoverDriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    HANDLE service;

    HandoverDriver = DriverObject;
    if (RegistryPath->Length % sizeof(WCHAR) != 0u ||
        RegistryPath->Length >= sizeof(HandoverServiceKey))
        return;
    RtlCopyMemory(HandoverServiceKey, RegistryPath->Buffer, RegistryPath->Length);
    HandoverServiceKey[RegistryPath->Length / sizeof(WCHAR)] = L'\0';
    /* Read now: an install changes it while this image still runs (U1). */
    service = HandoverOpenService(KEY_QUERY_VALUE);
    if (service != NULL)
    {
        (VOID)HandoverReadPath(service, L"ImagePath", HandoverOwnImage);
        ZwClose(service);
    }
}

/* ---- The driver that leaves ----------------------------------------------------------- */

C_ASSERT(sizeof(WCHAR) == sizeof(uint16_t));

static int HandoverUpdateWanted(PAGXW_ADAPTER Adapter)
{
    int wanted = AGXW_HANDOVER_UPDATE_PATH;
    HANDOVER_PATHS *paths;
    ULONG version = 0;
    HANDLE key;

    paths = (HANDOVER_PATHS *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*paths), HANDOVER_TAG);
    if (paths == NULL)
        return wanted;
    key = HandoverOpenService(KEY_QUERY_VALUE);
    if (key != NULL)
    {
        (VOID)HandoverReadPath(key, L"ImagePath", paths->Service);
        ZwClose(key);
    }
    key = NULL;
    if (NT_SUCCESS(IoOpenDeviceRegistryKey(Adapter->PhysicalDeviceObject, PLUGPLAY_REGKEY_DRIVER,
                                           KEY_READ, &key)))
    {
        (VOID)HandoverReadPath(key, L"AgxwHandoverImage", paths->Named);
        ZwClose(key);
    }
    (VOID)AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject, L"AgxwHandoverVersion", &version);
    wanted = agxw_handover_update_wanted(
        (const uint16_t *)HandoverOwnImage, (const uint16_t *)paths->Service,
        (const uint16_t *)paths->Named, HANDOVER_PATH_CHARS, version);
    ExFreePoolWithTag(paths, HANDOVER_TAG);
    return wanted;
}

BOOLEAN AgxwHandoverQuery(PAGXW_ADAPTER Adapter)
{
    int wanted;
    BOOLEAN hasDisplay;

    (VOID)InterlockedExchange(&HandoverPlan, HANDOVER_PLAN_NONE);
    (VOID)InterlockedExchange(&HandoverHasDisplay, 0);
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return FALSE;
    wanted = HandoverUpdateWanted(Adapter);
    if (wanted != AGXW_HANDOVER_UPDATE_OK)
    {
        /* U1: a removal or a restart of the device is not worth a note. */
        if (wanted != AGXW_HANDOVER_UPDATE_SAME_IMAGE)
            HANDOVER_LEAVE(Adapter, HANDOVER_STEP_QUERY, STATUS_REVISION_MISMATCH, (ULONG)wanted);
        return FALSE;
    }
    if (MmIsDriverVerifying(HandoverDriver)) /* U8 */
    {
        HANDOVER_LEAVE(Adapter, HANDOVER_STEP_STATE, STATUS_NOT_SUPPORTED, 0);
        return FALSE;
    }
    if (!AgxwUnifiedStartAllowed(Adapter)) /* U22 */
    {
        HANDOVER_LEAVE(Adapter, HANDOVER_STEP_STATE, STATUS_ACCESS_DENIED, 4);
        return FALSE;
    }
    /* U5: a context that shows nothing is kept by its stop, not handed over. */
    if (!AgxwIsUnifiedOwner(Adapter) || !Adapter->Started || Adapter->Stopping ||
        !Adapter->DisplayStarted || Adapter->J813UnifiedKept || !Adapter->J813UnifiedShown)
    {
        HANDOVER_LEAVE(Adapter, HANDOVER_STEP_STATE, STATUS_INVALID_DEVICE_STATE, 1);
        return FALSE;
    }
    if (!AgxwG17RenderHandoverReady(Adapter))
    {
        HANDOVER_LEAVE(Adapter, HANDOVER_STEP_STATE, STATUS_INVALID_DEVICE_STATE, 2);
        return FALSE;
    }
    hasDisplay = AppleDisplayDirectOwnerActive();
    if (hasDisplay && !AppleDisplayDirectOwnerHandoverReady())
    {
        HANDOVER_LEAVE(Adapter, HANDOVER_STEP_STATE, STATUS_INVALID_DEVICE_STATE, 3);
        return FALSE;
    }
    HANDOVER_LEAVE(Adapter, HANDOVER_STEP_QUERY, STATUS_SUCCESS, hasDisplay ? 1u : 0u);
    (VOID)InterlockedExchange(&HandoverHasDisplay, hasDisplay ? 1 : 0);
    (VOID)InterlockedExchange(&HandoverPlan, HANDOVER_PLAN_ACCEPTED);
    return TRUE;
}

VOID AgxwHandoverCancel(VOID)
{
    /* U6: nothing was done for an accepted plan yet. */
    if (InterlockedCompareExchange(&HandoverPlan, HANDOVER_PLAN_NONE, HANDOVER_PLAN_ACCEPTED) ==
        HANDOVER_PLAN_ACCEPTED)
        (VOID)InterlockedExchange(&HandoverHasDisplay, 0);
}

BOOLEAN AgxwHandoverHold(PAGXW_ADAPTER Adapter)
{
    const LONG plan = InterlockedCompareExchange(&HandoverPlan, 0, 0);
    BOOLEAN hasDisplay;
    NTSTATUS status;

    if (plan != HANDOVER_PLAN_ACCEPTED)
        return plan == HANDOVER_PLAN_HELD;
    hasDisplay = InterlockedCompareExchange(&HandoverHasDisplay, 0, 0) != 0;
    if (hasDisplay != AppleDisplayDirectOwnerActive())
    {
        HANDOVER_LEAVE(Adapter, HANDOVER_STEP_HOLD, STATUS_INVALID_DEVICE_STATE, 1);
        (VOID)InterlockedExchange(&HandoverHasDisplay, 0);
        (VOID)InterlockedExchange(&HandoverPlan, HANDOVER_PLAN_NONE);
        return FALSE;
    }
    status = AgxwG17RenderHandoverHold(Adapter);
    if (!NT_SUCCESS(status))
    {
        HANDOVER_LEAVE(Adapter, HANDOVER_STEP_HOLD, status, 0);
        (VOID)InterlockedExchange(&HandoverHasDisplay, 0);
        (VOID)InterlockedExchange(&HandoverPlan, HANDOVER_PLAN_NONE);
        return FALSE;
    }
    /* Before the display stops: it would silence its mailbox. */
    if (hasDisplay)
        AppleDisplayDirectIrqKeep(TRUE);
    (VOID)InterlockedExchange(&HandoverPlan, HANDOVER_PLAN_HELD);
    return TRUE;
}

VOID AgxwHandoverAbandon(PAGXW_ADAPTER Adapter)
{
    const LONG plan = InterlockedExchange(&HandoverPlan, HANDOVER_PLAN_NONE);
    const BOOLEAN hasDisplay = InterlockedExchange(&HandoverHasDisplay, 0) != 0;

    if (plan == HANDOVER_PLAN_NONE)
        return;
    HANDOVER_LEAVE(Adapter, HANDOVER_STEP_STOP, STATUS_CANCELLED,
                   Adapter->J813UnifiedStopStage << 8 | (ULONG)plan);
    if (hasDisplay)
        AppleDisplayDirectIrqKeep(FALSE);
    AgxwG17SessionHandoverEnd(Adapter);
}

static VOID HandoverSizes(uint32_t Sizes[AGXW_HANDOVER_SIZES])
{
    RtlZeroMemory(Sizes, AGXW_HANDOVER_SIZES * sizeof(uint32_t));
    Sizes[0] = (uint32_t)sizeof(AGXW_HANDOVER_RECORD);
    AgxwG17SessionHandoverSizes(&Sizes[1], &Sizes[2]);
    AgxwG17RenderHandoverSizes(&Sizes[3], &Sizes[4]);
    AppleDisplayDirectHandoverSizes(&Sizes[5], &Sizes[6]);
    Sizes[7] = (uint32_t)sizeof(APPLE_DISPLAY_DIRECT_CARRY);
}

/* U11: no structure may name this image, this adapter or its render state. The
 * detaches clear what they know; this finds what a later change forgot. */
static BOOLEAN HandoverNamesUs(PAGXW_ADAPTER Adapter, const VOID *Render, SIZE_T RenderBytes,
                               const AGXW_HANDOVER_RECORD *Record,
                               const uint32_t Sizes[AGXW_HANDOVER_SIZES], ULONG64 *Where)
{
    const struct
    {
        const VOID *Base;
        SIZE_T Bytes;
    } region[] = {
        {Record, sizeof(*Record)},
        {Record->Gpu.Platform, Sizes[1]},
        {Record->Gpu.Job, Record->Gpu.Job != NULL ? Sizes[3] : 0u},
        {Record->Display.Session, Record->HasDisplay != 0u ? Sizes[5] : 0u},
        {Record->Display.Probe, Record->HasDisplay != 0u ? Sizes[6] : 0u},
    };
    const uint64_t range[][2] = {
        {(uint64_t)(ULONG_PTR)HandoverDriver->DriverStart, HandoverDriver->DriverSize},
        {(uint64_t)(ULONG_PTR)Adapter, sizeof(*Adapter)},
        {(uint64_t)(ULONG_PTR)Render, RenderBytes},
    };

    for (ULONG i = 0; i < RTL_NUMBER_OF(region); i++)
        for (ULONG r = 0; r < RTL_NUMBER_OF(range); r++)
        {
            const size_t at = agxw_handover_find_pointer(region[i].Base, region[i].Bytes,
                                                         range[r][0], range[r][0] + range[r][1]);

            if (at != SIZE_MAX)
            {
                *Where = ((ULONG64)(i + 1u) << 40) | ((ULONG64)r << 32) | (ULONG)at;
                return TRUE;
            }
        }
    return FALSE;
}

/* U13: a kernel address is in there, so only the system may read or write the key. */
static NTSTATUS HandoverWriteTicket(const AGXW_HANDOVER_TICKET *Ticket)
{
    HANDLE service = HandoverOpenService(KEY_CREATE_SUB_KEY);
    NTSTATUS status;
    HANDLE key;

    if (service == NULL)
        return STATUS_OBJECT_PATH_NOT_FOUND;
    key = AppleHandoverKeyCreate(service, HANDOVER_KEY_NAME);
    ZwClose(service);
    if (key == NULL)
        return STATUS_ACCESS_DENIED;
    status = AppleHandoverKeyWrite(key, HANDOVER_VALUE_NAME, REG_BINARY, Ticket, sizeof(*Ticket));
    if (!NT_SUCCESS(status))
        (VOID)ZwDeleteKey(key);
    ZwClose(key);
    return status;
}

VOID AgxwHandoverSave(PAGXW_ADAPTER Adapter)
{
    uint32_t sizes[AGXW_HANDOVER_SIZES];
    AGXW_HANDOVER_TICKET ticket;
    AGXW_HANDOVER_RECORD *record;
    HANDOVER_STEP step;
    ULONG64 detail = 0;
    SIZE_T renderBytes;
    PVOID render;
    NTSTATUS status;

    const BOOLEAN hasDisplay = InterlockedCompareExchange(&HandoverHasDisplay, 0, 0) != 0;

    if (InterlockedCompareExchange(&HandoverPlan, 0, 0) != HANDOVER_PLAN_HELD)
    {
        AgxwHandoverAbandon(Adapter);
        return;
    }
    record = (AGXW_HANDOVER_RECORD *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*record),
                                                     HANDOVER_TAG);
    if (record == NULL)
    {
        AgxwHandoverAbandon(Adapter);
        return;
    }
    render = AgxwG17RenderHandoverState(Adapter, &renderBytes); /* while it can be found */
    /* Each of the first two leaves a stopped driver behind when it fails, as
     * without a hand-over. A failure after the third leaves the firmware idle
     * and held; the next driver finds no record (U15). */
    step = HANDOVER_STEP_DISPLAY;
    record->HasDisplay = hasDisplay ? 1u : 0u;
    status = hasDisplay ? AppleDisplayLibraryHandoverRelease(&record->Display) : STATUS_SUCCESS;
    if (NT_SUCCESS(status))
    {
        step = HANDOVER_STEP_RENDER;
        status = AgxwG17RenderHandoverRelease(Adapter, &record->Gpu);
    }
    if (NT_SUCCESS(status))
    {
        step = HANDOVER_STEP_SESSION;
        AgxwG17PrimaryPoolHandoverRelease(Adapter, &record->Gpu);
        status = AgxwG17SessionHandoverRelease(Adapter, &record->Gpu);
    }
    if (!NT_SUCCESS(status))
    {
        AgxwHandoverAbandon(Adapter);
        HANDOVER_LEAVE(Adapter, step, status, 0);
        return; /* the record's parts may still be in use: it stays */
    }
    (VOID)InterlockedExchange(&HandoverPlan, HANDOVER_PLAN_NONE);
    (VOID)InterlockedExchange(&HandoverHasDisplay, 0);

    HandoverSizes(sizes);
    step = HANDOVER_STEP_POINTER;
    if (HandoverNamesUs(Adapter, render, renderBytes, record, sizes, &detail))
        status = STATUS_INVALID_ADDRESS;
    else
    {
        step = HANDOVER_STEP_RECORD;
        agxw_handover_seal(record, sizeof(*record), sizes);
        RtlZeroMemory(&ticket, sizeof(ticket));
        ticket.Record = (ULONG64)(ULONG_PTR)record;
        agxw_handover_seal(&ticket, sizeof(ticket), sizes);
        KeMemoryBarrier();
        status = HandoverWriteTicket(&ticket);
    }
    if (!NT_SUCCESS(status) && hasDisplay)
        AppleDisplayDirectIrqKeep(FALSE);
    HANDOVER_LEAVE(Adapter, NT_SUCCESS(status) ? HANDOVER_STEP_SAVED : step, status, detail);
}

/* ---- The driver that arrives ---------------------------------------------------------- */

/* The ticket, taken out of the registry before anything follows it (U13).
 * STATUS_OBJECT_NAME_NOT_FOUND: there is none. */
static NTSTATUS HandoverTakeTicket(AGXW_HANDOVER_TICKET *Ticket)
{
    HANDLE service = HandoverOpenService(KEY_READ);
    NTSTATUS status, gone;
    BOOLEAN ours;
    HANDLE key;

    if (service == NULL)
        return STATUS_OBJECT_NAME_NOT_FOUND;
    key = AppleHandoverKeyOpen(service, HANDOVER_KEY_NAME, &ours);
    ZwClose(service);
    if (key == NULL)
        return STATUS_OBJECT_NAME_NOT_FOUND;
    status = AppleHandoverKeyRead(key, HANDOVER_VALUE_NAME, REG_BINARY, Ticket, sizeof(*Ticket));
    gone = ZwDeleteKey(key);
    ZwClose(key);
    if (!ours)
        return STATUS_ACCESS_DENIED;
    return NT_SUCCESS(status) ? gone : status;
}

VOID AgxwHandoverClaim(PAGXW_ADAPTER Adapter)
{
    uint32_t sizes[AGXW_HANDOVER_SIZES];
    AGXW_HANDOVER_TICKET ticket;
    AGXW_HANDOVER_RECORD *record = NULL;
    NTSTATUS status;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    status = HandoverTakeTicket(&ticket);
    if (status == STATUS_OBJECT_NAME_NOT_FOUND)
        return; /* the usual start */
    HandoverSizes(sizes);
    if (NT_SUCCESS(status) && !agxw_handover_check(&ticket, sizeof(ticket), sizes))
        status = STATUS_REVISION_MISMATCH;
    if (NT_SUCCESS(status))
    {
        record = (AGXW_HANDOVER_RECORD *)(ULONG_PTR)ticket.Record;
        if (!agxw_handover_check(record, sizeof(*record), sizes) || record->Gpu.Platform == NULL ||
            record->Gpu.Rings == NULL || record->Gpu.InterruptCount == 0u ||
            record->HasDisplay > 1u ||
            (record->HasDisplay != 0u &&
             (record->Display.Session == NULL || record->Display.Probe == NULL ||
              record->Display.Carry == NULL)))
            status = STATUS_DATA_ERROR;
    }
    if (!NT_SUCCESS(status))
    {
        HANDOVER_ARRIVE(Adapter, HANDOVER_STEP_CLAIM, status, 0);
        return;
    }
    /* Both lines are level-high and may be up when they are connected (U12).
     * The interrupt routine answers them as long as Handover is set. */
    AgxwG17HandoverArm(Adapter, &record->Gpu);
    Adapter->Handover = record;
    if (record->HasDisplay != 0u && record->Display.MailboxPhys != 0u)
        status = AppleDisplayDirectIrqAdopt(record->Display.MailboxPhys,
                                            (SIZE_T)record->Display.MailboxLength,
                                            record->Display.PostOffice != 0u,
                                            record->Display.Carry);
    Adapter->HandoverStatus = (LONG)status;
    HANDOVER_ARRIVE(Adapter, HANDOVER_STEP_ARM, status, 0);
}

BOOLEAN AgxwHandoverUsable(const AGXW_ADAPTER *Adapter)
{
    return Adapter->Handover == NULL || NT_SUCCESS((NTSTATUS)Adapter->HandoverStatus);
}

NTSTATUS AgxwHandoverStarted(PAGXW_ADAPTER Adapter, NTSTATUS Status)
{
    AGXW_HANDOVER_RECORD *record = Adapter->Handover;

    if (record == NULL)
        return Status;
    if (!NT_SUCCESS(Status))
    {
        /* Handover stays set: the interrupt routine reads on, and the remove
         * keeps this context and what it was given (AgxwUnifiedKeepContext).
         * What it reads is for nobody any more (U17). */
        AgxwG17IrqSilence(Adapter);
        HANDOVER_ARRIVE(Adapter, HANDOVER_STEP_START, Status, 0);
        return STATUS_PNP_REBOOT_REQUIRED;
    }
    Adapter->Handover = NULL;
    if (record->Gpu.PrimaryRaw != NULL)
        ExFreePoolWithTag(record->Gpu.PrimaryRaw, 'pPGA');
    if (record->HasDisplay != 0u)
        AppleDisplayDirectHandoverFree(&record->Display);
    ExFreePoolWithTag(record, HANDOVER_TAG);
    HANDOVER_ARRIVE(Adapter, HANDOVER_STEP_DONE, STATUS_SUCCESS, 0);
    return Status;
}

#else /* no DCP session in this build: the driver stays until a restart */

VOID AgxwHandoverDriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    AGXW_UNUSED(DriverObject);
    AGXW_UNUSED(RegistryPath);
}

BOOLEAN AgxwHandoverQuery(PAGXW_ADAPTER Adapter)
{
    AGXW_UNUSED(Adapter);
    return FALSE;
}

VOID AgxwHandoverCancel(VOID) {}

BOOLEAN AgxwHandoverHold(PAGXW_ADAPTER Adapter)
{
    AGXW_UNUSED(Adapter);
    return FALSE;
}

VOID AgxwHandoverAbandon(PAGXW_ADAPTER Adapter) { AGXW_UNUSED(Adapter); }
VOID AgxwHandoverSave(PAGXW_ADAPTER Adapter) { AGXW_UNUSED(Adapter); }
VOID AgxwHandoverClaim(PAGXW_ADAPTER Adapter) { AGXW_UNUSED(Adapter); }

BOOLEAN AgxwHandoverUsable(const AGXW_ADAPTER *Adapter)
{
    AGXW_UNUSED(Adapter);
    return TRUE;
}

NTSTATUS AgxwHandoverStarted(PAGXW_ADAPTER Adapter, NTSTATUS Status)
{
    AGXW_UNUSED(Adapter);
    return Status;
}

#endif
