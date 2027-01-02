/* SPDX-License-Identifier: MIT */

#include "AppleSmcGpio.h"

/* After AppleSmcGpio.h: acpiioct.h is written against ntddk.h's typedefs. */
#include <acpiioct.h>

#include "../../common/acpi/agx_dsd.h"
#include "../../include/AppleSocSleepGate.h"
#include "../../common/adt/AppleAdtWin.h"

/* Room for the SMCG _DSD (a few dozen properties); a longer one fails closed. */
#define APPLE_SMCGPIO_DSD_REPLY_BYTES 4096u
#define APPLE_SMCGPIO_DSD_TIMEOUT_SECONDS 2
#define APPLE_SMCGPIO_POOL_TAG 'GcmS'

/*
 * GpioClx client miniport for the J414s SMC GPIO block, ACPI\NTAS0052.
 *
 *   AppleMtpHid --GpioIo connections 0/1--> GpioClx (msgpioclx.sys)
 *       --CLIENT_* callbacks--> this miniport
 *       --smc_write_u32("gP%02x", CMD_OUTPUT|level)--> AppleSmcHw
 *       --RTKit ep 0x20 over the SMC ASC mailbox--> SMC coprocessor
 *
 * Controller shape: one bank of 64 output-only pins with no interrupt
 * support, dispatched at PASSIVE_LEVEL (MemoryMappedController = 0), I/O
 * formatted as masks. Only pins 25 (afe-reset) and 26 (stm-reset) are
 * servable; everything else on this SMC drives unrelated power rails
 * (pin 22 is a PCIe port pwren) and is refused by the host-tested policy
 * core before any SMC write is planned.
 *
 * FAIL-CLOSED SCOPE (drivers/AppleSmcGpio/README.md): an SMC
 * transport failure must disable only the MTP multitouch endpoint, never
 * the keyboard. StartController therefore succeeds even when the SMC
 * session cannot boot: the controller comes up, the GpioIo connections
 * resolve, and every pin operation is refused with
 * STATUS_DEVICE_NOT_READY until a later bounded boot retry succeeds.
 * AppleMtpHid's existing per-interface handling turns those refusals into
 * a disabled multitouch endpoint while its keyboard VHF child keeps
 * working. Failing controller start instead would leave nothing for the
 * consumer to bind and would surface as a resource failure on NTAS0050.
 *
 * The miniport never stops or sleeps the SMC coprocessor (it is the
 * system PMU), and it never connects the published mailbox interrupt: the
 * transport is strictly polled and bounded.
 */

#ifndef APPLE_SMCGPIO_ENABLE_DIAGNOSTICS
#define APPLE_SMCGPIO_ENABLE_DIAGNOSTICS 1
#endif

#if APPLE_SMCGPIO_ENABLE_DIAGNOSTICS
#define SMCGPIO_LOG(_level, _format, ...)                                  \
    KdPrintEx((DPFLTR_IHVDRIVER_ID, (_level),                              \
               "AppleSmcGpio: " _format, __VA_ARGS__))
#else
#define SMCGPIO_LOG(_level, _format, ...) do { } while (0)
#endif

/* -- telemetry ------------------------------------------------------------- *
 *
 * A fixed-width REG_BINARY record on this driver's OWN software key
 * (PLUGPLAY_REGKEY_DRIVER), never the device key -- a real defect in this
 * tree's AppleDisplay implementation lost device-key telemetry silently, and
 * every failure below is logged rather than swallowed.
 *
 * The reason it exists is above: StartController deliberately returns
 * STATUS_SUCCESS whether or not the SMC session booted, so from Windows a
 * miniport whose RTKit handshake failed and one whose handshake worked are the
 * same started devnode.  session_boot_status and shmem_address are the
 * difference, and nothing else records them.  See AppleSmcGpioTelemetry.h.
 */

/*
 * GUID_DEVINTERFACE_APPLE_SMC publication happens in EvtDeviceAdd, before
 * GpioClx has allocated the controller context this record lives in, so it is
 * parked here and folded in at PrepareController.  A single static is
 * unambiguous by construction: AppleSmcHw.h forbids two SMC devnodes existing
 * at once (both would describe the same mailbox and would corrupt each other),
 * so there is exactly one controller on this SoC.
 */
static NTSTATUS AppleSmcGpioInterfaceStatus = STATUS_UNSUCCESSFUL;

/* Same parked-static pattern, same reason: the preprocess callback is
 * assigned in EvtDeviceAdd, before the controller context exists. */
static NTSTATUS AppleSmcGpioPreprocessStatus = STATUS_UNSUCCESSFUL;

/*
 * The controller context, published for the DEVICE_CONTROL preprocess path
 * (which GpioClx hands no context) between PrepareController and
 * ReleaseController.  NULL means "let GpioClx answer", which is the
 * pre-preprocess status quo.  Only ever read or written under
 * AppleSmcGpioHwLock.
 */
static PAPPLE_SMCGPIO_CONTEXT AppleSmcGpioDiagContext;

/*
 * Serializes every SMC mailbox transaction (and the telemetry it records).
 * GpioClx serializes its own client callbacks against each other, but the
 * diagnostic preprocess below runs entirely outside GpioClx, so without
 * this lock a battery key read could interleave with an MTP reset-line
 * write inside one RTKit mailbox exchange and corrupt both.  A wait lock,
 * not a fast mutex, because the paths under it publish the telemetry
 * registry value, which requires PASSIVE_LEVEL.  Never held across a call
 * into GpioClx, so no ordering cycle with its internal locks can form.
 */
static WDFWAITLOCK AppleSmcGpioHwLock;

/*
 * The SoC sleep: this driver owns the "smc" role of the gate
 * (include/AppleSocSleepGate.h) and the SMC side of a sleep
 * (AppleSmcGpioCore.h W1..W16).  Between two holds of the lock no command
 * runs, so the role is "down" then.  Failure modes of the wiring:
 *
 * D1. A command runs while the role is voted down.  Every hold goes through
 *     AppleSmcGpioLock, which calls the member's Starting before anything
 *     else runs under the lock; only AppleSmcGpioUnlock votes, last.
 * D2. The lock is dropped inside one operation (FanEnterManual's waits):
 *     another hold's release would vote in the middle of it.  The operation
 *     counts itself open; no release votes while one is.
 * D3. The gate's callback runs outside the lock, on the PEP's thread.  It
 *     only binds the member and votes as the member's State says (atomics);
 *     the wake state is touched under the lock only: the next hold sees the
 *     new gate and registers.
 * D4. Our own HELLO reaches our own callback, with a pointer to a pointer as
 *     Argument2.  Only ANNOUNCE and QUERY carry a gate.
 * D5. A session boot inside a hold (start, ensure-session, the restart) goes
 *     around the helpers, so nothing recurses; the release registers the new
 *     buffer before any vote (W15).
 * D6. The controller stops (D0 exit) or goes away: op 7 with 0 first, so
 *     Aura never holds a buffer nobody watches.  A stopped controller never
 *     votes, so the SoC does not sleep then (fail-closed).
 * D7. The driver unloads: the callback registration goes first (no callback
 *     into an unloaded image), then the vote (Leave).  It is made last in
 *     DriverEntry, so no failure path there has one to undo.
 * D8. No context (before PrepareController, after ReleaseController):
 *     nothing to sync and no vote.
 */
static APPLE_SOC_SLEEP_MEMBER AppleSmcGpioMember;
/* Under AppleSmcGpioHwLock, as everything below. */
static struct ntasi_smc_wake AppleSmcGpioWake;
static APPLE_SOC_SLEEP_GATE *AppleSmcGpioGateSeen; /* D3 */
static ULONG AppleSmcGpioOpenOps;                  /* D2 */
static PCALLBACK_OBJECT AppleSmcGpioGateObject;
static PVOID AppleSmcGpioGateRegistration;
/* What a hardware run reads back (AppleSmcGpioPublishWakeDiag). */
static uint64_t AppleSmcGpioWakeLastWord;
static ULONG AppleSmcGpioWakeOp7Calls;
static ULONG AppleSmcGpioWakeRestarts;
static ULONG AppleSmcGpioWakePublished[6];

static VOID AppleSmcGpioLock(VOID);
static VOID AppleSmcGpioUnlock(VOID);

typedef enum _APPLE_SMC_SHUTDOWN_ACTION {
    AppleSmcShutdownNoReboot = 0,
    AppleSmcShutdownReboot = 1,
    AppleSmcShutdownPowerOff = 2
} APPLE_SMC_SHUTDOWN_ACTION;

NTSYSAPI NTSTATUS NTAPI NtShutdownSystem(_In_ APPLE_SMC_SHUTDOWN_ACTION Action);

#define APPLE_SMC_FAN_MODE_AUTO   0u
#define APPLE_SMC_FAN_MODE_MANUAL 1u
#define APPLE_SMC_FAN_MODE_SYSTEM 3u

static VOID AppleSmcGpioStartThermalWatchdog(PAPPLE_SMCGPIO_CONTEXT Context);
static VOID AppleSmcGpioStopThermalWatchdog(PAPPLE_SMCGPIO_CONTEXT Context);
static VOID AppleSmcGpioFansReleaseAllLocked(PAPPLE_SMCGPIO_CONTEXT Context);

/*
 * The preprocess decision and the wire ABI are pinned in the host-tested
 * policy core as plain numbers; these ties make drift a build break.
 */
C_ASSERT(NTASI_SMCGPIO_DIAG_IOCTL == IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION);
C_ASSERT(sizeof(APPLE_SMCGPIO_DIAG_IN) == NTASI_SMCGPIO_DIAG_IN_SIZE);
/* The version-2 input struct ends exactly at the v3 fan fields. */
C_ASSERT(FIELD_OFFSET(APPLE_SMCGPIO_DIAG_IN, FanIndex) ==
         APPLE_SMCGPIO_DIAG_IN_V2_SIZE);
C_ASSERT(sizeof(APPLE_SMCGPIO_DIAG_OUT) == NTASI_SMCGPIO_DIAG_OUT_SIZE);

/* Stage is monotonic: it records the furthest point ever reached, so a session
 * that boots and then drops still says the handshake once worked. */
static VOID
AppleSmcGpioStageReached(
    PAPPLE_SMCGPIO_CONTEXT Context,
    enum apple_smc_gpio_stage Stage
    )
{
    if ((uint32_t)Stage > Context->StartTelemetry.stage)
        Context->StartTelemetry.stage = (uint32_t)Stage;
}

/* Flags that are statements about history, so a refresh must not clear them. */
#define APPLE_SMC_GPIO_TELEMETRY_STICKY_FLAGS                                \
    (APPLE_SMC_GPIO_TELEMETRY_FLAG_EVER_SESSION_UP |                         \
     APPLE_SMC_GPIO_TELEMETRY_FLAG_KEY_READ_OBSERVED |                       \
     APPLE_SMC_GPIO_TELEMETRY_FLAG_PIN_WRITTEN |                             \
     APPLE_SMC_GPIO_TELEMETRY_FLAG_PIN_REFUSED)

static VOID
AppleSmcGpioRefreshTelemetry(
    PAPPLE_SMCGPIO_CONTEXT Context
    )
{
    struct apple_smc_gpio_start_telemetry_v1 *record = &Context->StartTelemetry;
    uint32_t flags;

    record->signature = APPLE_SMC_GPIO_TELEMETRY_SIGNATURE;
    record->version = APPLE_SMC_GPIO_TELEMETRY_VERSION;
    record->size = (uint32_t)sizeof(*record);

    flags = record->flags & APPLE_SMC_GPIO_TELEMETRY_STICKY_FLAGS;
    if (Context->Hw.Mapped)
        flags |= APPLE_SMC_GPIO_TELEMETRY_FLAG_RESOURCES_MAPPED;
    if (NT_SUCCESS(AppleSmcGpioInterfaceStatus))
        flags |= APPLE_SMC_GPIO_TELEMETRY_FLAG_INTERFACE_PUBLISHED;
    if (NT_SUCCESS(AppleSmcGpioPreprocessStatus))
        flags |= APPLE_SMC_GPIO_TELEMETRY_FLAG_DIAG_PREPROCESS;
    if (AppleSmcHwIsUp(&Context->Hw)) {
        flags |= APPLE_SMC_GPIO_TELEMETRY_FLAG_SESSION_UP |
                 APPLE_SMC_GPIO_TELEMETRY_FLAG_EVER_SESSION_UP;
    }
    if (Context->Hw.Session.booted)
        flags |= APPLE_SMC_GPIO_TELEMETRY_FLAG_SESSION_BOOTED;
    if (Context->Hw.Session.booted && Context->Hw.Session.adopted)
        flags |= APPLE_SMC_GPIO_TELEMETRY_FLAG_SESSION_ADOPTED;
    if (Context->Hw.Session.crashed)
        flags |= APPLE_SMC_GPIO_TELEMETRY_FLAG_SESSION_CRASHED;
    if (Context->Hw.Session.shmem_valid)
        flags |= APPLE_SMC_GPIO_TELEMETRY_FLAG_SHMEM_VALID;
    if (Context->ConnectedMask != 0)
        flags |= APPLE_SMC_GPIO_TELEMETRY_FLAG_PINS_CONNECTED;
    if (Context->KeyReadsSucceeded != 0)
        flags |= APPLE_SMC_GPIO_TELEMETRY_FLAG_KEY_READ_OBSERVED;
    record->flags = flags;

    record->shmem_address = Context->Hw.Session.shmem_address;
    record->asc_physical = Context->Hw.Asc.Physical;
    record->sram_physical = Context->Hw.Sram.Physical;
    record->connected_mask = Context->ConnectedMask;
    record->asc_length = Context->Hw.Asc.Length;
    record->sram_length = Context->Hw.Sram.Length;
    record->interrupt_resource_count = Context->Hw.InterruptResourceCount;

    record->iop_power = Context->Hw.Session.iop_power;
    record->ap_power = Context->Hw.Session.ap_power;
    record->system_endpoints = Context->Hw.Session.system_endpoints;
    record->notification_count = Context->Hw.Session.notification_count;
    record->last_result_code = Context->Hw.Session.last_result_code;
    record->boot_attempts = Context->BootAttempts;
    record->boot_successes = Context->BootSuccesses;

    record->key_reads_attempted = Context->KeyReadsAttempted;
    record->key_reads_succeeded = Context->KeyReadsSucceeded;
    record->pin_writes = Context->PinWrites;
    record->diag_preprocess_served = Context->DiagPreprocessServed;

    /*
     * The success marker is written once and never cleared: its ABSENCE is
     * the evidence.  Zero here is a positive statement that the RTKit
     * handshake never completed with a validated shared-memory window --
     * which the devnode's own state cannot express, because StartController
     * succeeds either way.
     */
    if (Context->Hw.Session.booted && Context->Hw.Session.shmem_valid &&
        record->success_marker != APPLE_SMC_GPIO_TELEMETRY_SUCCESS_MARKER) {
        record->success_marker = APPLE_SMC_GPIO_TELEMETRY_SUCCESS_MARKER;
    }
}

/*
 * Material change only.  The IOCTL path is driven by AppleSmcBattery's poll
 * loop -- up to 22 key reads every few seconds -- so rewriting the record on
 * every read would turn a diagnostic into a hot registry writer.  Everything
 * compared here is a state transition; the counters ride along whenever one
 * happens (and the FIRST successful read is a transition, because it sets
 * first_key_read and the KEY_READ_OBSERVED flag).
 */
static BOOLEAN
AppleSmcGpioTelemetryChanged(
    const struct apple_smc_gpio_start_telemetry_v1 *Left,
    const struct apple_smc_gpio_start_telemetry_v1 *Right
    )
{
    if (Left->stage != Right->stage || Left->flags != Right->flags ||
        Left->success_marker != Right->success_marker ||
        Left->shmem_address != Right->shmem_address ||
        Left->connected_mask != Right->connected_mask ||
        Left->terminal_status != Right->terminal_status ||
        Left->prepare_status != Right->prepare_status ||
        Left->session_boot_status != Right->session_boot_status ||
        Left->last_retry_status != Right->last_retry_status ||
        Left->last_connect_status != Right->last_connect_status ||
        Left->last_write_status != Right->last_write_status ||
        Left->last_diag_status != Right->last_diag_status ||
        Left->first_key_bytes != Right->first_key_bytes)
        return TRUE;
    return (BOOLEAN)(RtlCompareMemory(Left->first_key_read,
                                      Right->first_key_read,
                                      sizeof(Left->first_key_read)) !=
                     sizeof(Left->first_key_read));
}

static VOID
AppleSmcGpioPublishTelemetry(
    PAPPLE_SMCGPIO_CONTEXT Context,
    BOOLEAN Force
    )
{
    DECLARE_CONST_UNICODE_STRING(valueName, APPLE_SMC_GPIO_TELEMETRY_VALUE);
    WDFKEY key;
    NTSTATUS status;

    PAGED_CODE();

    AppleSmcGpioRefreshTelemetry(Context);
    if (!Force && !AppleSmcGpioTelemetryChanged(&Context->StartTelemetry,
                                                &Context->PublishedTelemetry))
        return;

    if (Context->Device == NULL) {
        SMCGPIO_LOG(DPFLTR_ERROR_LEVEL,
                    "telemetry not published: no controller device yet\n");
        return;
    }
    status = WdfDeviceOpenRegistryKey(Context->Device, PLUGPLAY_REGKEY_DRIVER,
                                      KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES,
                                      &key);
    if (!NT_SUCCESS(status)) {
        SMCGPIO_LOG(DPFLTR_ERROR_LEVEL,
                    "telemetry not published: cannot open the driver registry "
                    "key (%08lX)\n", (ULONG)status);
        return;
    }
    status = WdfRegistryAssignValue(key, &valueName, REG_BINARY,
                                    (ULONG)sizeof(Context->StartTelemetry),
                                    &Context->StartTelemetry);
    if (!NT_SUCCESS(status)) {
        SMCGPIO_LOG(DPFLTR_ERROR_LEVEL,
                    "telemetry not published: WdfRegistryAssignValue failed "
                    "(%08lX)\n", (ULONG)status);
    } else {
        Context->PublishedTelemetry = Context->StartTelemetry;
    }
    WdfRegistryClose(key);
}

/*
 * One counted SMC session boot.  Every caller records the result into a
 * different telemetry field, so the status is returned rather than stored
 * here: StartController's copy is the one that is otherwise discarded.
 */
static NTSTATUS
AppleSmcGpioBootSession(
    PAPPLE_SMCGPIO_CONTEXT Context
    )
{
    NTSTATUS status;

    if (Context->BootAttempts != MAXULONG)
        Context->BootAttempts++;
    status = AppleSmcHwStart(&Context->Hw);
    if (NT_SUCCESS(status) && Context->BootSuccesses != MAXULONG)
        Context->BootSuccesses++;
    if (NT_SUCCESS(status)) {
        Context->FanCountProbed = FALSE;
        ntasi_smc_wake_booted(&AppleSmcGpioWake); /* W15 */
    }
    return status;
}

/* -- the SoC sleep gate (D1..D8 above) -------------------------------------- */

static uint64_t
AppleSmcGpioWakeSmcBuffer(void *Ctx, uint64_t Pa)
{
    APPLE_SOC_SLEEP_GATE *gate = AppleSmcGpioMember.Gate;

    uint64_t word;

    UNREFERENCED_PARAMETER(Ctx);
    if (gate == NULL || gate->SmcBuffer == NULL)
        return 0;
    word = gate->SmcBuffer(gate, Pa);
    if (AppleSmcGpioWakeOp7Calls != MAXULONG)
        AppleSmcGpioWakeOp7Calls++;
    if (Pa != 0)
        AppleSmcGpioWakeLastWord = word;
    return word;
}

static uint64_t
AppleSmcGpioWakeShmem(void *Ctx)
{
    PAPPLE_SMCGPIO_CONTEXT context = Ctx;

    if (!AppleSmcHwIsUp(&context->Hw) || !context->Hw.Session.shmem_valid)
        return 0;
    return context->Hw.Session.shmem_address;
}

/* W6: a sleep's command was answered late; the session starts again. */
static bool
AppleSmcGpioWakeBoot(void *Ctx)
{
    PAPPLE_SMCGPIO_CONTEXT context = Ctx;
    NTSTATUS status;

    if (AppleSmcGpioWakeRestarts != MAXULONG)
        AppleSmcGpioWakeRestarts++;
    AppleSmcHwStop(&context->Hw);
    status = AppleSmcGpioBootSession(context);
    context->StartTelemetry.last_retry_status = (int32_t)status;
    SMCGPIO_LOG(NT_SUCCESS(status) ? DPFLTR_INFO_LEVEL : DPFLTR_ERROR_LEVEL,
                "SMC session restarted after a SoC sleep (%08lX)\n",
                (ULONG)status);
    return NT_SUCCESS(status);
}

static bool
AppleSmcGpioWakeSetNextId(void *Ctx, uint8_t Id)
{
    PAPPLE_SMCGPIO_CONTEXT context = Ctx;

    return ntasi_smc_session_set_next_id(&context->Hw.Session, Id);
}

static bool
AppleSmcGpioWakeWriteU32(void *Ctx, uint32_t Key, uint32_t Value)
{
    PAPPLE_SMCGPIO_CONTEXT context = Ctx;

    return NT_SUCCESS(AppleSmcHwWriteU32(&context->Hw, Key, Value));
}

/* PASSIVE_LEVEL: every caller holds the wait lock. */
static void
AppleSmcGpioWakeDelayMs(void *Ctx, uint32_t Ms)
{
    LARGE_INTEGER delay;

    UNREFERENCED_PARAMETER(Ctx);
    delay.QuadPart = -(LONGLONG)Ms * 10000LL;
    (VOID)KeDelayExecutionThread(KernelMode, FALSE, &delay);
}

static const struct ntasi_smc_wake_ops AppleSmcGpioWakeOps = {
    .smc_buffer = AppleSmcGpioWakeSmcBuffer,
    .shmem = AppleSmcGpioWakeShmem,
    .boot = AppleSmcGpioWakeBoot,
    .set_next_id = AppleSmcGpioWakeSetNextId,
    .write_u32 = AppleSmcGpioWakeWriteU32,
    .delay_ms = AppleSmcGpioWakeDelayMs,
};

/* D1, D3, D8: every hold of the SMC lock starts here. */
static VOID
AppleSmcGpioLock(VOID)
{
    PAPPLE_SMCGPIO_CONTEXT context;
    APPLE_SOC_SLEEP_GATE *gate;

    WdfWaitLockAcquire(AppleSmcGpioHwLock, NULL);
    /* W4: kept as "register" until a hold has a session to register. */
    if (AppleSocSleepMemberStarting(&AppleSmcGpioMember) != 0)
        ntasi_smc_wake_ask(&AppleSmcGpioWake);
    gate = AppleSmcGpioMember.Gate;
    if (gate != AppleSmcGpioGateSeen) {
        AppleSmcGpioGateSeen = gate; /* D3, W13 */
        ntasi_smc_wake_ask(&AppleSmcGpioWake);
    }
    context = AppleSmcGpioDiagContext;
    if (gate != NULL && context != NULL)
        ntasi_smc_wake_sync(&AppleSmcGpioWake, &AppleSmcGpioWakeOps, context,
                            false);
}

/*
 * Plain DWORDs in the driver key, rewritten only when one changed: the op 7
 * word last read, how often op 7 and the restart ran, and the wake state
 * (bit 0 registered, 1 register owed, 2 restart owed, 3 next id owed,
 * 4 waka owed, 5 pmVC owed, 6 stuck, 7 a word was read, 8 gate bound,
 * bits 16..23 failures this sleep).  PASSIVE_LEVEL, under the lock.
 */
static VOID
AppleSmcGpioPublishWakeDiag(
    PAPPLE_SMCGPIO_CONTEXT Context
    )
{
    static const PCWSTR names[RTL_NUMBER_OF(AppleSmcGpioWakePublished)] = {
        L"AppleSmcGpioWakeState",
        L"AppleSmcGpioWakeWakes",
        L"AppleSmcGpioWakeLastWordLow",
        L"AppleSmcGpioWakeLastWordHigh",
        L"AppleSmcGpioWakeOp7Calls",
        L"AppleSmcGpioWakeRestarts",
    };
    const struct ntasi_smc_wake *w = &AppleSmcGpioWake;
    ULONG values[RTL_NUMBER_OF(names)];
    WDFKEY key;
    ULONG index;

    values[0] = (w->registered ? 1u : 0u) | (w->ask ? 2u : 0u) |
                (w->restart ? 4u : 0u) | (w->next_id_owed ? 8u : 0u) |
                (w->waka ? 0x10u : 0u) | (w->pmvc ? 0x20u : 0u) |
                (w->stuck ? 0x40u : 0u) | (w->known ? 0x80u : 0u) |
                (AppleSmcGpioMember.Gate != NULL ? 0x100u : 0u) |
                ((w->failures & 0xffu) << 16);
    values[1] = w->wakes;
    values[2] = (ULONG)AppleSmcGpioWakeLastWord;
    values[3] = (ULONG)(AppleSmcGpioWakeLastWord >> 32);
    values[4] = AppleSmcGpioWakeOp7Calls;
    values[5] = AppleSmcGpioWakeRestarts;
    if (Context->Device == NULL ||
        RtlCompareMemory(values, AppleSmcGpioWakePublished, sizeof(values)) ==
            sizeof(values))
        return;
    if (!NT_SUCCESS(WdfDeviceOpenRegistryKey(Context->Device,
                                             PLUGPLAY_REGKEY_DRIVER,
                                             KEY_SET_VALUE,
                                             WDF_NO_OBJECT_ATTRIBUTES, &key)))
        return;
    for (index = 0; index < RTL_NUMBER_OF(names); index++) {
        UNICODE_STRING name;

        RtlInitUnicodeString(&name, names[index]);
        (void)WdfRegistryAssignULong(key, &name, values[index]);
    }
    WdfRegistryClose(key);
    RtlCopyMemory(AppleSmcGpioWakePublished, values, sizeof(values));
}

/* D1, D2, D8, W16: every hold of the SMC lock ends here. */
static VOID
AppleSmcGpioUnlock(VOID)
{
    PAPPLE_SMCGPIO_CONTEXT context = AppleSmcGpioDiagContext;

    if (context != NULL && AppleSmcGpioMember.Gate != NULL &&
        AppleSmcGpioMember.Gate == AppleSmcGpioGateSeen &&
        AppleSmcGpioOpenOps == 0 &&
        ntasi_smc_wake_release(
            &AppleSmcGpioWake, &AppleSmcGpioWakeOps, context,
            AppleSmcHwIsUp(&context->Hw) != FALSE,
            ntasi_smc_session_answer_owed(&context->Hw.Session)))
        AppleSocSleepMemberStopped(&AppleSmcGpioMember);
    if (context != NULL)
        AppleSmcGpioPublishWakeDiag(context);
    WdfWaitLockRelease(AppleSmcGpioHwLock);
}

/* D6: under the lock, before the session goes. */
static VOID
AppleSmcGpioWakeDetach(VOID)
{
    if (AppleSmcGpioMember.Gate != NULL)
        (VOID)AppleSmcGpioWakeSmcBuffer(NULL, 0);
    ntasi_smc_wake_unregistered(&AppleSmcGpioWake);
}

/* D3, D4: the PEP's ANNOUNCE (gate ready) and QUERY (a standby epoch). */
static VOID
AppleSmcGpioGateCallback(PVOID Context, PVOID Argument1, PVOID Argument2)
{
    UNREFERENCED_PARAMETER(Context);
    if (Argument1 != APPLE_SOC_SLEEP_GATE_ANNOUNCE &&
        Argument1 != APPLE_SOC_SLEEP_GATE_QUERY)
        return;
    AppleSocSleepMemberQuery(&AppleSmcGpioMember, Argument2);
}

/* D7: last in DriverEntry.  Without a gate the driver runs as before. */
static VOID
AppleSmcGpioGateOpen(VOID)
{
    APPLE_SOC_SLEEP_GATE *gate = NULL;
    OBJECT_ATTRIBUTES oa;
    UNICODE_STRING name;

    RtlInitUnicodeString(&name, APPLE_SOC_SLEEP_GATE_CALLBACK_NAME);
    /* As the PEP opens it: whichever comes first creates it. */
    InitializeObjectAttributes(
        &oa, &name, OBJ_CASE_INSENSITIVE | OBJ_PERMANENT | OBJ_KERNEL_HANDLE,
        NULL, NULL);
    if (!NT_SUCCESS(ExCreateCallback(&AppleSmcGpioGateObject, &oa, TRUE,
                                     TRUE))) {
        AppleSmcGpioGateObject = NULL;
        return;
    }
    AppleSmcGpioGateRegistration = ExRegisterCallback(
        AppleSmcGpioGateObject, AppleSmcGpioGateCallback, NULL);
    if (AppleSmcGpioGateRegistration == NULL) {
        ObDereferenceObject(AppleSmcGpioGateObject);
        AppleSmcGpioGateObject = NULL;
        return;
    }
    /* A PEP that published already fills the pointer in; one that comes
     * later announces itself to the callback. */
    ExNotifyCallback(AppleSmcGpioGateObject, APPLE_SOC_SLEEP_GATE_HELLO, &gate);
    if (gate != NULL)
        AppleSocSleepMemberQuery(&AppleSmcGpioMember, gate);
}

/* D7 */
static VOID
AppleSmcGpioGateClose(VOID)
{
    if (AppleSmcGpioGateRegistration != NULL) {
        ExUnregisterCallback(AppleSmcGpioGateRegistration);
        AppleSmcGpioGateRegistration = NULL;
    }
    if (AppleSmcGpioGateObject != NULL) {
        ObDereferenceObject(AppleSmcGpioGateObject);
        AppleSmcGpioGateObject = NULL;
    }
    AppleSocSleepMemberLeave(&AppleSmcGpioMember);
}

NTSTATUS
DriverEntry(
    PDRIVER_OBJECT DriverObject,
    PUNICODE_STRING RegistryPath
    )
{
    GPIO_CLIENT_REGISTRATION_PACKET packet;
    WDF_OBJECT_ATTRIBUTES lockAttributes;
    WDF_DRIVER_CONFIG config;
    WDFDRIVER driver;
    NTSTATUS status;

    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);
    WDF_DRIVER_CONFIG_INIT(&config, AppleSmcGpioEvtDeviceAdd);
    config.EvtDriverUnload = AppleSmcGpioEvtDriverUnload;
    status = WdfDriverCreate(DriverObject, RegistryPath,
                             WDF_NO_OBJECT_ATTRIBUTES, &config, &driver);
    if (!NT_SUCCESS(status))
        return status;

    /* See the lock's definition for why it exists.  Created here, before
     * any device can, so every path below may assume it. */
    WDF_OBJECT_ATTRIBUTES_INIT(&lockAttributes);
    lockAttributes.ParentObject = driver;
    status = WdfWaitLockCreate(&lockAttributes, &AppleSmcGpioHwLock);
    if (!NT_SUCCESS(status))
        return status;
    AppleSocSleepMemberInit(&AppleSmcGpioMember, APPLE_SOC_ROLE_SMC);
    ntasi_smc_wake_init(&AppleSmcGpioWake);

    RtlZeroMemory(&packet, sizeof(packet));
    packet.Version = GPIO_CLIENT_VERSION;
    packet.Size = sizeof(packet);
    packet.ControllerContextSize = sizeof(APPLE_SMCGPIO_CONTEXT);
    packet.CLIENT_PrepareController = AppleSmcGpioPrepareController;
    packet.CLIENT_ReleaseController = AppleSmcGpioReleaseController;
    packet.CLIENT_StartController = AppleSmcGpioStartController;
    packet.CLIENT_StopController = AppleSmcGpioStopController;
    packet.CLIENT_QueryControllerBasicInformation =
        AppleSmcGpioQueryControllerBasicInformation;
    packet.CLIENT_EnableInterrupt = AppleSmcGpioEnableInterrupt;
    packet.CLIENT_DisableInterrupt = AppleSmcGpioDisableInterrupt;
    packet.CLIENT_MaskInterrupts = AppleSmcGpioMaskInterrupts;
    packet.CLIENT_UnmaskInterrupt = AppleSmcGpioUnmaskInterrupt;
    packet.CLIENT_QueryActiveInterrupts = AppleSmcGpioQueryActiveInterrupts;
    packet.CLIENT_ClearActiveInterrupts = AppleSmcGpioClearActiveInterrupts;
    packet.CLIENT_ConnectIoPins = AppleSmcGpioConnectIoPins;
    packet.CLIENT_DisconnectIoPins = AppleSmcGpioDisconnectIoPins;
    packet.CLIENT_ReadGpioPinsUsingMask = AppleSmcGpioReadGpioPinsUsingMask;
    packet.CLIENT_WriteGpioPinsUsingMask =
        AppleSmcGpioWriteGpioPinsUsingMask;
    packet.CLIENT_ControllerSpecificFunction =
        AppleSmcGpioControllerSpecificFunction;

    status = GPIO_CLX_RegisterClient(driver, &packet, RegistryPath);
    if (!NT_SUCCESS(status))
        return status;
    AppleSmcGpioGateOpen(); /* D7 */
    return STATUS_SUCCESS;
}

VOID
AppleSmcGpioEvtDriverUnload(
    WDFDRIVER Driver
    )
{
    AppleSmcGpioGateClose(); /* D7 */
    (VOID)GPIO_CLX_UnregisterClient(Driver);
}

NTSTATUS
AppleSmcGpioEvtDeviceAdd(
    WDFDRIVER Driver,
    PWDFDEVICE_INIT DeviceInit
    )
{
    WDF_OBJECT_ATTRIBUTES fdoAttributes;
    WDFDEVICE device;
    NTSTATUS status;

    status = GPIO_CLX_ProcessAddDevicePreDeviceCreate(Driver, DeviceInit,
                                                      &fdoAttributes);
    if (!NT_SUCCESS(status))
        return status;

    /*
     * Serve the diagnostic surface AHEAD of GpioClx's queues.  Measured on
     * the live J414s (msgpioclx 26100 ARM64): the class extension routes
     * IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION to
     * CLIENT_ControllerSpecificFunction only for resource-hub CONNECTION
     * handles, and completes it with STATUS_INVALID_DEVICE_REQUEST on a
     * device-interface handle -- the only handle AppleSmcBattery can open,
     * because BAT0's _CRS is empty by design.  So the interface published
     * below was a door to a wall: no battery key was ever readable.
     *
     * A WDM preprocess on our own DeviceInit runs before anything GpioClx
     * owns: the framework dispatches client-registered preprocess entries
     * before class-extension entries and before any queue, and this
     * msgpioclx claims the client preprocess slots only for IRP_MJ_POWER
     * and IRP_MJ_PNP (verified in its registration path), so
     * IRP_MJ_DEVICE_CONTROL is free.  The callback owns exactly the
     * diagnostic IOCTL on an interface handle -- the case GpioClx refuses
     * by construction -- and passes every other request down unchanged.
     *
     * Failure is NOT fatal, for the same reason the interface publication
     * below is not: the MTP reset lines must keep working even if nothing
     * else can.  Losing the preprocess costs the battery icon.
     */
    status = WdfDeviceInitAssignWdmIrpPreprocessCallback(
        DeviceInit, AppleSmcGpioEvtWdmIoctlPreprocess, IRP_MJ_DEVICE_CONTROL,
        NULL, 0);
    /* Kept for the telemetry record; PrepareController folds it in. */
    AppleSmcGpioPreprocessStatus = status;
    if (!NT_SUCCESS(status)) {
        SMCGPIO_LOG(DPFLTR_ERROR_LEVEL,
                    "diag IOCTL preprocess not registered (%08lX); pins "
                    "still work, battery reporting will not\n",
                    (ULONG)status);
    }

    /* Optional service. Registration failure must not take down the SMC. */
    status = WdfDeviceInitAssignWdmIrpPreprocessCallback(
        DeviceInit, AppleSmcGpioEvtInternalControl, IRP_MJ_INTERNAL_DEVICE_CONTROL,
        NULL, 0);
    if (!NT_SUCCESS(status))
        SMCGPIO_LOG(DPFLTR_WARNING_LEVEL, "N1 reset unavailable (%08lX)\n", (ULONG)status);

    status = WdfDeviceCreate(&DeviceInit, &fdoAttributes, &device);
    if (!NT_SUCCESS(status))
        return status;

    /*
     * Expose the SMC device interface so drivers on OTHER devnodes can reach
     * the read-only diagnostic surface below.  AppleSmcBattery.sys
     * (\_SB.BAT0, ACPI\NTAS0053) is the consumer: it has no SMC resources of
     * its own by design -- SMCG claims the ASC and SRAM windows exclusively,
     * and a second claimant would be a Code 12 -- so an interface handle is
     * the only way for it to read a battery key.
     *
     * Failure is NOT fatal, for the same reason StartController's is not: the
     * MTP reset lines are this miniport's job and they must keep working even
     * if nothing else can.  Losing the interface costs the battery icon.
     */
    status = WdfDeviceCreateDeviceInterface(
        device, &GUID_DEVINTERFACE_APPLE_SMC, NULL);
    /* Kept for the telemetry record; PrepareController folds it in. */
    AppleSmcGpioInterfaceStatus = status;
    if (!NT_SUCCESS(status)) {
        SMCGPIO_LOG(DPFLTR_ERROR_LEVEL,
                    "SMC device interface not published (%08lX); pins still "
                    "work, battery reporting will not\n", (ULONG)status);
    }

    return GPIO_CLX_ProcessAddDevicePostDeviceCreate(Driver, device);
}

/* -- controller lifecycle -------------------------------------------------- */

/*
 * The board's own ACPI data for this device (SMCG), from one _DSD
 * evaluation.  PASSIVE_LEVEL, PrepareController.
 *
 *  - "ntasp,smc-gpio-pin-afe-reset": the multitouch reset line
 *    SET_MTP_RESET may drive.  Mu publishes it per board, so a default
 *    install needs no hand-set value.  Every failure (no _DSD, a malformed
 *    package, an absent property, a pin outside the allow-list) leaves the
 *    mask 0, and SET_MTP_RESET then refuses with STATUS_NOT_SUPPORTED.
 *  - "ntasp,smc-gpio-key-format": the key family of this controller's pins,
 *    "gP%02x" (apple,smc-gpio) or "gp%02x" (apple,smc-low-gpio, where
 *    T603x boards such as J514s wire their MTP resets).  Every failure,
 *    including an absent property, keeps "gP%02x", what this driver always
 *    wrote, so a board that publishes nothing is unchanged.
 *
 * The parse is the tree's one ACPI package walker (agx_dsd.c), which
 * validates the whole properties package on every read.
 */
static VOID
AppleSmcGpioReadBoardDsd(
    PAPPLE_SMCGPIO_CONTEXT Context
    )
{
    ACPI_EVAL_INPUT_BUFFER input;
    WDF_MEMORY_DESCRIPTOR inputDescriptor;
    WDF_MEMORY_DESCRIPTOR outputDescriptor;
    WDF_REQUEST_SEND_OPTIONS options;
    const ACPI_EVAL_OUTPUT_BUFFER *output;
    PUCHAR reply;
    ULONG_PTR returned = 0;
    uint32_t pin = 0;
    uint64_t mask = 0;
    uint32_t format = NTASI_SMCGPIO_KEY_FORMAT_GPIO;
    char formatText[16];
    size_t argumentsSize = 0;
    NTSTATUS evalStatus;
    NTSTATUS status;
    int rc;

    PAGED_CODE();

    Context->MtpResetMask = 0;
    Context->AllowedPinMask = NTASI_SMCGPIO_ALLOWED_MASK;
    Context->KeyFormat = NTASI_SMCGPIO_KEY_FORMAT_GPIO;
    reply = ExAllocatePool2(POOL_FLAG_PAGED, APPLE_SMCGPIO_DSD_REPLY_BYTES,
                            APPLE_SMCGPIO_POOL_TAG);
    if (reply == NULL) {
        Context->MtpResetMaskStatus = STATUS_INSUFFICIENT_RESOURCES;
        Context->KeyFormatStatus = STATUS_INSUFFICIENT_RESOURCES;
        return;
    }

    RtlZeroMemory(&input, sizeof(input));
    input.Signature = ACPI_EVAL_INPUT_BUFFER_SIGNATURE;
    RtlCopyMemory(input.MethodName, "_DSD", sizeof(input.MethodName));
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&inputDescriptor, &input,
                                      (ULONG)sizeof(input));
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&outputDescriptor, reply,
                                      APPLE_SMCGPIO_DSD_REPLY_BYTES);
    WDF_REQUEST_SEND_OPTIONS_INIT(&options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(
        &options, WDF_REL_TIMEOUT_IN_SEC(APPLE_SMCGPIO_DSD_TIMEOUT_SECONDS));
    evalStatus = WdfIoTargetSendIoctlSynchronously(
        WdfDeviceGetIoTarget(Context->Device), NULL, IOCTL_ACPI_EVAL_METHOD,
        &inputDescriptor, &outputDescriptor, &options, &returned);

    output = (const ACPI_EVAL_OUTPUT_BUFFER *)reply;
    if (NT_SUCCESS(evalStatus) &&
        (returned < FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument) ||
         output->Signature != ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE ||
         output->Length > returned ||
         output->Length < FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument)))
        evalStatus = STATUS_ACPI_INVALID_DATA;
    if (NT_SUCCESS(evalStatus))
        argumentsSize = (size_t)(output->Length -
                                 FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER,
                                              Argument));

    status = evalStatus;
    if (NT_SUCCESS(status) &&
        ntasi_agx_dsd_parse_named_u32(
            output->Argument, argumentsSize, output->Count,
            "ntasp,smc-gpio-pin-afe-reset", &pin) != NTASI_AGX_DSD_OK)
        status = STATUS_NOT_FOUND;
    if (NT_SUCCESS(status) &&
        ntasi_smcgpio_mtp_reset_mask_any(pin, &mask) != NTASI_SMCGPIO_OK)
        status = STATUS_INVALID_PARAMETER;
    Context->MtpResetMaskStatus = status;
    if (NT_SUCCESS(status)) {
        Context->MtpResetMask = mask;
        Context->MtpAfePin = pin;
        Context->MtpAfePinValid = TRUE;
        Context->AllowedPinMask |= mask;
    }
    if (NT_SUCCESS(evalStatus)) {
        uint32_t stmPin = 0;
        if (ntasi_agx_dsd_parse_named_u32(
                output->Argument, argumentsSize, output->Count,
                "ntasp,smc-gpio-pin-stm-reset", &stmPin) == NTASI_AGX_DSD_OK &&
            ntasi_smcgpio_pin_valid(stmPin)) {
            Context->MtpStmPin = stmPin;
            Context->MtpStmPinValid = TRUE;
            Context->AllowedPinMask |= (UINT64_C(1) << stmPin);
        }
    }

    status = evalStatus;
    if (NT_SUCCESS(status)) {
        rc = ntasi_agx_dsd_parse_named_string(
            output->Argument, argumentsSize, output->Count,
            "ntasp,smc-gpio-key-format", formatText, sizeof(formatText));
        if (rc == NTASI_AGX_DSD_MISSING)
            status = STATUS_NOT_FOUND;
        else if (rc != NTASI_AGX_DSD_OK)
            status = STATUS_ACPI_INVALID_DATA;
        else if (ntasi_smcgpio_key_format_parse(formatText, &format) !=
                 NTASI_SMCGPIO_OK)
            status = STATUS_INVALID_PARAMETER;
    }
    Context->KeyFormatStatus = status;
    if (NT_SUCCESS(status))
        Context->KeyFormat = format;
    ExFreePoolWithTag(reply, APPLE_SMCGPIO_POOL_TAG);

    SMCGPIO_LOG(NT_SUCCESS(Context->MtpResetMaskStatus) ? DPFLTR_INFO_LEVEL
                                                        : DPFLTR_WARNING_LEVEL,
                "multitouch reset pin from _DSD: %lu, mask %016llX (%08lX)\n",
                (ULONG)pin, (unsigned long long)Context->MtpResetMask,
                (ULONG)Context->MtpResetMaskStatus);
    SMCGPIO_LOG(DPFLTR_INFO_LEVEL,
                "pin key format from _DSD: %s (%08lX)\n",
                Context->KeyFormat == NTASI_SMCGPIO_KEY_FORMAT_LOW_GPIO ?
                    "gp%02x" : "gP%02x",
                (ULONG)Context->KeyFormatStatus);
}

static VOID
AppleSmcGpioReadLiveAdtFunctions(PAPPLE_SMCGPIO_CONTEXT Context)
{
    APPLE_ADT_WIN_MAP full;
    APPLE_ADT_N1_RESET_INFO n1;
    APPLE_ADT_DP2HDMI_INFO *info;

    Context->N1ResetValid = FALSE;
    Context->N1ResetIs64  = FALSE;
    Context->N1ResetKey   = 0u;
    Context->N1ResetLo    = 0u;
    Context->N1ResetHi    = 0u;
    Context->Dp2HdmiValid = FALSE;
    if (!AppleAdtWinMapLive(&full))
        return;

    /* Extract the pKW4/pKW8 N1 reset key + output word dynamically from live
     * ADT /arm-io/apcie[0]/pci-bridge0/function-reset (verified against the
     * smc-pmu phandle); never accept a key from a client. */
    if (AppleAdtQueryN1Reset(full.Bytes, full.Size, &n1)) {
        Context->N1ResetValid = TRUE;
        Context->N1ResetIs64  = (n1.Is64 != 0u);
        Context->N1ResetKey   = n1.Key;
        Context->N1ResetLo    = n1.Lo;
        Context->N1ResetHi    = n1.Hi;
        SMCGPIO_LOG(DPFLTR_INFO_LEVEL,
                    "n1 live ADT reset key: 0x%08x (%s, lo=0x%08x, hi=0x%08x)\n",
                    Context->N1ResetKey,
                    Context->N1ResetIs64 ? "pKW8" : "pKW4",
                    Context->N1ResetLo, Context->N1ResetHi);
    }

    info = (APPLE_ADT_DP2HDMI_INFO *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*info), APPLE_SMCGPIO_POOL_TAG);
    if (info != NULL) {
        if (AppleAdtQueryDp2Hdmi(full.Bytes, full.Size, info) &&
            info->Dp2HdmiPwrValid && info->HdmiPwrValid) {
            Context->Dp2HdmiValid   = TRUE;
            Context->Dp2HdmiPwrIs64 = (info->Dp2HdmiPwrIs64 != 0u);
            Context->Dp2HdmiPwrKey  = info->Dp2HdmiPwrKey;
            Context->Dp2HdmiPwrLo   = info->Dp2HdmiPwrLo;
            Context->Dp2HdmiPwrHi   = info->Dp2HdmiPwrHi;
            Context->HdmiPwrIs64    = (info->HdmiPwrIs64 != 0u);
            Context->HdmiPwrKey     = info->HdmiPwrKey;
            Context->HdmiPwrLo      = info->HdmiPwrLo;
            Context->HdmiPwrHi      = info->HdmiPwrHi;
            SMCGPIO_LOG(DPFLTR_INFO_LEVEL,
                        "dp2hdmi live ADT keys: pwr=0x%08x(%s) hdmi=0x%08x(%s)\n",
                        Context->Dp2HdmiPwrKey,
                        Context->Dp2HdmiPwrIs64 ? "pKW8" : "pKW4",
                        Context->HdmiPwrKey,
                        Context->HdmiPwrIs64 ? "pKW8" : "pKW4");
        }
        ExFreePoolWithTag(info, APPLE_SMCGPIO_POOL_TAG);
    }
    {
        APPLE_ADT_MTP_RESET_INFO mtpInfo;

        if (AppleAdtQueryMtpReset(full.Bytes, full.Size, &mtpInfo)) {
            if (mtpInfo.AfeResetValid) {
                Context->MtpAfeResetValid = TRUE;
                Context->MtpAfeResetIs64  = (mtpInfo.AfeResetIs64 != 0u);
                Context->MtpAfeResetKey   = mtpInfo.AfeResetKey;
                Context->MtpAfeResetLo    = mtpInfo.AfeResetLo;
                Context->MtpAfeResetHi    = mtpInfo.AfeResetHi;
            }
            if (mtpInfo.StmResetValid) {
                Context->MtpStmResetValid = TRUE;
                Context->MtpStmResetIs64  = (mtpInfo.StmResetIs64 != 0u);
                Context->MtpStmResetKey   = mtpInfo.StmResetKey;
                Context->MtpStmResetLo    = mtpInfo.StmResetLo;
                Context->MtpStmResetHi    = mtpInfo.StmResetHi;
            }
            SMCGPIO_LOG(DPFLTR_INFO_LEVEL,
                        "mtp live ADT reset keys: afe=%08x(%s) stm=%08x(%s)\n",
                        Context->MtpAfeResetKey,
                        Context->MtpAfeResetIs64 ? "pKW8" : "pKW4",
                        Context->MtpStmResetKey,
                        Context->MtpStmResetIs64 ? "pKW8" : "pKW4");
        }
    }
    AppleAdtWinUnmap(&full);
}

static NTSTATUS
AppleSmcGpioWritePinLevel(
    PAPPLE_SMCGPIO_CONTEXT Context,
    ULONG Pin,
    BOOLEAN Level
    )
{
    uint32_t key;
    uint32_t command;

    if (Context->MtpAfePinValid && Pin == Context->MtpAfePin &&
        Context->MtpAfeResetValid && Context->MtpAfeResetIs64) {
        /* AppleMtpHid uses active-low Level (0 = assert reset, 1 = release);
         * SMC pKW8('pcIO', 0x10000, hi) encodes bit 0 = 1 as asserted and
         * bit 0 = 0 as released. */
        uint64_t val = ((uint64_t)Context->MtpAfeResetHi << 32) |
                       (uint64_t)((Context->MtpAfeResetLo & ~1u) | (Level ? 0u : 1u));
        return AppleSmcHwWriteU64(&Context->Hw, Context->MtpAfeResetKey, val);
    }
    if (Context->MtpStmPinValid && Pin == Context->MtpStmPin &&
        Context->MtpStmResetValid && Context->MtpStmResetIs64) {
        uint64_t val = ((uint64_t)Context->MtpStmResetHi << 32) |
                       (uint64_t)((Context->MtpStmResetLo & ~1u) | (Level ? 0u : 1u));
        return AppleSmcHwWriteU64(&Context->Hw, Context->MtpStmResetKey, val);
    }
    if (ntasi_smcgpio_key_for_pin_format((uint32_t)Pin, Context->KeyFormat,
                                         &key) != NTASI_SMCGPIO_OK)
        return STATUS_INVALID_PARAMETER;
    command = ntasi_smcgpio_output_command(Level ? 1 : 0);
    return AppleSmcHwWriteU32(&Context->Hw, key, command);
}

NTSTATUS
AppleSmcGpioPrepareController(
    WDFDEVICE Device,
    PVOID Context,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_SMCGPIO_CONTEXT context = Context;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(ResourcesRaw);

    RtlZeroMemory(context, sizeof(*context));
    context->Device = Device;
    context->MtpResetLastLevel = MAXULONG;
    /* GpioClx allocates this context, so DEVICE_ADD is recorded here: the
     * only way to reach PrepareController is through EvtDeviceAdd. */
    AppleSmcGpioStageReached(context, APPLE_SMC_GPIO_STAGE_DEVICE_ADD);
    status = AppleSmcHwPrepare(&context->Hw, ResourcesTranslated);
    context->StartTelemetry.prepare_status = (int32_t)status;
    context->StartTelemetry.terminal_status = (int32_t)status;
    if (!NT_SUCCESS(status)) {
        SMCGPIO_LOG(DPFLTR_ERROR_LEVEL,
                    "resource contract violated (%08lX)\n", (ULONG)status);
        AppleSmcGpioPublishTelemetry(context, TRUE);
        return status;
    }
    SMCGPIO_LOG(DPFLTR_INFO_LEVEL,
                "ASC window %08lX bytes, SRAM %08lX bytes at %llx\n",
                context->Hw.Asc.Length, context->Hw.Sram.Length,
                context->Hw.Sram.Physical);
    AppleSmcGpioStageReached(context, APPLE_SMC_GPIO_STAGE_RESOURCES_MAPPED);
    AppleSmcGpioReadBoardDsd(context);
    AppleSmcGpioReadLiveAdtFunctions(context);
    AppleSmcGpioPublishTelemetry(context, TRUE);
    /*
     * Publish the context to the preprocess path LAST: from this point the
     * diagnostic surface may run concurrently with GpioClx's callbacks,
     * excluded only by AppleSmcGpioHwLock.
     */
    AppleSmcGpioLock();
    AppleSmcGpioDiagContext = context;
    AppleSmcGpioUnlock();
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSmcGpioReleaseController(
    WDFDEVICE Device,
    PVOID Context
    )
{
    PAPPLE_SMCGPIO_CONTEXT context = Context;

    UNREFERENCED_PARAMETER(Device);

    /*
     * Stop the thermal watchdog and return any kernel/manual fans back to SMC
     * autonomous system mode BEFORE unpublishing or unmapping hardware.
     */
    AppleSmcGpioStopThermalWatchdog(context);

    /*
     * Unpublish first, under the lock: an in-flight preprocess diag call
     * holds the lock until it completes, so after this acquire none can be
     * running and none can start -- the context may then be torn down.
     */
    AppleSmcGpioLock();
    AppleSmcGpioFansReleaseAllLocked(context);
    AppleSmcGpioWakeDetach(); /* D6 */
    AppleSmcGpioDiagContext = NULL;
    context->ConnectedMask = 0;
    AppleSmcHwRelease(&context->Hw);
    AppleSmcGpioUnlock();
    return STATUS_SUCCESS;
}

/*
 * Plain DWORD diagnostics next to the binary record, readable with reg.exe
 * from a job script: how many connects GpioClx delivered, the last refusal
 * this miniport returned to one, and the reset-release-at-start outcome.
 */
static VOID
AppleSmcGpioPublishPinDiag(
    PAPPLE_SMCGPIO_CONTEXT Context
    )
{
    static const PCWSTR names[] = {
        L"AppleSmcGpioPinDiagConnectCalls",
        L"AppleSmcGpioPinDiagDisconnectCalls",
        L"AppleSmcGpioPinDiagLastConnectRefusal",
        L"AppleSmcGpioPinDiagReleaseMask",
        L"AppleSmcGpioPinDiagReleaseStatus",
        L"AppleSmcGpioPinDiagPinWrites",
        L"AppleSmcGpioPinDiagMtpResetDrives",
        L"AppleSmcGpioPinDiagMtpResetLastLevel",
        L"AppleSmcGpioPinDiagMtpResetMask",
        L"AppleSmcGpioPinDiagMtpResetMaskHigh",
        L"AppleSmcGpioPinDiagMtpResetMaskStatus",
        L"AppleSmcGpioPinDiagKeyFormat",
        L"AppleSmcGpioPinDiagKeyFormatStatus",
        L"AppleSmcGpioChargeLimitStored",
        L"AppleSmcGpioChargeLimitPutBack",
        L"AppleSmcGpioChargeLimitStatus",
    };
    ULONG values[RTL_NUMBER_OF(names)];
    WDFKEY key;
    ULONG index;
    NTSTATUS status;

    PAGED_CODE();

    if (Context->Device == NULL)
        return;
    values[0] = Context->ConnectCalls;
    values[1] = Context->DisconnectCalls;
    values[2] = (ULONG)Context->LastConnectRefusal;
    values[3] = Context->ReleaseAtStartMask;
    values[4] = (ULONG)Context->ReleaseAtStartStatus;
    values[5] = Context->PinWrites;
    values[6] = Context->MtpResetDrives;
    values[7] = Context->MtpResetLastLevel;
    values[8] = (ULONG)Context->MtpResetMask;
    values[9] = (ULONG)(Context->MtpResetMask >> 32);
    values[10] = (ULONG)Context->MtpResetMaskStatus;
    values[11] = Context->KeyFormat;
    values[12] = (ULONG)Context->KeyFormatStatus;
    values[13] = Context->ChargeLimitStored;
    values[14] = Context->ChargeLimitPutBack;
    values[15] = (ULONG)Context->ChargeLimitStatus;
    status = WdfDeviceOpenRegistryKey(Context->Device, PLUGPLAY_REGKEY_DRIVER,
                                      KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES,
                                      &key);
    if (!NT_SUCCESS(status))
        return;
    for (index = 0; index < RTL_NUMBER_OF(names); index++) {
        UNICODE_STRING name;

        RtlInitUnicodeString(&name, names[index]);
        (void)WdfRegistryAssignULong(key, &name, values[index]);
    }
    WdfRegistryClose(key);
}

/*
 * Set the charge limit (Percent 0..100, 0 or 100 == none), or with Restore
 * put Percent back only if the firmware has no limit now.  *Applied is the
 * limit in force afterwards, 100 for none.  Caller holds AppleSmcGpioHwLock,
 * session is up.
 *
 * Which keys exist and how wide they are is asked every time.  A missing key
 * surfaces from GET_KEY_INFO as STATUS_UNSUCCESSFUL (the SMC returns a
 * nonzero result code -> session ERR_COMMAND, the sole mapping to that
 * status); any OTHER failure is a live transport error and is surfaced rather
 * than misread as "key absent".  Neither key: STATUS_NOT_SUPPORTED.  The
 * percent -> value mapping and its provenance are in AppleSmcGpioCore.h.
 */
static NTSTATUS
AppleSmcGpioChargeLimitLocked(
    PAPPLE_SMCGPIO_CONTEXT Context,
    UINT32 Percent,
    BOOLEAN Restore,
    UINT32 *Applied
    )
{
    const uint32_t keys[2] = { ntasi_smc_key_encode("CHWA"),
                               ntasi_smc_key_encode("CHLS") };
    const UCHAR widths[2] = { NTASI_SMC_CHWA_KEY_SIZE,
                              NTASI_SMC_CHLS_KEY_SIZE };
    BOOLEAN present[2] = { FALSE, FALSE };
    UCHAR sizes[2] = { 0, 0 };
    UCHAR bytes[2] = { 0, 0 };
    struct ntasi_smc_charge_plan plan;
    USHORT now;
    ULONG index;
    int planResult;
    NTSTATUS status;

    *Applied = NTASI_SMC_CHARGE_NO_LIMIT_PERCENT;
    for (index = 0; index < 2u; index++) {
        struct ntasi_smc_key_info info;

        status = AppleSmcHwGetKeyInfo(&Context->Hw, keys[index], &info);
        if (NT_SUCCESS(status)) {
            present[index] = TRUE;
            sizes[index] = info.size;
        } else if (status != STATUS_UNSUCCESSFUL) {
            return status;
        }
    }
    if (!present[0] && !present[1])
        return STATUS_NOT_SUPPORTED;
    index = present[0] ? 0u : 1u;
    if (sizes[index] != widths[index])
        return STATUS_OBJECT_TYPE_MISMATCH;

    /* CL-2 */
    status = AppleSmcHwRead(&Context->Hw, keys[index], widths[index], bytes);
    if (!NT_SUCCESS(status))
        return status;
    now = (USHORT)(bytes[0] | ((ULONG)bytes[1] << 8));

    planResult = ntasi_smc_plan_charge_limit(
        Percent, present[0] != FALSE, sizes[0], present[1] != FALSE, sizes[1],
        now, &plan);
    if (planResult != NTASI_SMC_CHARGE_OK)
        return STATUS_INVALID_PARAMETER;
    if (Restore) {
        UINT32 inForce = ntasi_smc_charge_limit_read(plan.method, now);

        if (!ntasi_smc_charge_limit_owed(Percent, inForce)) {
            *Applied = inForce;
            return STATUS_SUCCESS;
        }
    }

    /* One WRITE_KEY at the key's own width: no loop and no retry beyond the
     * session's own bounded transport. */
    if (plan.method == NTASI_SMC_CHARGE_METHOD_CHWA) {
        bytes[0] = plan.chwa_value;
    } else {
        bytes[0] = (UCHAR)(plan.chls_value & 0xFFu);
        bytes[1] = (UCHAR)((plan.chls_value >> 8) & 0xFFu);
    }
    status = AppleSmcHwWriteSmall(&Context->Hw, keys[index], bytes,
                                  plan.write_size);
    if (!NT_SUCCESS(status))
        return status;
    *Applied = plan.applied_percent;
    return STATUS_SUCCESS;
}

/* CL-7, CL-8: keep the limit just set for the next session start. */
static VOID
AppleSmcGpioChargeLimitStore(
    PAPPLE_SMCGPIO_CONTEXT Context,
    UINT32 Percent
    )
{
    DECLARE_CONST_UNICODE_STRING(valueName, L"ChargeLimitPercent");
    WDFKEY key;
    NTSTATUS status;

    PAGED_CODE();

    Context->ChargeLimitTries = 0;
    status = WdfDriverOpenParametersRegistryKey(
        WdfGetDriver(), KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (NT_SUCCESS(status)) {
        status = WdfRegistryAssignULong(key, &valueName, Percent);
        WdfRegistryClose(key);
    }
    if (NT_SUCCESS(status))
        Context->ChargeLimitStored = Percent;
    Context->ChargeLimitStatus = status;
}

/*
 * CL-3..CL-6: put the stored limit back, once per session start.  Every start
 * allows a few tries; the first that gets an answer ends them.  Caller holds
 * AppleSmcGpioHwLock, session is up.
 */
static VOID
AppleSmcGpioChargeLimitRestoreLocked(
    PAPPLE_SMCGPIO_CONTEXT Context
    )
{
    DECLARE_CONST_UNICODE_STRING(valueName, L"ChargeLimitPercent");
    WDFKEY key;
    ULONG stored = 0;
    UINT32 applied;
    NTSTATUS status;

    PAGED_CODE();

    if (Context->ChargeLimitTries == 0)
        return;
    Context->ChargeLimitTries--;

    status = WdfDriverOpenParametersRegistryKey(
        WdfGetDriver(), KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (NT_SUCCESS(status)) {
        if (!NT_SUCCESS(WdfRegistryQueryULong(key, &valueName, &stored)))
            stored = 0;
        WdfRegistryClose(key);
    }
    Context->ChargeLimitStored = stored;
    Context->ChargeLimitPutBack = 0;
    /* CL-3, CL-5: nothing to put back, whatever the firmware has. */
    if (!ntasi_smc_charge_limit_owed(stored,
                                     NTASI_SMC_CHARGE_NO_LIMIT_PERCENT)) {
        Context->ChargeLimitTries = 0;
        Context->ChargeLimitStatus = STATUS_SUCCESS;
        return;
    }
    status = AppleSmcGpioChargeLimitLocked(Context, stored, TRUE, &applied);
    Context->ChargeLimitStatus = status;
    if (NT_SUCCESS(status)) {
        Context->ChargeLimitTries = 0;
        Context->ChargeLimitPutBack = applied;
    }
    AppleSmcGpioPublishPinDiag(Context);
}

/*
 * Drive the reset lines named by Parameters\ReleaseResetPinsAtStart (a pin
 * mask, bits 0..31, absent = 0 = nothing) to their deasserted level (1: the
 * MTP reset lines are active-low) once the SMC session is up.
 *
 * Why: AppleMtpHid's own IOCTL_GPIO_WRITE_PINS through the resource hub is
 * refused before it reaches this miniport (boot 21: GpioStatus 0xC0000182,
 * no connect or write ever recorded here), so after an OS that left the
 * multitouch AFE in reset the sensor never comes up, while a warm Windows
 * reboot (line already released) works.  Releasing the line here reproduces
 * the warm state before the MTP firmware upload.  Pins outside the allow-list
 * are never touched.  Caller holds AppleSmcGpioHwLock, session is up.
 */
static VOID
AppleSmcGpioReleaseResetPinsAtStart(
    PAPPLE_SMCGPIO_CONTEXT Context
    )
{
    DECLARE_CONST_UNICODE_STRING(valueName, L"ReleaseResetPinsAtStart");
    WDFKEY key;
    ULONG mask = 0;
    ULONG pin;
    NTSTATUS status;

    PAGED_CODE();

    status = WdfDriverOpenParametersRegistryKey(
        WdfGetDriver(), KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (NT_SUCCESS(status)) {
        if (!NT_SUCCESS(WdfRegistryQueryULong(key, &valueName, &mask)))
            mask = 0;
        WdfRegistryClose(key);
    }
    Context->ReleaseAtStartMask = mask;
    Context->ReleaseAtStartStatus = STATUS_SUCCESS;
    if (mask == 0)
        return;

    for (pin = 0; pin < 32u; pin++) {
        uint32_t smcKey;

        if ((mask & (1UL << pin)) == 0)
            continue;
        if (!ntasi_smcgpio_pin_allowed_in_mask(
                pin, Context->AllowedPinMask != 0 ? Context->AllowedPinMask
                                                  : NTASI_SMCGPIO_ALLOWED_MASK) ||
            ntasi_smcgpio_key_for_pin_format(pin, Context->KeyFormat,
                                                 &smcKey) != NTASI_SMCGPIO_OK) {
            Context->ReleaseAtStartStatus = STATUS_INVALID_PARAMETER;
            continue;
        }
        status = AppleSmcHwWriteU32(&Context->Hw, smcKey,
                                    ntasi_smcgpio_output_command(true));
        SMCGPIO_LOG(NT_SUCCESS(status) ? DPFLTR_INFO_LEVEL
                                       : DPFLTR_ERROR_LEVEL,
                    "release-at-start pin %lu key %08lX (%08lX)\n",
                    pin, smcKey, (ULONG)status);
        if (!NT_SUCCESS(status)) {
            Context->ReleaseAtStartStatus = status;
            continue;
        }
        if (Context->PinWrites != MAXULONG)
            Context->PinWrites++;
        Context->StartTelemetry.flags |=
            APPLE_SMC_GPIO_TELEMETRY_FLAG_PIN_WRITTEN;
        AppleSmcGpioStageReached(Context, APPLE_SMC_GPIO_STAGE_PIN_WRITTEN);
    }
}

NTSTATUS
AppleSmcGpioStartController(
    PVOID Context,
    BOOLEAN RestoreContext,
    WDF_POWER_DEVICE_STATE PreviousPowerState
    )
{
    PAPPLE_SMCGPIO_CONTEXT context = Context;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(RestoreContext);

    /*
     * Attempt the SMC session boot, but succeed either way: a transport
     * failure must scope to refused pin operations (multitouch only),
     * not to a dead controller that poisons NTAS0050's resource binding.
     * ConnectIoPins retries the bounded boot before serving a pin.
     */
    AppleSmcGpioLock();
    context->ControllerStopped = FALSE;
    context->ChargeLimitTries = 3u; /* CL-6 */
    if (PreviousPowerState != WdfPowerDeviceD0) {
        /* Force a fresh RTKit hello/shmem handshake after D3/S4 cold resume
         * even if a prior state transition left SessionUp set. */
        AppleSmcHwStop(&context->Hw);
    }
    status = AppleSmcGpioBootSession(context);
    /*
     * THE reason this record exists.  The status is discarded two lines
     * below -- deliberately, and that must not change -- so this assignment
     * is the only place it is ever preserved.  Without it a failed RTKit
     * handshake is invisible from Windows: the devnode starts either way.
     */
    context->StartTelemetry.session_boot_status = (int32_t)status;
    AppleSmcGpioStageReached(context, APPLE_SMC_GPIO_STAGE_START_ATTEMPTED);
    if (!NT_SUCCESS(status)) {
        SMCGPIO_LOG(DPFLTR_ERROR_LEVEL,
                    "SMC session boot failed (%08lX); pins will be refused "
                    "until a retry succeeds\n",
                    (ULONG)status);
    } else {
        SMCGPIO_LOG(DPFLTR_INFO_LEVEL, "SMC session %s, shmem %llx\n",
                    context->Hw.Session.adopted ? "taken over" : "up",
                    context->Hw.Session.shmem_address);
        AppleSmcGpioStageReached(context, APPLE_SMC_GPIO_STAGE_SESSION_UP);
        AppleSmcGpioReleaseResetPinsAtStart(context);
        AppleSmcGpioChargeLimitRestoreLocked(context);
    }
    context->StartTelemetry.terminal_status = (int32_t)STATUS_SUCCESS;
    AppleSmcGpioPublishTelemetry(context, TRUE);
    AppleSmcGpioPublishPinDiag(context);
    AppleSmcGpioUnlock();

    if (NT_SUCCESS(status))
        AppleSmcGpioStartThermalWatchdog(context);
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSmcGpioStopController(
    PVOID Context,
    BOOLEAN SaveContext,
    WDF_POWER_DEVICE_STATE TargetState
    )
{
    PAPPLE_SMCGPIO_CONTEXT context = Context;

    UNREFERENCED_PARAMETER(SaveContext);
    UNREFERENCED_PARAMETER(TargetState);

    AppleSmcGpioStopThermalWatchdog(context);

    /* Return fans to SMC auto and detach; the SMC keeps running (system PMU). */
    AppleSmcGpioLock();
    context->ControllerStopped = TRUE;
    AppleSmcGpioFansReleaseAllLocked(context);
    AppleSmcGpioWakeDetach(); /* D6 */
    AppleSmcHwStop(&context->Hw);
    AppleSmcGpioUnlock();
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSmcGpioQueryControllerBasicInformation(
    PVOID Context,
    PCLIENT_CONTROLLER_BASIC_INFORMATION Information
    )
{
    UNREFERENCED_PARAMETER(Context);

    RtlZeroMemory(Information, sizeof(*Information));
    Information->Version = GPIO_CONTROLLER_BASIC_INFORMATION_VERSION;
    Information->Size = sizeof(*Information);
    /* gpio-macsmc.c:17/:279: the SMC pin namespace is 64 entries; one
     * bank (the GpioClx per-bank maximum is exactly 64). */
    Information->TotalPins = NTASI_SMCGPIO_TOTAL_PINS;
    Information->NumberOfPinsPerBank = NTASI_SMCGPIO_TOTAL_PINS;
    /* Off-SoC-style controller: not memory-mapped register I/O but a
     * mailbox protocol, so every operation must be dispatched at
     * PASSIVE_LEVEL; I/O arrives as set/clear masks. */
    Information->Flags.MemoryMappedController = 0;
    Information->Flags.FormatIoRequestsAsMasks = 1;
    Information->Flags.DeviceIdlePowerMgmtSupported = 0;
    Information->Flags.BankIdlePowerMgmtSupported = 0;
    return STATUS_SUCCESS;
}

/* -- interrupt callbacks: no interrupt support, all fail closed ------------ */

NTSTATUS
AppleSmcGpioEnableInterrupt(
    PVOID Context,
    PGPIO_ENABLE_INTERRUPT_PARAMETERS EnableParameters
    )
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(EnableParameters);
    return STATUS_NOT_SUPPORTED;
}

NTSTATUS
AppleSmcGpioDisableInterrupt(
    PVOID Context,
    PGPIO_DISABLE_INTERRUPT_PARAMETERS DisableParameters
    )
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(DisableParameters);
    return STATUS_NOT_SUPPORTED;
}

NTSTATUS
AppleSmcGpioMaskInterrupts(
    PVOID Context,
    PGPIO_MASK_INTERRUPT_PARAMETERS MaskParameters
    )
{
    UNREFERENCED_PARAMETER(Context);
    MaskParameters->FailedMask = MaskParameters->PinMask;
    return STATUS_NOT_SUPPORTED;
}

NTSTATUS
AppleSmcGpioUnmaskInterrupt(
    PVOID Context,
    PGPIO_ENABLE_INTERRUPT_PARAMETERS InterruptParameters
    )
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(InterruptParameters);
    return STATUS_NOT_SUPPORTED;
}

NTSTATUS
AppleSmcGpioQueryActiveInterrupts(
    PVOID Context,
    PGPIO_QUERY_ACTIVE_INTERRUPTS_PARAMETERS QueryActiveParameters
    )
{
    UNREFERENCED_PARAMETER(Context);
    QueryActiveParameters->ActiveMask = 0;
    return STATUS_NOT_SUPPORTED;
}

NTSTATUS
AppleSmcGpioClearActiveInterrupts(
    PVOID Context,
    PGPIO_CLEAR_ACTIVE_INTERRUPTS_PARAMETERS ClearParameters
    )
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(ClearParameters);
    return STATUS_NOT_SUPPORTED;
}

/* -- I/O ------------------------------------------------------------------- */

static NTSTATUS
AppleSmcGpioEnsureSession(
    PAPPLE_SMCGPIO_CONTEXT Context
    )
{
    NTSTATUS status;

    if (AppleSmcHwIsUp(&Context->Hw)) {
        AppleSmcGpioChargeLimitRestoreLocked(Context);
        return STATUS_SUCCESS;
    }
    /* One bounded retry per call: the boot itself is fully bounded by the
     * AppleSmcHw poll budgets and runs at PASSIVE_LEVEL. */
    status = AppleSmcGpioBootSession(Context);
    Context->StartTelemetry.last_retry_status = (int32_t)status;
    if (NT_SUCCESS(status))
        AppleSmcGpioStageReached(Context, APPLE_SMC_GPIO_STAGE_SESSION_UP);
    return status;
}

NTSTATUS
AppleSmcGpioConnectIoPins(
    PVOID Context,
    PGPIO_CONNECT_IO_PINS_PARAMETERS ConnectParameters
    )
{
    PAPPLE_SMCGPIO_CONTEXT context = Context;
    UINT64 requestMask = 0;
    USHORT index;
    NTSTATUS status;

    NTSTATUS refusal = STATUS_SUCCESS;

    if (ConnectParameters->BankId != 0) {
        refusal = STATUS_INVALID_PARAMETER;
    } else if (ConnectParameters->ConnectMode != ConnectModeOutput) {
        /* Output-only controller: the reset lines are never inputs. */
        SMCGPIO_LOG(DPFLTR_ERROR_LEVEL,
                    "refusing non-output connect mode %d\n",
                    (int)ConnectParameters->ConnectMode);
        refusal = STATUS_NOT_SUPPORTED;
    } else if (ConnectParameters->PullConfiguration !=
                   GPIO_PIN_PULL_CONFIGURATION_DEFAULT &&
               ConnectParameters->PullConfiguration !=
                   GPIO_PIN_PULL_CONFIGURATION_NONE) {
        /* The SMC applies no host-visible pull configuration; only the
         * ACPI PullNone/PullDefault encodings are acceptable. */
        refusal = STATUS_NOT_SUPPORTED;
    } else if (ConnectParameters->PinCount == 0) {
        refusal = STATUS_INVALID_PARAMETER;
    }

    AppleSmcGpioLock();
    if (context->ConnectCalls != MAXULONG)
        context->ConnectCalls++;
    if (!NT_SUCCESS(refusal)) {
        /* Seen, with the mode/pull that GpioClx handed over, instead of a
         * silent return nobody can find after the fact. */
        context->LastConnectRefusal =
            (NTSTATUS)(((ULONG)refusal & 0xFFFF0000UL) |
                       (((ULONG)ConnectParameters->ConnectMode & 0xFFUL)
                        << 8) |
                       ((ULONG)ConnectParameters->PullConfiguration &
                        0xFFUL));
        context->StartTelemetry.last_connect_status = (int32_t)refusal;
        AppleSmcGpioPublishTelemetry(context, TRUE);
        AppleSmcGpioPublishPinDiag(context);
        AppleSmcGpioUnlock();
        return refusal;
    }
    for (index = 0; index < ConnectParameters->PinCount; index++) {
        PIN_NUMBER pin = ConnectParameters->PinNumberTable[index];
        uint64_t allowedMask = context->AllowedPinMask != 0
                                   ? context->AllowedPinMask
                                   : NTASI_SMCGPIO_ALLOWED_MASK;

        if (!ntasi_smcgpio_pin_allowed_in_mask(pin, allowedMask)) {
            SMCGPIO_LOG(DPFLTR_ERROR_LEVEL,
                        "refusing unpublished SMC GPIO pin %u\n",
                        (unsigned)pin);
            context->StartTelemetry.flags |=
                APPLE_SMC_GPIO_TELEMETRY_FLAG_PIN_REFUSED;
            context->StartTelemetry.last_connect_status =
                (int32_t)STATUS_INVALID_PARAMETER;
            context->StartTelemetry.terminal_status =
                (int32_t)STATUS_INVALID_PARAMETER;
            context->LastConnectRefusal = STATUS_INVALID_PARAMETER;
            AppleSmcGpioPublishTelemetry(context, TRUE);
            AppleSmcGpioPublishPinDiag(context);
            AppleSmcGpioUnlock();
            return STATUS_INVALID_PARAMETER;
        }
        requestMask |= UINT64_C(1) << pin;
    }

    status = AppleSmcGpioEnsureSession(context);
    if (!NT_SUCCESS(status)) {
        SMCGPIO_LOG(DPFLTR_ERROR_LEVEL,
                    "connect refused, SMC transport down (%08lX)\n",
                    (ULONG)status);
        /* The REAL reason, before it is flattened into the one status
         * GpioClx and AppleMtpHid ever see. */
        context->StartTelemetry.last_connect_status = (int32_t)status;
        context->StartTelemetry.terminal_status =
            (int32_t)STATUS_DEVICE_NOT_READY;
        AppleSmcGpioPublishTelemetry(context, TRUE);
        AppleSmcGpioUnlock();
        return STATUS_DEVICE_NOT_READY;
    }

    context->ConnectedMask |= requestMask;
    SMCGPIO_LOG(DPFLTR_INFO_LEVEL, "connected pins mask %llx\n",
                context->ConnectedMask);
    context->StartTelemetry.last_connect_status = (int32_t)STATUS_SUCCESS;
    context->StartTelemetry.terminal_status = (int32_t)STATUS_SUCCESS;
    AppleSmcGpioStageReached(context, APPLE_SMC_GPIO_STAGE_PINS_CONNECTED);
    AppleSmcGpioPublishTelemetry(context, TRUE);
    AppleSmcGpioPublishPinDiag(context);
    AppleSmcGpioUnlock();
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSmcGpioDisconnectIoPins(
    PVOID Context,
    PGPIO_DISCONNECT_IO_PINS_PARAMETERS DisconnectParameters
    )
{
    PAPPLE_SMCGPIO_CONTEXT context = Context;
    ULONG index;

    if (DisconnectParameters->BankId != 0)
        return STATUS_INVALID_PARAMETER;
    AppleSmcGpioLock();
    if (context->DisconnectCalls != MAXULONG)
        context->DisconnectCalls++;
    for (index = 0; index < DisconnectParameters->PinCount; index++) {
        PIN_NUMBER pin = DisconnectParameters->PinNumberTable[index];

        if (ntasi_smcgpio_pin_valid(pin))
            context->ConnectedMask &= ~(UINT64_C(1) << pin);
    }
    AppleSmcGpioPublishPinDiag(context);
    AppleSmcGpioUnlock();
    return STATUS_SUCCESS;
}

NTSTATUS
AppleSmcGpioReadGpioPinsUsingMask(
    PVOID Context,
    PGPIO_READ_PINS_MASK_PARAMETERS ReadParameters
    )
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(ReadParameters);
    /* Output-only: nothing here may issue SMC reads on the I/O path. */
    return STATUS_NOT_SUPPORTED;
}

NTSTATUS
AppleSmcGpioWriteGpioPinsUsingMask(
    PVOID Context,
    PGPIO_WRITE_PINS_MASK_PARAMETERS WriteParameters
    )
{
    PAPPLE_SMCGPIO_CONTEXT context = Context;
    struct ntasi_smcgpio_op ops[NTASI_SMCGPIO_TOTAL_PINS];
    size_t count = 0;
    size_t index;
    int plan;
    NTSTATUS status;

    if (WriteParameters->BankId != 0)
        return STATUS_INVALID_PARAMETER;

    AppleSmcGpioLock();
    /* The host-tested policy core refuses the whole request before any
     * pin is driven if it names an overlapping, unconnected, or
     * unpublished pin. */
    plan = ntasi_smcgpio_plan_mask_write_allowed(
        WriteParameters->SetMask, WriteParameters->ClearMask,
        context->ConnectedMask,
        context->AllowedPinMask != 0 ? context->AllowedPinMask
                                     : NTASI_SMCGPIO_ALLOWED_MASK,
        ops, RTL_NUMBER_OF(ops), &count);
    if (plan == NTASI_SMCGPIO_ERR_REFUSED) {
        SMCGPIO_LOG(DPFLTR_ERROR_LEVEL,
                    "refusing write set=%llx clear=%llx connected=%llx\n",
                    WriteParameters->SetMask, WriteParameters->ClearMask,
                    context->ConnectedMask);
        context->StartTelemetry.flags |=
            APPLE_SMC_GPIO_TELEMETRY_FLAG_PIN_REFUSED;
        context->StartTelemetry.last_write_status =
            (int32_t)STATUS_ACCESS_DENIED;
        context->StartTelemetry.terminal_status =
            (int32_t)STATUS_ACCESS_DENIED;
        AppleSmcGpioPublishTelemetry(context, TRUE);
        AppleSmcGpioUnlock();
        return STATUS_ACCESS_DENIED;
    }
    if (plan != NTASI_SMCGPIO_OK) {
        context->StartTelemetry.last_write_status =
            (int32_t)STATUS_INVALID_PARAMETER;
        AppleSmcGpioPublishTelemetry(context, TRUE);
        AppleSmcGpioUnlock();
        return STATUS_INVALID_PARAMETER;
    }

    status = AppleSmcGpioEnsureSession(context);
    if (!NT_SUCCESS(status)) {
        context->StartTelemetry.last_write_status = (int32_t)status;
        context->StartTelemetry.terminal_status =
            (int32_t)STATUS_DEVICE_NOT_READY;
        AppleSmcGpioPublishTelemetry(context, TRUE);
        AppleSmcGpioUnlock();
        return STATUS_DEVICE_NOT_READY;
    }

    for (index = 0; index < count; index++) {
        status = AppleSmcGpioWritePinLevel(context, ops[index].pin,
                                           ops[index].level != 0);
        if (!NT_SUCCESS(status)) {
            SMCGPIO_LOG(DPFLTR_ERROR_LEVEL,
                        "SMC write pin %u level %u failed (%08lX)\n",
                        (unsigned)ops[index].pin, (unsigned)ops[index].level,
                        (ULONG)status);
            context->StartTelemetry.last_write_status = (int32_t)status;
            context->StartTelemetry.terminal_status = (int32_t)status;
            AppleSmcGpioPublishTelemetry(context, TRUE);
            AppleSmcGpioUnlock();
            return status;
        }
        if (context->PinWrites != MAXULONG)
            context->PinWrites++;
        context->StartTelemetry.flags |=
            APPLE_SMC_GPIO_TELEMETRY_FLAG_PIN_WRITTEN;
        SMCGPIO_LOG(DPFLTR_INFO_LEVEL,
                    "pin %u -> level %u\n",
                    (unsigned)ops[index].pin, (unsigned)ops[index].level);
    }
    context->StartTelemetry.last_write_status = (int32_t)STATUS_SUCCESS;
    context->StartTelemetry.terminal_status = (int32_t)STATUS_SUCCESS;
    AppleSmcGpioStageReached(context, APPLE_SMC_GPIO_STAGE_PIN_WRITTEN);
    AppleSmcGpioPublishTelemetry(context, TRUE);
    AppleSmcGpioUnlock();
    return STATUS_SUCCESS;
}

/* -- read-only diagnostics (IOCTL_GPIO_CONTROLLER_SPECIFIC_FUNCTION) ------- */

/*
 * One exit point for the diagnostic surface, so every refusal reaches the
 * telemetry record instead of only the caller.  `Force` is TRUE for the
 * operator-driven GET_STATUS and for state transitions; the per-key paths
 * leave it FALSE so AppleSmcBattery's poll loop cannot turn this into a hot
 * registry writer (see AppleSmcGpioTelemetryChanged).
 */
static NTSTATUS
AppleSmcGpioDiagResult(
    PAPPLE_SMCGPIO_CONTEXT Context,
    NTSTATUS Status,
    BOOLEAN Force
    )
{
    Context->StartTelemetry.last_diag_status = (int32_t)Status;
    Context->StartTelemetry.terminal_status = (int32_t)Status;
    AppleSmcGpioPublishTelemetry(Context, Force);
    return Status;
}

/*
 * Resolve one firmware-enumerated fan key ("F<n>" + two-char suffix) and
 * fail closed unless the firmware's own declared width for it matches
 * expectations -- a fan key whose width changed is a key whose meaning we
 * no longer know (the same doctrine the battery decoder pins).
 */
static NTSTATUS
AppleSmcGpioFanKey(
    PAPPLE_SMCGPIO_CONTEXT Context,
    ULONG FanIndex,
    const char *Suffix,
    UCHAR ExpectedSize,
    uint32_t *KeyOut
    )
{
    char name[5];
    struct ntasi_smc_key_info info;
    NTSTATUS status;

    if (FanIndex > 9u)
        return STATUS_INVALID_PARAMETER;
    name[0] = 'F';
    name[1] = (char)('0' + FanIndex);
    name[2] = Suffix[0];
    name[3] = Suffix[1];
    name[4] = '\0';
    *KeyOut = ntasi_smc_key_encode(name);
    status = AppleSmcHwGetKeyInfo(&Context->Hw, *KeyOut, &info);
    if (!NT_SUCCESS(status))
        return status;
    if (info.size != ExpectedSize)
        return STATUS_OBJECT_TYPE_MISMATCH;
    return STATUS_SUCCESS;
}

/*
 * Resolve a fan's mode key: M1-M4 expose "F<n>Md", while M5 Pro / T6050
 * (FVer=2) exposes lowercase "F<n>md" (ui8, size 1). Probe "Md" first and
 * fail closed unless the matched key has firmware width 1.
 */
static NTSTATUS
AppleSmcGpioFanModeKey(
    PAPPLE_SMCGPIO_CONTEXT Context,
    ULONG FanIndex,
    uint32_t *KeyOut
    )
{
    NTSTATUS status = AppleSmcGpioFanKey(Context, FanIndex, "Md", 1u, KeyOut);
    if (NT_SUCCESS(status))
        return status;
    return AppleSmcGpioFanKey(Context, FanIndex, "md", 1u, KeyOut);
}

/* Pure-integer IEEE-754 binary32 decoders/encoders (/kernel build has no FP). */
static BOOLEAN
AppleSmcGpioFloatToScaledInt(
    UINT32 Bits,
    UINT32 Scale,
    LONG *OutScaled
    )
{
    UINT32 exp = (Bits >> 23) & 0xFFu;
    UINT32 frac = Bits & 0x7FFFFFu;
    BOOLEAN neg = (Bits & 0x80000000u) != 0u;
    INT32 shift;
    ULONGLONG num;

    if (exp == 0xFFu)
        return FALSE; /* NaN / Inf */
    if (exp == 0u) {
        *OutScaled = 0;
        return TRUE;
    }
    shift = (INT32)exp - 127 - 23;
    num = (ULONGLONG)(0x800000u | frac) * (ULONGLONG)Scale;
    if (shift >= 0) {
        if (shift > 30)
            return FALSE;
        num <<= (UINT32)shift;
    } else {
        UINT32 rshift = (UINT32)(-shift);
        if (rshift >= 63u)
            num = 0u;
        else
            num = (num + (1ULL << (rshift - 1u))) >> rshift;
    }
    if (num > 0x7FFFFFFFULL)
        return FALSE;
    *OutScaled = neg ? -(LONG)num : (LONG)num;
    return TRUE;
}

static UINT32
AppleSmcGpioUintToFloatBits(
    UINT32 Value
    )
{
    UINT32 msb = 0u;
    UINT32 tmp;
    UINT32 exp;
    UINT32 mant;

    if (Value == 0u)
        return 0u;
    tmp = Value;
    while (tmp > 1u) {
        tmp >>= 1;
        msb++;
    }
    exp = msb + 127u;
    if (msb <= 23u) {
        mant = (Value << (23u - msb)) & 0x7FFFFFu;
    } else {
        UINT32 shift = msb - 23u;
        mant = ((Value + (1u << (shift - 1u))) >> shift);
        if (mant >= 0x1000000u) {
            mant >>= 1;
            exp++;
        }
        mant &= 0x7FFFFFu;
    }
    return (exp << 23) | mant;
}

static BOOLEAN
AppleSmcGpioProbeFtstLocked(
    PAPPLE_SMCGPIO_CONTEXT Context
    )
{
    struct ntasi_smc_key_info info;

    if (Context->FtstProbed)
        return Context->FtstSupported;
    Context->FtstProbed = TRUE;
    Context->FtstSupported = FALSE;
    if (NT_SUCCESS(AppleSmcHwGetKeyInfo(&Context->Hw, ntasi_smc_key_encode("Ftst"), &info)) &&
        info.size == 1u) {
        Context->FtstSupported = TRUE;
    }
    return Context->FtstSupported;
}

static VOID
AppleSmcGpioMaybeRelockFtstLocked(
    PAPPLE_SMCGPIO_CONTEXT Context
    )
{
    UCHAR zero = 0u;

    if (!Context->FtstUnlocked)
        return;
    if ((Context->FanUserManualMask | Context->FanKernelManualMask) != 0u)
        return;
    if (AppleSmcGpioProbeFtstLocked(Context))
        (VOID)AppleSmcHwWriteSmall(&Context->Hw, ntasi_smc_key_encode("Ftst"), &zero, 1u);
    Context->FtstUnlocked = FALSE;
}

/*
 * Transition fan FanIndex into MANUAL mode (1). On modern Apple Silicon SMC
 * firmware (e.g., M3 Max J516c), fans boot in SYSTEM mode (3) and refuse
 * F<n>Md = 1 until Ftst = 1 is written and firmware leaves mode 3 (matching
 * Linux macsmc-hwmon.c:475-549). Releases AppleSmcGpioHwLock across 50 ms
 * waits so battery and GPIO I/O never stall.
 */
static NTSTATUS
AppleSmcGpioFanEnterManualLocked(
    PAPPLE_SMCGPIO_CONTEXT Context,
    ULONG FanIndex,
    uint32_t MdKey
    )
{
    UCHAR mode = 0u;
    UCHAR one = 1u;
    NTSTATUS status;

    status = AppleSmcHwRead(&Context->Hw, MdKey, 1u, &mode);
    if (NT_SUCCESS(status) && mode == APPLE_SMC_FAN_MODE_MANUAL)
        return STATUS_SUCCESS;

    if (NT_SUCCESS(status) && mode == APPLE_SMC_FAN_MODE_SYSTEM) {
        ULONG attempt;
        LARGE_INTEGER delay;

        if (!AppleSmcGpioProbeFtstLocked(Context))
            return STATUS_NOT_SUPPORTED;
        if (!Context->FtstUnlocked) {
            status = AppleSmcHwWriteSmall(&Context->Hw, ntasi_smc_key_encode("Ftst"), &one, 1u);
            if (!NT_SUCCESS(status)) {
                UCHAR zero = 0u;
                (VOID)AppleSmcHwWriteSmall(&Context->Hw, ntasi_smc_key_encode("Ftst"), &zero, 1u);
                return status;
            }
            Context->FtstUnlocked = TRUE;
        }
        /* Linux macsmc-hwmon.c:110: firmware gets up to 10 s (100 x 100 ms)
         * to exit SYSTEM mode (3) and become ready to accept MANUAL (1). */
        delay.QuadPart = -1000000LL; /* 100 ms */
        for (attempt = 0u; attempt < 100u; attempt++) {
            if (Context->ThermalThreadStarted &&
                KeReadStateEvent(&Context->ThermalStopEvent) != 0) {
                status = STATUS_CANCELLED;
                break;
            }
            status = AppleSmcHwRead(&Context->Hw, MdKey, 1u, &mode);
            if (!NT_SUCCESS(status))
                break;
            if (mode != APPLE_SMC_FAN_MODE_SYSTEM) {
                mode = APPLE_SMC_FAN_MODE_MANUAL;
                status = AppleSmcHwWriteSmall(&Context->Hw, MdKey, &mode, 1u);
                if (NT_SUCCESS(status))
                    return STATUS_SUCCESS;
            }
            /* D2: the lock is dropped inside this operation; no release
             * votes until it is taken back. */
            AppleSmcGpioOpenOps++;
            WdfWaitLockRelease(AppleSmcGpioHwLock);
            (VOID)KeDelayExecutionThread(KernelMode, FALSE, &delay);
            WdfWaitLockAcquire(AppleSmcGpioHwLock, NULL);
            AppleSmcGpioOpenOps--;
            if (AppleSmcGpioDiagContext != Context || !Context->Hw.SessionUp) {
                status = STATUS_DEVICE_NOT_READY;
                break;
            }
        }
        AppleSmcGpioMaybeRelockFtstLocked(Context);
        return NT_SUCCESS(status) ? STATUS_IO_TIMEOUT : status;
    }

    mode = APPLE_SMC_FAN_MODE_MANUAL;
    status = AppleSmcHwWriteSmall(&Context->Hw, MdKey, &mode, 1u);
    if (!NT_SUCCESS(status))
        AppleSmcGpioMaybeRelockFtstLocked(Context);
    UNREFERENCED_PARAMETER(FanIndex);
    return status;
}

static NTSTATUS
AppleSmcGpioFanSetAutoLocked(
    PAPPLE_SMCGPIO_CONTEXT Context,
    ULONG FanIndex,
    BOOLEAN FromUser
    )
{
    uint32_t mdKey;
    UCHAR mode = APPLE_SMC_FAN_MODE_AUTO;
    NTSTATUS status;

    status = AppleSmcGpioFanModeKey(Context, FanIndex, &mdKey);
    if (!NT_SUCCESS(status))
        return status;
    status = AppleSmcHwWriteSmall(&Context->Hw, mdKey, &mode, 1u);
    if (FanIndex < 32u) {
        if (FromUser)
            Context->FanUserManualMask &= ~(1u << FanIndex);
        Context->FanKernelManualMask &= ~(1u << FanIndex);
    }
    if (FanIndex < 4u)
        Context->FanLastTargetRpm[FanIndex] = 0u;
    AppleSmcGpioMaybeRelockFtstLocked(Context);
    return status;
}

static NTSTATUS
AppleSmcGpioFanSetTargetBitsLocked(
    PAPPLE_SMCGPIO_CONTEXT Context,
    ULONG FanIndex,
    UINT32 TargetRpmBits,
    BOOLEAN FromUser,
    UINT32 *AppliedBitsOut
    )
{
    uint32_t mdKey, tgKey, mnKey, mxKey;
    UCHAR bytes[4];
    UINT32 mnBits, mxBits, clamped;
    LONG appliedRpm = 0;
    NTSTATUS status;

    if (!ntasi_smc_fan_target_bits_valid(TargetRpmBits))
        return STATUS_INVALID_PARAMETER;

    status = AppleSmcGpioFanModeKey(Context, FanIndex, &mdKey);
    if (!NT_SUCCESS(status))
        return status;
    status = AppleSmcGpioFanKey(Context, FanIndex, "Tg", 4u, &tgKey);
    if (!NT_SUCCESS(status))
        return status;
    status = AppleSmcGpioFanKey(Context, FanIndex, "Mn", 4u, &mnKey);
    if (!NT_SUCCESS(status))
        return status;
    status = AppleSmcGpioFanKey(Context, FanIndex, "Mx", 4u, &mxKey);
    if (!NT_SUCCESS(status))
        return status;

    status = AppleSmcHwRead(&Context->Hw, mnKey, 4u, bytes);
    if (!NT_SUCCESS(status))
        return status;
    mnBits = (UINT32)bytes[0] | ((UINT32)bytes[1] << 8) |
             ((UINT32)bytes[2] << 16) | ((UINT32)bytes[3] << 24);
    status = AppleSmcHwRead(&Context->Hw, mxKey, 4u, bytes);
    if (!NT_SUCCESS(status))
        return status;
    mxBits = (UINT32)bytes[0] | ((UINT32)bytes[1] << 8) |
             ((UINT32)bytes[2] << 16) | ((UINT32)bytes[3] << 24);

    clamped = TargetRpmBits;
    if (clamped < mnBits)
        clamped = mnBits;
    if (clamped > mxBits)
        clamped = mxBits;

    status = AppleSmcGpioFanEnterManualLocked(Context, FanIndex, mdKey);
    if (!NT_SUCCESS(status))
        return status;

    bytes[0] = (UCHAR)(clamped & 0xFFu);
    bytes[1] = (UCHAR)((clamped >> 8) & 0xFFu);
    bytes[2] = (UCHAR)((clamped >> 16) & 0xFFu);
    bytes[3] = (UCHAR)((clamped >> 24) & 0xFFu);
    status = AppleSmcHwWriteSmall(&Context->Hw, tgKey, bytes, 4u);
    if (!NT_SUCCESS(status)) {
        (VOID)AppleSmcGpioFanSetAutoLocked(Context, FanIndex, FromUser);
        return status;
    }

    if (FanIndex < 32u) {
        if (FromUser) {
            Context->FanUserManualMask |= (1u << FanIndex);
            Context->FanKernelManualMask &= ~(1u << FanIndex);
        } else {
            Context->FanKernelManualMask |= (1u << FanIndex);
        }
    }
    if (FanIndex < 4u && AppleSmcGpioFloatToScaledInt(clamped, 1u, &appliedRpm) && appliedRpm >= 0)
        Context->FanLastTargetRpm[FanIndex] = (UINT32)appliedRpm;
    if (AppliedBitsOut != NULL)
        *AppliedBitsOut = clamped;
    return STATUS_SUCCESS;
}

static VOID
AppleSmcGpioFansReleaseAllLocked(
    PAPPLE_SMCGPIO_CONTEXT Context
    )
{
    ULONG i;

    if (Context == NULL || !Context->Hw.SessionUp)
        return;
    for (i = 0u; i < Context->FanCount && i < 4u; i++) {
        if (((Context->FanUserManualMask | Context->FanKernelManualMask) & (1u << i)) != 0u)
            (VOID)AppleSmcGpioFanSetAutoLocked(Context, i, TRUE);
    }
    Context->FanUserManualMask = 0u;
    Context->FanKernelManualMask = 0u;
    Context->ThermalCurveActive = FALSE;
    Context->FanCurvePermille = 0u;
    ntasi_smc_fan_curve_init(&Context->FanCurve);
    AppleSmcGpioMaybeRelockFtstLocked(Context);
}

/*
 * Take a request to cool down the SMC wrote in its log since the last look, and say how long the
 * last one still holds.  The log is read with the answers to our own commands, so the request is
 * seen at the next key read: at most a second away while the CPU driver polls.
 */
static UINT32
AppleSmcGpioCooldownMsLeftLocked(
    PAPPLE_SMCGPIO_CONTEXT Context
    )
{
    ULONGLONG nowMs = KeQueryInterruptTime() / 10000ULL;

    if (ntasi_smc_session_take_cooldown_request(&Context->Hw.Session) &&
        ntasi_smc_cooldown_request(&Context->Cooldown, nowMs))
        SMCGPIO_LOG(DPFLTR_WARNING_LEVEL,
                    "the SMC asks for a cool-down (request %u): CPU and GPU slow down\n",
                    Context->Cooldown.requests);
    return ntasi_smc_cooldown_ms_left(&Context->Cooldown, nowMs);
}

static VOID
AppleSmcGpioPublishThermalRegistryLocked(
    PAPPLE_SMCGPIO_CONTEXT Context,
    BOOLEAN Force
    )
{
    ULONGLONG now = KeQueryInterruptTime();
    WDFKEY key;
    NTSTATUS status;
    ULONG val;

    if (Context->Device == NULL)
        return;
    if (!Force && Context->LastThermalRegWrite100ns != 0u &&
        now >= Context->LastThermalRegWrite100ns &&
        now - Context->LastThermalRegWrite100ns < 50000000ULL)
        return;

    status = WdfDeviceOpenRegistryKey(Context->Device, PLUGPLAY_REGKEY_DRIVER,
                                      KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (!NT_SUCCESS(status))
        return;

    Context->LastThermalRegWrite100ns = now;
#define WRITE_REG_DWORD(_name, _val) do { \
        UNICODE_STRING _un; \
        RtlInitUnicodeString(&_un, (_name)); \
        val = (ULONG)(_val); \
        (VOID)WdfRegistryAssignULong(key, &_un, val); \
    } while (0)

    WRITE_REG_DWORD(L"ThermalHotspotDeciC", Context->ThermalHotspotDeciC);
    WRITE_REG_DWORD(L"ThermalSmoothedDeciC", Context->ThermalSmoothedDeciC);
    WRITE_REG_DWORD(L"ThermalPressure", Context->ThermalPressure);
    WRITE_REG_DWORD(L"FanCount", Context->FanCount);
    WRITE_REG_DWORD(L"Fan0Rpm", Context->FanLastActualRpm[0]);
    WRITE_REG_DWORD(L"Fan1Rpm", Context->FanLastActualRpm[1]);
    WRITE_REG_DWORD(L"Fan2Rpm", Context->FanLastActualRpm[2]);
    WRITE_REG_DWORD(L"Fan3Rpm", Context->FanLastActualRpm[3]);
    WRITE_REG_DWORD(L"Fan0TargetRpm", Context->FanLastTargetRpm[0]);
    WRITE_REG_DWORD(L"Fan1TargetRpm", Context->FanLastTargetRpm[1]);
    WRITE_REG_DWORD(L"Fan2TargetRpm", Context->FanLastTargetRpm[2]);
    WRITE_REG_DWORD(L"Fan3TargetRpm", Context->FanLastTargetRpm[3]);
    WRITE_REG_DWORD(L"FanCurveActive", Context->ThermalCurveActive ? 1u : 0u);
    WRITE_REG_DWORD(L"FanCurvePermille", Context->FanCurvePermille);
    WRITE_REG_DWORD(L"FanFtstUnlocked", Context->FtstUnlocked ? 1u : 0u);
    WRITE_REG_DWORD(L"OverheatThresholdDeciC", NTASI_SMC_FAN_SHUTDOWN_DECIC);
    WRITE_REG_DWORD(L"OverheatTrips", Context->ThermalOverheatTrips);
    WRITE_REG_DWORD(L"CooldownRequests", Context->Cooldown.requests);
#undef WRITE_REG_DWORD
    WdfRegistryClose(key);
}

static BOOLEAN
AppleSmcGpioReadFloatKeyLocked(
    PAPPLE_SMCGPIO_CONTEXT Context,
    const char *Name,
    UINT32 Scale,
    LONG *OutScaled
    )
{
    UCHAR bytes[4];
    UINT32 bits;

    if (!NT_SUCCESS(AppleSmcHwRead(&Context->Hw, ntasi_smc_key_encode(Name), 4u, bytes)))
        return FALSE;
    bits = (UINT32)bytes[0] | ((UINT32)bytes[1] << 8) |
           ((UINT32)bytes[2] << 16) | ((UINT32)bytes[3] << 24);
    return AppleSmcGpioFloatToScaledInt(bits, Scale, OutScaled);
}

static VOID
AppleSmcGpioThermalPollOnce(
    PAPPLE_SMCGPIO_CONTEXT Context,
    BOOLEAN *HotOut,
    BOOLEAN *EmergencyShutdownOut,
    struct ntasi_smc_thermal_poll *PollOut
    )
{
    /*
     * Live SoC/CPU/GPU thermal sensors across Apple Silicon generations.
     * Deliberately excludes boot-latched peak-hold keys (Tf06..Tf46 on M3 Max
     * T6031 never decay after a peak) and single-core transient spike keys
     * (Tp3P/Tp0c/TCMz), which are checked separately only for the 110 C
     * emergency shutdown guard.
     */
    static const char *const kCurveSensorKeys[] = {
        "TVD0", "TCMb",
        "Tp0b", "Tp2A", "Tp05", "Tp00", "Tp01",
        "Te05",
        "Tf04", "Tf14", "Tf24", "Tf34", "Tf44",
        "Tg04", "Tg0C", "Tg16", "Tg21", "Tg33", "Tg0f"
    };
    static const char *const kEmergencyPeakKeys[] = {
        "Tp3P", "TCMz"
    };
    LONG hotspot = 0;
    LONG peakDeciC = 0;
    BOOLEAN gotTemp = FALSE;
    BOOLEAN stateChanged = FALSE;
    UINT32 coolRequests;
    UCHAR fanCount = 0;
    UCHAR pressureBytes[4];
    ULONGLONG now;
    UINT32 dtMs = 2000u;
    ULONG i;

    *HotOut = FALSE;
    *EmergencyShutdownOut = FALSE;
    RtlZeroMemory(PollOut, sizeof(*PollOut)); /* T1: a poll that did not run is not cool */

    AppleSmcGpioLock();
    if (AppleSmcGpioDiagContext != Context || !Context->Hw.SessionUp) {
        AppleSmcGpioUnlock();
        return;
    }

    now = KeQueryInterruptTime();
    if (Context->LastThermalPoll100ns != 0u && now > Context->LastThermalPoll100ns) {
        ULONGLONG elapsedMs = (now - Context->LastThermalPoll100ns) / 10000ULL;
        if (elapsedMs < 500ULL)
            dtMs = 500u;
        else if (elapsedMs > 10000ULL)
            dtMs = 10000u;
        else
            dtMs = (UINT32)elapsedMs;
    }
    Context->LastThermalPoll100ns = now;

    if (!Context->FanCountProbed) {
        NTSTATUS fnumStatus = AppleSmcHwRead(
            &Context->Hw, ntasi_smc_key_encode("FNum"), 1u, &fanCount);
        if (NT_SUCCESS(fnumStatus)) {
            Context->FanCount = fanCount > 4u ? 4u : fanCount;
            Context->FanCountProbed = TRUE;
            stateChanged = TRUE;
        } else if (fnumStatus == STATUS_UNSUCCESSFUL &&
                   Context->Hw.Session.last_result_code == 0x84u) {
            /* SMC explicitly returned 0x84 (key not found) for FNum (fanless
             * Mac): cache once per session instead of re-probing every 2 s
             * forever, without poisoning transient non-0x84 command errors. */
            Context->FanCount = 0u;
            Context->FanCountProbed = TRUE;
            stateChanged = TRUE;
        }
    }

    for (i = 0u; i < RTL_NUMBER_OF(kCurveSensorKeys); i++) {
        LONG dc = 0;
        if (AppleSmcGpioReadFloatKeyLocked(Context, kCurveSensorKeys[i], 10u, &dc) &&
            dc >= 150 && dc <= 1450) {
            if (!gotTemp || dc > hotspot) {
                hotspot = dc;
                gotTemp = TRUE;
            }
        }
    }

    peakDeciC = hotspot;
    for (i = 0u; i < RTL_NUMBER_OF(kEmergencyPeakKeys); i++) {
        LONG dc = 0;
        if (AppleSmcGpioReadFloatKeyLocked(Context, kEmergencyPeakKeys[i], 10u, &dc) &&
            dc >= 150 && dc <= 1450 && dc > peakDeciC) {
            peakDeciC = dc;
        }
    }

    if (NT_SUCCESS(AppleSmcHwRead(&Context->Hw, ntasi_smc_key_encode("mTPL"), 4u, pressureBytes))) {
        Context->ThermalPressure =
            (LONG)ntasi_smc_decode_thermal_pressure(pressureBytes);
    }

    for (i = 0u; i < Context->FanCount && i < 4u; i++) {
        char acKey[5] = { 'F', (char)('0' + i), 'A', 'c', '\0' };
        LONG rpm = 0;
        if (AppleSmcGpioReadFloatKeyLocked(Context, acKey, 1u, &rpm) && rpm >= 0)
            Context->FanLastActualRpm[i] = (UINT32)rpm;
    }

    if (gotTemp) {
        struct ntasi_smc_fan_curve_output curveOut;

        Context->ThermalHotspotDeciC = hotspot;

        if (peakDeciC >= NTASI_SMC_FAN_SHUTDOWN_DECIC) {
            Context->ThermalCriticalStreak++;
            SMCGPIO_LOG(DPFLTR_ERROR_LEVEL,
                        "CRITICAL overheat reading %ld.%ld C (streak %u/3)\n",
                        peakDeciC / 10, peakDeciC % 10, Context->ThermalCriticalStreak);
            if (Context->ThermalCriticalStreak >= 3u) {
                Context->ThermalOverheatTrips++;
                *EmergencyShutdownOut = TRUE;
                stateChanged = TRUE;
            }
        } else {
            Context->ThermalCriticalStreak = 0u;
        }

        ntasi_smc_fan_curve_update(&Context->FanCurve, (int32_t)hotspot, dtMs, &curveOut);
        Context->ThermalSmoothedDeciC = (LONG)curveOut.smoothed_decic;
        Context->FanCurvePermille = curveOut.permille;

        if (hotspot >= 850 || curveOut.smoothed_decic >= 820 || curveOut.emergency)
            *HotOut = TRUE;

        if (Context->FanCount > 0u) {
            if (curveOut.active) {
                for (i = 0u; i < Context->FanCount && i < 4u; i++) {
                    UINT32 mnRpm = Context->FanMinRpm[i];
                    UINT32 mxRpm = Context->FanMaxRpm[i];
                    UINT32 targetRpm, anchorRpm, slewedRpm, prevRpm, diff;
                    BOOLEAN inKernelManual;

                    if (!curveOut.override_user && (Context->FanUserManualMask & (1u << i)) != 0u)
                        continue;

                    if (mxRpm == 0u) {
                        char mnName[5] = { 'F', (char)('0' + i), 'M', 'n', '\0' };
                        char mxName[5] = { 'F', (char)('0' + i), 'M', 'x', '\0' };
                        LONG mn = 0, mx = 0;

                        if (!AppleSmcGpioReadFloatKeyLocked(Context, mnName, 1u, &mn) ||
                            !AppleSmcGpioReadFloatKeyLocked(Context, mxName, 1u, &mx) ||
                            mn < 0 || mx <= 0 || mx < mn)
                            continue;
                        mnRpm = (UINT32)mn;
                        mxRpm = (UINT32)mx;
                        Context->FanMinRpm[i] = mnRpm;
                        Context->FanMaxRpm[i] = mxRpm;
                    }

                    targetRpm = mnRpm +
                                (UINT32)(((ULONGLONG)(mxRpm - mnRpm) *
                                              (ULONGLONG)curveOut.permille +
                                          500ULL) /
                                         1000ULL);
                    inKernelManual = ((Context->FanKernelManualMask & (1u << i)) != 0u);
                    prevRpm = Context->FanLastTargetRpm[i];
                    if (inKernelManual && prevRpm > 0u) {
                        anchorRpm = prevRpm;
                    } else {
                        anchorRpm = Context->FanLastActualRpm[i];
                        if (anchorRpm < mnRpm)
                            anchorRpm = mnRpm;
                        if (anchorRpm > mxRpm)
                            anchorRpm = mxRpm;
                    }

                    slewedRpm = ntasi_smc_fan_slew_rpm(
                        anchorRpm, targetRpm, mnRpm, mxRpm, dtMs, curveOut.emergency);
                    diff = slewedRpm > prevRpm ? (slewedRpm - prevRpm) : (prevRpm - slewedRpm);

                    if (!inKernelManual ||
                        diff >= NTASI_SMC_FAN_DEADBAND_RPM ||
                        (slewedRpm != prevRpm &&
                         (slewedRpm == mnRpm || slewedRpm == mxRpm))) {
                        UINT32 targetBits = AppleSmcGpioUintToFloatBits(slewedRpm);
                        if (NT_SUCCESS(AppleSmcGpioFanSetTargetBitsLocked(
                                Context, i, targetBits, FALSE, NULL))) {
                            if (curveOut.override_user)
                                Context->FanUserManualMask &= ~(1u << i);
                            Context->ThermalCurveActive = TRUE;
                            stateChanged = TRUE;
                        }
                    }
                }
            } else if (Context->ThermalCurveActive) {
                for (i = 0u; i < Context->FanCount && i < 4u; i++) {
                    if ((Context->FanKernelManualMask & (1u << i)) != 0u &&
                        (Context->FanUserManualMask & (1u << i)) == 0u) {
                        (VOID)AppleSmcGpioFanSetAutoLocked(Context, i, FALSE);
                    }
                }
                Context->ThermalCurveActive = FALSE;
                stateChanged = TRUE;
            }
        }
    }

    {
        BOOLEAN inStandby =
            (AppleSmcGpioGateSeen != NULL && AppleSmcGpioGateSeen->EpochActive != 0u);
        BOOLEAN displayOff =
            (InterlockedCompareExchange(&Context->DisplayOff, 0, 0) != 0);

        coolRequests = Context->Cooldown.requests;
        if (AppleSmcGpioCooldownMsLeftLocked(Context) != 0u)
            *HotOut = TRUE; /* whatever our own sensors say */
        if (Context->Cooldown.requests != coolRequests)
            stateChanged = TRUE;

        /*
         * Avoid dirtying the registry hive (and waking NVMe/ANS via lazy flush)
         * on routine cool polls during Modern Standby; still flush immediately
         * on any state transition, elevated temperature, active fan curve, or
         * whenever the display is on / outside a standby epoch.
         */
        if (stateChanged || !inStandby || !displayOff || *HotOut ||
            Context->ThermalCriticalStreak != 0u || Context->ThermalCurveActive) {
            AppleSmcGpioPublishThermalRegistryLocked(Context, stateChanged);
        }

        PollOut->read_ok = gotTemp != FALSE;
        PollOut->hot = *HotOut != FALSE;
        PollOut->hotspot_decic = (int32_t)peakDeciC; /* the emergency keys count too */
        PollOut->critical_streak = Context->ThermalCriticalStreak;
        PollOut->fan_manual = Context->ThermalCurveActive ||
                              (Context->FanUserManualMask | Context->FanKernelManualMask) != 0u;
        PollOut->epoch = inStandby != FALSE;
        PollOut->role_up = AppleSmcGpioWake.registered && !AppleSmcGpioWake.stuck;
    }
    AppleSmcGpioUnlock();
}

/* DISPATCH_LEVEL: wake the watchdog for its poll. */
static EXT_CALLBACK AppleSmcGpioThermalTimerFired;

static VOID
AppleSmcGpioThermalTimerFired(
    PEX_TIMER Timer,
    PVOID Context
    )
{
    PAPPLE_SMCGPIO_CONTEXT context = (PAPPLE_SMCGPIO_CONTEXT)Context;

    UNREFERENCED_PARAMETER(Timer);
    (VOID)KeSetEvent(&context->ThermalPollEvent, IO_NO_INCREMENT, FALSE);
}

/* {6fe69556-704a-47a0-8f24-c28d936fda47} GUID_CONSOLE_DISPLAY_STATE */
static const GUID kSmcGpioGuidConsoleDisplayState = {
    0x6fe69556, 0x704a, 0x47a0,
    { 0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47 }
};

static NTSTATUS
AppleSmcGpioDisplayStateCallback(
    _In_ LPCGUID SettingGuid,
    _In_reads_bytes_(ValueLength) PVOID Value,
    _In_ ULONG ValueLength,
    _Inout_opt_ PVOID Context
    )
{
    PAPPLE_SMCGPIO_CONTEXT context = (PAPPLE_SMCGPIO_CONTEXT)Context;
    ULONG state;
    LONG off;
    LONG prev;

    if (context == NULL || SettingGuid == NULL || Value == NULL || ValueLength < sizeof(ULONG))
        return STATUS_SUCCESS;
    if (!RtlEqualMemory(SettingGuid, &kSmcGpioGuidConsoleDisplayState, sizeof(GUID)))
        return STATUS_SUCCESS;

    state = *(const ULONG *)Value;
    off = (state == 0u) ? 1 : 0;
    prev = InterlockedExchange(&context->DisplayOff, off);
    if (context->ThermalThreadStarted) {
        if (off == 0 && prev != 0)
            (VOID)KeSetEvent(&context->ThermalDisplayWakeEvent, IO_NO_INCREMENT, FALSE);
        else if (off != 0 && prev == 0)
            (VOID)KeClearEvent(&context->ThermalDisplayWakeEvent);
    }
    return STATUS_SUCCESS;
}

static VOID
AppleSmcGpioThermalThreadRoutine(
    PVOID StartContext
    )
{
    PAPPLE_SMCGPIO_CONTEXT context = (PAPPLE_SMCGPIO_CONTEXT)StartContext;
    /* T8: no timer, no tolerance.  Never with EX_TIMER_HIGH_RESOLUTION. */
    PEX_TIMER timer = ExAllocateTimer(AppleSmcGpioThermalTimerFired, context, EX_TIMER_NO_WAKE);

    for (;;) {
        BOOLEAN hot = FALSE;
        BOOLEAN emergencyShutdown = FALSE;
        struct ntasi_smc_thermal_poll poll;
        struct ntasi_smc_thermal_cadence cadence;
        LARGE_INTEGER timeout;
        NTSTATUS waitStatus;

        /*
         * Always poll and let ntasi_smc_thermal_cadence() govern the wait:
         * DisplayOff alone must never suspend thermal monitoring indefinitely
         * (active-cooled desktops and clamshell laptops run sustained loads
         * with the display off while awake).  When cool/idle during a SoC
         * sleep epoch, EX_TIMER_NO_WAKE coalesces up to 30 s so Aura SoC
         * sleep still engages cleanly; when hot, fan-active, or outside an
         * epoch, active 1-2 s polling runs continuously.
         */
        AppleSmcGpioThermalPollOnce(context, &hot, &emergencyShutdown, &poll);
        if (emergencyShutdown) {
            SMCGPIO_LOG(DPFLTR_ERROR_LEVEL,
                        "CRITICAL OVERHEAT (>= 110 C x3): initiating immediate power-off\n");
            (VOID)NtShutdownSystem(AppleSmcShutdownPowerOff);
        }
        /* 1 s when hot, else 2 s; T4: the due time never moves. */
        cadence = ntasi_smc_thermal_cadence(&poll);
        timeout.QuadPart = -(LONGLONG)cadence.due_ms * 10000LL;
        if (timer != NULL && cadence.no_wake_ms != 0u) {
            PVOID objects[3] = {
                &context->ThermalStopEvent,
                &context->ThermalPollEvent,
                &context->ThermalDisplayWakeEvent
            };
            EXT_SET_PARAMETERS parameters;

            _Static_assert(RTL_NUMBER_OF(objects) <= THREAD_WAIT_OBJECTS,
                           "thermal wait objects exceed THREAD_WAIT_OBJECTS");
            ExInitializeSetTimerParameters(&parameters);
            parameters.NoWakeTolerance = (LONGLONG)cadence.no_wake_ms * 10000LL;
            KeClearEvent(&context->ThermalPollEvent); /* a callback that beat the cancel */
            (VOID)ExSetTimer(timer, timeout.QuadPart, 0, &parameters);
            /* T5: the backstop, an ordinary timeout past the tolerance. */
            timeout.QuadPart = -((LONGLONG)cadence.due_ms + (LONGLONG)cadence.no_wake_ms +
                                 1000LL) * 10000LL;
            waitStatus = KeWaitForMultipleObjects(RTL_NUMBER_OF(objects), objects, WaitAny,
                                                  Executive, KernelMode, FALSE, &timeout, NULL);
            (VOID)ExCancelTimer(timer, NULL);
        } else {
            waitStatus = KeWaitForSingleObject(&context->ThermalStopEvent, Executive, KernelMode,
                                               FALSE, &timeout);
        }
        if (waitStatus == STATUS_WAIT_0) /* T7 */
            break;
    }
    if (timer != NULL)
        (VOID)ExDeleteTimer(timer, TRUE, TRUE, NULL); /* T7: waits out a running callback */
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static VOID
AppleSmcGpioStartThermalWatchdog(
    PAPPLE_SMCGPIO_CONTEXT Context
    )
{
    HANDLE threadHandle = NULL;
    NTSTATUS status;

    if (Context == NULL || Context->ThermalThreadStarted)
        return;
    KeInitializeEvent(&Context->ThermalStopEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&Context->ThermalPollEvent, SynchronizationEvent, FALSE);
    KeInitializeEvent(&Context->ThermalDisplayWakeEvent, SynchronizationEvent, FALSE);
    if (Context->DisplayStateHandle == NULL && Context->Device != NULL) {
        if (!NT_SUCCESS(PoRegisterPowerSettingCallback(
                WdfDeviceWdmGetDeviceObject(Context->Device),
                &kSmcGpioGuidConsoleDisplayState,
                AppleSmcGpioDisplayStateCallback,
                Context,
                &Context->DisplayStateHandle))) {
            Context->DisplayStateHandle = NULL;
        }
    }
    status = PsCreateSystemThread(&threadHandle, THREAD_ALL_ACCESS, NULL, NULL, NULL,
                                  AppleSmcGpioThermalThreadRoutine, Context);
    if (!NT_SUCCESS(status)) {
        if (Context->DisplayStateHandle != NULL) {
            PoUnregisterPowerSettingCallback(Context->DisplayStateHandle);
            Context->DisplayStateHandle = NULL;
        }
        SMCGPIO_LOG(DPFLTR_ERROR_LEVEL, "thermal watchdog thread create failed (%08lX)\n",
                    (ULONG)status);
        return;
    }
    status = ObReferenceObjectByHandle(threadHandle, THREAD_ALL_ACCESS, *PsThreadType,
                                       KernelMode, (PVOID *)&Context->ThermalThread, NULL);
    ZwClose(threadHandle);
    if (NT_SUCCESS(status))
        Context->ThermalThreadStarted = TRUE;
}

static VOID
AppleSmcGpioStopThermalWatchdog(
    PAPPLE_SMCGPIO_CONTEXT Context
    )
{
    if (Context == NULL)
        return;
    if (Context->DisplayStateHandle != NULL) {
        PoUnregisterPowerSettingCallback(Context->DisplayStateHandle);
        Context->DisplayStateHandle = NULL;
    }
    if (!Context->ThermalThreadStarted)
        return;
    (VOID)KeSetEvent(&Context->ThermalStopEvent, IO_NO_INCREMENT, FALSE);
    if (Context->ThermalThread != NULL) {
        (VOID)KeWaitForSingleObject(Context->ThermalThread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(Context->ThermalThread);
        Context->ThermalThread = NULL;
    }
    Context->ThermalThreadStarted = FALSE;
}

/*
 * The one diagnostic engine, shared verbatim by both delivery paths: the
 * DEVICE_CONTROL preprocess (interface handles -- AppleSmcBattery's only
 * possible transport) and GpioClx's CLIENT_ControllerSpecificFunction
 * (resource-hub connection handles).  Caller holds AppleSmcGpioHwLock.
 *
 * The request is snapshotted before anything is written to the output:
 * METHOD_BUFFERED I/O hands both directions ONE system buffer, so on the
 * preprocess path `InputBuffer` and `OutputBuffer` alias each other and
 * writing the reply first would destroy the request it answers.
 */
static NTSTATUS
AppleSmcGpioDiagIo(
    PAPPLE_SMCGPIO_CONTEXT Context,
    const VOID *InputBuffer,
    SIZE_T InputBufferLength,
    PVOID OutputBuffer,
    SIZE_T OutputBufferLength,
    ULONG *BytesWritten
    )
{
    APPLE_SMCGPIO_DIAG_IN in;
    APPLE_SMCGPIO_DIAG_OUT out;
    NTSTATUS status;

    *BytesWritten = 0;
    if (InputBuffer == NULL ||
        InputBufferLength < APPLE_SMCGPIO_DIAG_IN_V2_SIZE ||
        OutputBuffer == NULL || OutputBufferLength < sizeof(out))
        return AppleSmcGpioDiagResult(Context, STATUS_INVALID_PARAMETER,
                                      FALSE);

    RtlZeroMemory(&in, sizeof(in));
    RtlCopyMemory(&in, InputBuffer,
                  InputBufferLength < sizeof(in) ? InputBufferLength
                                                 : sizeof(in));
    if (in.Version < APPLE_SMCGPIO_DIAG_VERSION_MIN ||
        in.Version > APPLE_SMCGPIO_DIAG_VERSION)
        return AppleSmcGpioDiagResult(Context, STATUS_REVISION_MISMATCH, TRUE);

    RtlZeroMemory(&out, sizeof(out));
    out.SessionUp = AppleSmcHwIsUp(&Context->Hw) ? 1u : 0u;
    out.Crashed = Context->Hw.Session.crashed ? 1u : 0u;
    out.ShmemAddress = Context->Hw.Session.shmem_address;
    out.NotificationCount = Context->Hw.Session.notification_count;
    out.LastResultCode = Context->Hw.Session.last_result_code;
    out.ConnectedMask = Context->ConnectedMask;

    switch (in.Function) {
    case APPLE_SMCGPIO_DIAG_GET_STATUS:
        RtlCopyMemory(OutputBuffer, &out, sizeof(out));
        *BytesWritten = (ULONG)sizeof(out);
        /* Rare and deliberate -- AppleSmcBattery issues it once per link
         * open -- so this is the cheap place to refresh the counters. */
        return AppleSmcGpioDiagResult(Context, STATUS_SUCCESS, TRUE);

    case APPLE_SMCGPIO_DIAG_READ_KEY:
        if (in.Size == 0 || in.Size > APPLE_SMCGPIO_DIAG_MAX_READ)
            return AppleSmcGpioDiagResult(Context, STATUS_INVALID_PARAMETER,
                                          FALSE);
        status = AppleSmcGpioEnsureSession(Context);
        if (!NT_SUCCESS(status))
            return AppleSmcGpioDiagResult(Context, status, TRUE);
        if (Context->KeyReadsAttempted != MAXULONG)
            Context->KeyReadsAttempted++;
        status = AppleSmcHwRead(&Context->Hw,
                                ntasi_smc_key_encode((const char *)in.Key),
                                (UCHAR)in.Size, out.Data);
        if (!NT_SUCCESS(status))
            return AppleSmcGpioDiagResult(Context, status, FALSE);
        /*
         * The observation this driver exists to make.  No SMC key has ever
         * been read from Windows on this machine, so the FIRST success is
         * recorded verbatim -- key name and payload -- and never overwritten.
         */
        if (Context->KeyReadsSucceeded == 0) {
            RtlCopyMemory(Context->StartTelemetry.first_key_read, in.Key,
                          sizeof(Context->StartTelemetry.first_key_read));
            RtlCopyMemory(&Context->StartTelemetry.first_key_bytes, out.Data,
                          in.Size < 4u ? (SIZE_T)in.Size : (SIZE_T)4u);
        }
        if (Context->KeyReadsSucceeded != MAXULONG)
            Context->KeyReadsSucceeded++;
        AppleSmcGpioStageReached(Context, APPLE_SMC_GPIO_STAGE_KEY_READ);
        out.Size = in.Size;
        break;

    case APPLE_SMCGPIO_DIAG_GET_KEY_INFO: {
        struct ntasi_smc_key_info info;

        status = AppleSmcGpioEnsureSession(Context);
        if (!NT_SUCCESS(status))
            return AppleSmcGpioDiagResult(Context, status, TRUE);
        status = AppleSmcHwGetKeyInfo(
            &Context->Hw, ntasi_smc_key_encode((const char *)in.Key), &info);
        if (!NT_SUCCESS(status))
            return AppleSmcGpioDiagResult(Context, status, FALSE);
        out.KeySize = info.size;
        ntasi_smc_key_decode(info.type_code, (char *)out.KeyTypeCode);
        out.KeyFlags = info.flags;
        break;
    }

    case APPLE_SMCGPIO_DIAG_GET_KEY_BY_INDEX: {
        uint32_t key;

        status = AppleSmcGpioEnsureSession(Context);
        if (!NT_SUCCESS(status))
            return AppleSmcGpioDiagResult(Context, status, TRUE);
        /* Reuse the Size field as the directory index (READ_KEY's meaning
         * does not apply to this function). */
        status = AppleSmcHwGetKeyByIndex(&Context->Hw, in.Size, &key);
        if (!NT_SUCCESS(status))
            return AppleSmcGpioDiagResult(Context, status, FALSE);
        /* The four-character key name, MSB-first, in the read-data field. */
        ntasi_smc_key_decode(key, (char *)out.Data);
        out.Size = 4u;
        break;
    }

    case APPLE_SMCGPIO_DIAG_SET_FAN_TARGET:
    case APPLE_SMCGPIO_DIAG_SET_FAN_AUTO: {
        UCHAR fanCount = 0;
        UCHAR bytes[4];
        UINT32 clamped = 0u;

        /* Fan functions are version-3 shapes; a v2-sized request cannot
         * carry FanIndex/TargetRpmBits. */
        if (in.Version < 3u || InputBufferLength < sizeof(in))
            return AppleSmcGpioDiagResult(Context, STATUS_REVISION_MISMATCH,
                                          FALSE);
        status = AppleSmcGpioEnsureSession(Context);
        if (!NT_SUCCESS(status))
            return AppleSmcGpioDiagResult(Context, status, TRUE);

        /* Only fans the firmware itself enumerates. */
        status = AppleSmcHwRead(&Context->Hw, ntasi_smc_key_encode("FNum"),
                                1u, &fanCount);
        if (!NT_SUCCESS(status))
            return AppleSmcGpioDiagResult(Context, status, FALSE);
        Context->FanCount = fanCount > 4u ? 4u : fanCount;
        Context->FanCountProbed = TRUE;
        if (in.FanIndex >= fanCount)
            return AppleSmcGpioDiagResult(Context, STATUS_INVALID_PARAMETER,
                                          FALSE);

        if (in.Function == APPLE_SMCGPIO_DIAG_SET_FAN_AUTO) {
            status = AppleSmcGpioFanSetAutoLocked(Context, in.FanIndex, TRUE);
            if (!NT_SUCCESS(status))
                return AppleSmcGpioDiagResult(Context, status, FALSE);
            break;
        }

        status = AppleSmcGpioFanSetTargetBitsLocked(
            Context, in.FanIndex, in.TargetRpmBits, TRUE, &clamped);
        if (!NT_SUCCESS(status))
            return AppleSmcGpioDiagResult(Context, status, FALSE);

        bytes[0] = (UCHAR)(clamped & 0xFFu);
        bytes[1] = (UCHAR)((clamped >> 8) & 0xFFu);
        bytes[2] = (UCHAR)((clamped >> 16) & 0xFFu);
        bytes[3] = (UCHAR)((clamped >> 24) & 0xFFu);
        /* Echo the applied (possibly clamped) target back to the caller. */
        out.Size = 4u;
        RtlCopyMemory(out.Data, bytes, 4u);
        break;
    }

    case APPLE_SMCGPIO_DIAG_SET_CHARGE_LIMIT: {
        UINT32 applied;

        /*
         * Battery charge limit is a version-3 function.  The requested percent
         * rides in the Size field (0..100; 0 or 100 == no limit / charge to
         * full).  The v2 input struct is wide enough to carry it, but only v3
         * callers speak this function.
         */
        if (in.Version < 3u)
            return AppleSmcGpioDiagResult(Context, STATUS_REVISION_MISMATCH,
                                          FALSE);
        if (in.Size > 100u)
            return AppleSmcGpioDiagResult(Context, STATUS_INVALID_PARAMETER,
                                          FALSE);
        status = AppleSmcGpioEnsureSession(Context);
        if (!NT_SUCCESS(status))
            return AppleSmcGpioDiagResult(Context, status, TRUE);

        status = AppleSmcGpioChargeLimitLocked(Context, in.Size, FALSE,
                                               &applied);
        if (!NT_SUCCESS(status))
            return AppleSmcGpioDiagResult(Context, status, FALSE);
        AppleSmcGpioChargeLimitStore(Context, applied);
        AppleSmcGpioPublishPinDiag(Context);

        /* Echo the applied (effective) end threshold back to the caller. */
        out.Size = 4u;
        RtlCopyMemory(out.Data, &applied, sizeof(applied));
        break;
    }

    case APPLE_SMCGPIO_DIAG_SET_MTP_RESET: {
        ULONG pin;

        /*
         * The multitouch reset line, and nothing else: the pin the board
         * publishes as "ntasp,smc-gpio-pin-afe-reset" in this device's _DSD
         * (read at prepare, AppleSmcGpioReadBoardDsd), driven to Key[0]
         * (0 = asserted, 1 = released; the line is active-low).  The caller
         * cannot name a pin.  This exists because GpioClx refuses
         * AppleMtpHid's resource-hub connection on J815 (an open with
         * STATUS_GPIO_INCOMPATIBLE_CONNECT_MODE, or a write with
         * STATUS_ACCESS_DENIED, ConnectIoPins never called), and the AFE
         * must be held in reset through the trackpad firmware upload.
         */
        if (in.Version < 3u || in.Key[0] > 1u)
            return AppleSmcGpioDiagResult(Context, STATUS_INVALID_PARAMETER,
                                          FALSE);
        if (Context->MtpResetMask == 0)
            return AppleSmcGpioDiagResult(Context, STATUS_NOT_SUPPORTED,
                                          FALSE);
        status = AppleSmcGpioEnsureSession(Context);
        if (!NT_SUCCESS(status))
            return AppleSmcGpioDiagResult(Context, status, TRUE);
        for (pin = 0; pin < NTASI_SMCGPIO_TOTAL_PINS; pin++) {
            uint32_t smcKey;
            uint64_t allowedMask = Context->AllowedPinMask != 0
                                       ? Context->AllowedPinMask
                                       : NTASI_SMCGPIO_ALLOWED_MASK;

            if ((Context->MtpResetMask & (UINT64_C(1) << pin)) == 0)
                continue;
            if (!ntasi_smcgpio_pin_allowed_in_mask(pin, allowedMask) ||
                ntasi_smcgpio_key_for_pin_format(pin, Context->KeyFormat,
                                                 &smcKey) != NTASI_SMCGPIO_OK)
                return AppleSmcGpioDiagResult(Context,
                                              STATUS_INVALID_PARAMETER,
                                              FALSE);
            status = AppleSmcGpioWritePinLevel(Context, pin, in.Key[0] != 0u);
            SMCGPIO_LOG(NT_SUCCESS(status) ? DPFLTR_INFO_LEVEL
                                           : DPFLTR_ERROR_LEVEL,
                        "mtp reset pin %lu -> %u (%08lX)\n", pin,
                        (unsigned)in.Key[0], (ULONG)status);
            if (!NT_SUCCESS(status))
                return AppleSmcGpioDiagResult(Context, status, TRUE);
            if (Context->PinWrites != MAXULONG)
                Context->PinWrites++;
            if (Context->MtpResetDrives != MAXULONG)
                Context->MtpResetDrives++;
            Context->StartTelemetry.flags |=
                APPLE_SMC_GPIO_TELEMETRY_FLAG_PIN_WRITTEN;
            AppleSmcGpioStageReached(Context,
                                     APPLE_SMC_GPIO_STAGE_PIN_WRITTEN);
        }
        Context->MtpResetLastLevel = in.Key[0];
        AppleSmcGpioPublishPinDiag(Context);
        break;
    }

    case APPLE_SMCGPIO_DIAG_SET_DP2HDMI_POWER: {
        uint32_t was = 0u;
        uint32_t hdmi5vWasOn = 0u;

        if (in.Version < 3u || in.Key[0] > 2u)
            return AppleSmcGpioDiagResult(Context, STATUS_INVALID_PARAMETER,
                                          FALSE);
        if (!Context->Dp2HdmiValid)
            return AppleSmcGpioDiagResult(Context, STATUS_NOT_SUPPORTED, FALSE);
        status = AppleSmcGpioEnsureSession(Context);
        if (!NT_SUCCESS(status))
            return AppleSmcGpioDiagResult(Context, status, TRUE);

        if (!Context->HdmiPwrIs64) {
            NTSTATUS rwSt = AppleSmcHwRwU32(&Context->Hw, Context->HdmiPwrKey,
                                            NTASI_SMCGPIO_CMD_OUTPUT, &was);
            if (NT_SUCCESS(rwSt) && (was & 1u) != 0u)
                hdmi5vWasOn = 1u;
            if (in.Key[0] == 2u) {
                status = rwSt;
                if (!NT_SUCCESS(status))
                    return AppleSmcGpioDiagResult(Context, status, FALSE);
            }
        } else if (in.Key[0] == 2u) {
            status = STATUS_SUCCESS;
        }

        if (in.Key[0] == 1u) {
            if (Context->Dp2HdmiPwrIs64) {
                uint64_t val = ((uint64_t)Context->Dp2HdmiPwrHi << 32) |
                               (uint64_t)Context->Dp2HdmiPwrLo | 1ULL;
                status = AppleSmcHwWriteU64(&Context->Hw,
                                            Context->Dp2HdmiPwrKey, val);
            } else {
                status = AppleSmcHwWriteU32(&Context->Hw,
                                            Context->Dp2HdmiPwrKey, 0x00800001u);
            }
            if (!NT_SUCCESS(status))
                return AppleSmcGpioDiagResult(Context, status, TRUE);

            if (Context->HdmiPwrIs64) {
                uint64_t val = ((uint64_t)Context->HdmiPwrHi << 32) |
                               (uint64_t)Context->HdmiPwrLo | 1ULL;
                status = AppleSmcHwWriteU64(&Context->Hw, Context->HdmiPwrKey,
                                            val);
            } else {
                status = AppleSmcHwWriteU32(&Context->Hw, Context->HdmiPwrKey,
                                            0x00800001u);
            }
            if (!NT_SUCCESS(status))
                return AppleSmcGpioDiagResult(Context, status, TRUE);

            SMCGPIO_LOG(DPFLTR_INFO_LEVEL,
                        "dp2hdmi power ON (5v_was=%u raw=0x%x)\n",
                        hdmi5vWasOn, was);
        } else if (in.Key[0] == 0u) {
            if (Context->HdmiPwrIs64) {
                uint64_t val = (((uint64_t)Context->HdmiPwrHi << 32) |
                                (uint64_t)Context->HdmiPwrLo) & ~1ULL;
                status = AppleSmcHwWriteU64(&Context->Hw, Context->HdmiPwrKey,
                                            val);
            } else {
                status = AppleSmcHwWriteU32(&Context->Hw, Context->HdmiPwrKey,
                                            0x00800000u);
            }
            if (!NT_SUCCESS(status))
                return AppleSmcGpioDiagResult(Context, status, TRUE);

            if (Context->Dp2HdmiPwrIs64) {
                uint64_t val = (((uint64_t)Context->Dp2HdmiPwrHi << 32) |
                                (uint64_t)Context->Dp2HdmiPwrLo) & ~1ULL;
                status = AppleSmcHwWriteU64(&Context->Hw,
                                            Context->Dp2HdmiPwrKey, val);
            } else {
                status = AppleSmcHwWriteU32(&Context->Hw,
                                            Context->Dp2HdmiPwrKey, 0x00800000u);
            }
            if (!NT_SUCCESS(status))
                return AppleSmcGpioDiagResult(Context, status, TRUE);

            SMCGPIO_LOG(DPFLTR_INFO_LEVEL, "dp2hdmi power OFF\n");
        }

        out.Size = 8u;
        RtlCopyMemory(out.Data + 0u, &hdmi5vWasOn, sizeof(uint32_t));
        RtlCopyMemory(out.Data + 4u, &was, sizeof(uint32_t));
        break;
    }

    case APPLE_SMCGPIO_DIAG_SET_POWER_MODE: {
        struct ntasi_smc_key_info info;

        /* A notice for the SMC, sent by AppleCpuFreqPep with every change of
         * the mode.  Its content is fixed (AppleSmcSessionCore.h); a firmware
         * without the key, or with another size of it, gets nothing. */
        if (in.Version < 3u || in.Size > APPLE_SMC_POWER_MODE_LOW)
            return AppleSmcGpioDiagResult(Context, STATUS_INVALID_PARAMETER,
                                          FALSE);
        status = AppleSmcGpioEnsureSession(Context);
        if (!NT_SUCCESS(status))
            return AppleSmcGpioDiagResult(Context, status, TRUE);
        status = AppleSmcHwGetKeyInfo(
            &Context->Hw, ntasi_smc_key_encode(NTASI_SMC_POWER_MODE_KEY), &info);
        if (status == STATUS_UNSUCCESSFUL ||
            (NT_SUCCESS(status) && info.size != NTASI_SMC_POWER_MODE_SIZE))
            return AppleSmcGpioDiagResult(Context, STATUS_NOT_SUPPORTED, FALSE);
        if (!NT_SUCCESS(status))
            return AppleSmcGpioDiagResult(Context, status, FALSE);
        status = AppleSmcHwWritePowerMode(&Context->Hw,
                                          ++Context->PowerModeWrites,
                                          in.Size == APPLE_SMC_POWER_MODE_LOW);
        SMCGPIO_LOG(NT_SUCCESS(status) ? DPFLTR_INFO_LEVEL
                                       : DPFLTR_WARNING_LEVEL,
                    "power mode notice: %s (%08lX)\n",
                    in.Size == APPLE_SMC_POWER_MODE_LOW ? "low power"
                                                        : "automatic",
                    (ULONG)status);
        if (!NT_SUCCESS(status))
            return AppleSmcGpioDiagResult(Context, status, FALSE);
        break;
    }

    case APPLE_SMCGPIO_DIAG_GET_COOLDOWN: {
        /* Says what is known; never starts a session or sends a command. */
        uint32_t msLeft = AppleSmcGpioCooldownMsLeftLocked(Context);

        out.Size = APPLE_SMC_COOLDOWN_REPLY_SIZE;
        RtlCopyMemory(out.Data + 0u, &msLeft, sizeof(uint32_t));
        RtlCopyMemory(out.Data + 4u, &Context->Cooldown.requests, sizeof(uint32_t));
        status = STATUS_SUCCESS;
        break;
    }

    default:
        /* No other function exists.  The only writable objects are the
         * firmware-enumerated fan target/mode keys, the charge limit, the
         * multitouch reset lines and the power mode above. */
        return AppleSmcGpioDiagResult(Context, STATUS_INVALID_DEVICE_REQUEST,
                                      TRUE);
    }

    RtlCopyMemory(OutputBuffer, &out, sizeof(out));
    *BytesWritten = (ULONG)sizeof(out);
    return AppleSmcGpioDiagResult(Context, status, FALSE);
}

NTSTATUS
AppleSmcGpioControllerSpecificFunction(
    PVOID Context,
    PGPIO_CLIENT_CONTROLLER_SPECIFIC_FUNCTION_PARAMETERS Parameters
    )
{
    PAPPLE_SMCGPIO_CONTEXT context = Context;
    ULONG bytesWritten = 0;
    NTSTATUS status;

    AppleSmcGpioLock();
    status = AppleSmcGpioDiagIo(context, Parameters->InputBuffer,
                                Parameters->InputBufferLength,
                                Parameters->OutputBuffer,
                                Parameters->OutputBufferLength,
                                &bytesWritten);
    AppleSmcGpioUnlock();
    Parameters->BytesWritten = bytesWritten;
    return status;
}

/*
 * WDM preprocess for IRP_MJ_DEVICE_CONTROL, registered in EvtDeviceAdd (the
 * evidence for why it must exist and why it runs first lives there).  It
 * owns exactly one shape of request -- the diagnostic IOCTL on a
 * device-interface handle, the case GpioClx completes unseen with
 * STATUS_INVALID_DEVICE_REQUEST -- and forwards everything else to the
 * framework untouched, so connection-handle dispatch, GpioClx's own IOCTLs
 * and unknown codes behave exactly as before this callback existed.
 *
 * METHOD_BUFFERED (the IOCTL's own transfer type): the request arrives
 * captured in Irp->AssociatedIrp.SystemBuffer and the I/O manager copies
 * Information bytes back on completion, so no user pointer is ever touched
 * here.  Non-PASSIVE callers are forwarded rather than served because the
 * SMC transport and the telemetry write both require PASSIVE_LEVEL.
 */
/*
 * Hand a request this callback does not own back to KMDF (GpioClx's queues).
 * WdfDeviceWdmDispatchPreprocessedIrp has IoCallDriver's contract: it moves
 * the IRP to the next stack location itself, so the caller must skip (or copy)
 * its own location first.  Without the skip, GpioClx read the lower driver's
 * empty stack location instead of the connection IOCTL: every
 * IOCTL_GPIO_WRITE_PINS from AppleMtpHid (the J815 AFE reset, SMC GPIO 28)
 * failed with 0xC0000182 and never reached ConnectIoPins or the pin write.
 */
static NTSTATUS
AppleSmcGpioForwardPreprocessed(
    WDFDEVICE Device,
    PIRP Irp
    )
{
    IoSkipCurrentIrpStackLocation(Irp);
    return WdfDeviceWdmDispatchPreprocessedIrp(Device, Irp);
}

/* Serialize both edges with the SMC owner's session and sleep vote.
 * Windows schedules the wait with interrupts enabled. The bus owns
 * PERST and the post-release settling interval. */
NTSTATUS
AppleSmcGpioEvtInternalControl(WDFDEVICE Device, PIRP Irp)
{
    PIO_STACK_LOCATION s = IoGetCurrentIrpStackLocation(Irp);
    PAPPLE_SMCGPIO_CONTEXT ctx;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    LARGE_INTEGER hold;

    if (s->Parameters.DeviceIoControl.IoControlCode != IOCTL_INTERNAL_APPLE_SMC_N1_RESET)
        return AppleSmcGpioForwardPreprocessed(Device, Irp);
    if (Irp->RequestorMode != KernelMode || KeGetCurrentIrql() != PASSIVE_LEVEL ||
        !s->FileObject || s->FileObject->FileName.Length ||
        s->Parameters.DeviceIoControl.InputBufferLength ||
        s->Parameters.DeviceIoControl.OutputBufferLength)
        goto complete;

    AppleSmcGpioLock();
    ctx = AppleSmcGpioDiagContext;
    if (ctx && ctx->ControllerStopped) {
        WdfWaitLockRelease(AppleSmcGpioHwLock);
        status = STATUS_DEVICE_NOT_READY;
        goto complete;
    }
    if (!ctx || ctx->Device != Device || !AppleSmcHwIsUp(&ctx->Hw)) {
        status = STATUS_DEVICE_NOT_READY;
    } else if (!ctx->N1ResetValid) {
        status = STATUS_NOT_SUPPORTED;
    } else if (ctx->N1ResetIs64) {
        uint64_t baseVal = ((uint64_t)ctx->N1ResetHi << 32) |
                           (uint64_t)ctx->N1ResetLo;
        status = AppleSmcHwWriteU64(&ctx->Hw, ctx->N1ResetKey, baseVal);
        if (NT_SUCCESS(status)) {
            hold.QuadPart = -50LL * 10000;
            KeDelayExecutionThread(KernelMode, FALSE, &hold);
            status = AppleSmcHwWriteU64(&ctx->Hw, ctx->N1ResetKey,
                                        baseVal | 1ULL);
        }
    } else {
        status = AppleSmcHwWriteU32(&ctx->Hw, ctx->N1ResetKey, ctx->N1ResetLo);
        if (NT_SUCCESS(status)) {
            hold.QuadPart = -50LL * 10000;
            KeDelayExecutionThread(KernelMode, FALSE, &hold);
            status = AppleSmcHwWriteU32(&ctx->Hw, ctx->N1ResetKey,
                                        ctx->N1ResetLo | 1u);
        }
    }
    AppleSmcGpioUnlock();
complete:
    Irp->IoStatus.Status = status;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return status;
}

NTSTATUS
AppleSmcGpioEvtWdmIoctlPreprocess(
    WDFDEVICE Device,
    PIRP Irp
    )
{
    PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(Irp);
    PAPPLE_SMCGPIO_CONTEXT context;
    ULONG bytesWritten = 0;
    NTSTATUS status;

    if (!ntasi_smcgpio_diag_preprocess_owns(
            stack->Parameters.DeviceIoControl.IoControlCode,
            stack->FileObject != NULL,
            stack->FileObject != NULL ? stack->FileObject->FileName.Length
                                      : 0u) ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return AppleSmcGpioForwardPreprocessed(Device, Irp);

    AppleSmcGpioLock();
    context = AppleSmcGpioDiagContext;
    if (context == NULL) {
        /* No controller yet, or teardown already unpublished it.  GpioClx's
         * refusal is the status-quo answer and must come from GpioClx. */
        AppleSmcGpioUnlock();
        return AppleSmcGpioForwardPreprocessed(Device, Irp);
    }
    if (context->ControllerStopped) {
        WdfWaitLockRelease(AppleSmcGpioHwLock);
        Irp->IoStatus.Status = STATUS_DEVICE_NOT_READY;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_DEVICE_NOT_READY;
    }
    if (context->DiagPreprocessServed != MAXULONG)
        context->DiagPreprocessServed++;
    status = AppleSmcGpioDiagIo(
        context, Irp->AssociatedIrp.SystemBuffer,
        stack->Parameters.DeviceIoControl.InputBufferLength,
        Irp->AssociatedIrp.SystemBuffer,
        stack->Parameters.DeviceIoControl.OutputBufferLength, &bytesWritten);
    AppleSmcGpioUnlock();

    Irp->IoStatus.Status = status;
    Irp->IoStatus.Information = bytesWritten;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return status;
}
