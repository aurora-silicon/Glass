/* SPDX-License-Identifier: MIT */
#ifndef APPLE_DISPLAY_DIRECT_SESSION_PLATFORM_H
#define APPLE_DISPLAY_DIRECT_SESSION_PLATFORM_H

#include <ntddk.h>

#include "AppleDisplayDirectCore.h"
#include "AppleDisplayDirectSessionCore.h"
#include "AppleDisplayGpuInterface.h"
#include "AppleDisplayModeCore.h"

/*
 * J813 DCP session gates 5b ('D13B'), 5c ('D13C') and 5d ('D13D', screen
 * sleep: blank, hold, restore of iBoot's scanout), kernel side. Failure
 * model: tests/DIRECT-GATE-FAILURE-MODEL.md.
 *
 * Called by AppleDisplayDirectPlatformProbeStart at PASSIVE_LEVEL after the
 * arm was consumed and the read-only probe ran (Probe is its result). Maps
 * the DCP registers and the three inherited DART roots, runs the portable
 * session core with spin polling, watches the mailbox for 2 s, writes
 * REG_BINARY AppleDisplayDirectSessionV1 to the device key and returns a
 * failure status for StartDevice, so BasicDisplay keeps the panel. Memory
 * the DCP was given is never freed; the DCP is left adopted until reboot.
 *
 * Compiled only into AppleDisplay.sys (APPLE_DISPLAY_DIRECT_SESSION).
 */
NTSTATUS AppleDisplayDirectSessionGateRun(
    _In_ PDEVICE_OBJECT PhysicalDeviceObject, _In_ ULONG Arm,
    _In_ const struct asi_direct_probe_result *Probe);
NTSTATUS AppleDisplayDirectSessionGateRunEx(
    _In_ PDEVICE_OBJECT PhysicalDeviceObject,
    _In_ const struct asi_dcp_board_config *Board, _In_ ULONG Arm,
    _In_ const struct asi_direct_probe_result *Probe);

/*
 * Gate 6 ('D13G'): the panel owner. Same start as 5c, then the session
 * lives on: a system thread services the mailbox every 2 ms and rewrites
 * AppleDisplayDirectSessionV1 and AppleDisplayDirectOwnerV1 every 10 s and after
 * every power change. STATUS_SUCCESS means the DCP is up and StartDevice
 * may continue on the POST-only path; on failure everything is recorded and
 * StartDevice must fail. Failure model items 26-36.
 */
/*
 * Arm 'D13L' (failure model item 74): copy the DCP's crashlog into REG_BINARY
 * AppleDisplayDirectCrashlogV1, read-only, adopting nothing (no RTKit, no DCP
 * call, no mailbox write). Probe is this start's read-only probe; only a
 * range inside one of its walked sid-23 runs, outside OS RAM, is mapped.
 * The record (v2, items 80-86) also holds the 'CLGH' layout found, a second
 * read's comparison and the display DARTs' error registers (read only).
 * PASSIVE_LEVEL. The caller still fails StartDevice.
 */
/* Read-only administrator COLLECT; every destructive experiment mode refused. */
VOID AppleDisplayDirectOwnerCollect(_Inout_updates_bytes_(Size) PUCHAR Io,
                                  _In_ ULONG Size);
#if APPLE_DISPLAY_DIRECT_BURST
/*
 * Range build, item 6 (experiment version only). DcpBurstEnable = 1 was
 * consumed at this StartDevice: the owner started next may run the burst.
 */
VOID AppleDisplayDirectSetBurstArmed(_In_ BOOLEAN Armed);

/*
 * One burst step from DxgkDdiEscape, PASSIVE_LEVEL, in the caller's thread.
 * Io is the caller's fixed ASI_DIRECT_BURST_IO_SIZE buffer, already copied
 * into kernel memory. Refused unless the caller's token is an
 * administrator's; then the owner lock, the step, and the owner record
 * written and flushed before return.
 */
VOID AppleDisplayDirectOwnerBurst(_Inout_updates_bytes_(Size) PUCHAR Io,
                                _In_ ULONG Size);
#endif

NTSTATUS AppleDisplayDirectCrashlogDump(
    _In_ PDEVICE_OBJECT PhysicalDeviceObject,
    _In_ const struct asi_direct_probe_result *Probe);
NTSTATUS AppleDisplayDirectCrashlogDumpEx(
    _In_ PDEVICE_OBJECT PhysicalDeviceObject,
    _In_ const struct asi_dcp_board_config *Board,
    _In_ const struct asi_direct_probe_result *Probe);

/* Optional DCP firmware protocol override set by unified GPU startup once it
 * classifies the booted macOS stub (enum asi_dcp_proto_override: 0 = board
 * default, 2 = v27.2, 3 = v27.3). */
VOID AppleDisplayDirectSetFirmwareProtoOverride(_In_ uint32_t ProtoOverride);

/* Thread the _CRS-supplied ASCWrap v8 DCP post-office mailbox window
 * (e.g. unified _CRS[21] / J804ExtraResources.windows[5]) into the direct DCP
 * session/IRQ layer so post-office boards map _CRS instead of a hardcoded PA. */
VOID AppleDisplayDirectSetPostOfficeMailbox(_In_ uint64_t Phys,
                                            _In_ uint32_t Length);

NTSTATUS AppleDisplayDirectOwnerStart(
    _In_ PDEVICE_OBJECT PhysicalDeviceObject, _In_ ULONG Arm,
    _In_ const struct asi_direct_probe_result *Probe);
NTSTATUS AppleDisplayDirectOwnerStartEx(
    _In_ PDEVICE_OBJECT PhysicalDeviceObject,
    _In_ const struct asi_dcp_board_config *Board, _In_ ULONG Arm,
    _In_ const struct asi_direct_probe_result *Probe);
BOOLEAN AppleDisplayDirectOwnerActive(VOID);
const struct asi_dcp_board_config *AppleDisplayDirectOwnerBoard(VOID);
/* Live active refresh rate (60 inherited, or 120 on J516c ProMotion) and
 * DCP 16.16 timing fps + HDR/XDR capability + per-surface color metadata. */
uint32_t AppleDisplayDirectOwnerRefreshHz(VOID);
uint32_t AppleDisplayDirectOwnerTimingFps16_16(VOID);
BOOLEAN AppleDisplayDirectOwnerHdrCapable(VOID);
NTSTATUS AppleDisplayDirectScanoutSetColor(APPLE_DISPLAY_SCANOUT_HANDLE Handle,
    uint8_t Colorspace, uint8_t XferFunc, uint32_t EdrHeadroomX1000);
VOID AppleDisplayDirectOwnerSetActiveSourceMode(
    uint32_t Width, uint32_t Height, uint8_t ScalingMode);
NTSTATUS AppleDisplayDirectScanoutReconfigure(APPLE_DISPLAY_SCANOUT_HANDLE Handle,
    uint32_t Width, uint32_t Height, uint32_t Stride);
/* Selected remains true after stop, so v3 handles never fall through to a
 * different backend. All functions below require PASSIVE_LEVEL. */
BOOLEAN AppleDisplayDirectScanoutSelected(VOID);
BOOLEAN AppleDisplayDirectScanoutExclusive(VOID);
NTSTATUS AppleDisplayDirectScanoutCaps(struct apple_display_scanout_caps_v3 *Caps);
NTSTATUS AppleDisplayDirectScanoutRegister(
    APPLE_DISPLAY_PRESENT_COMPLETION_CALLBACK Callback, PVOID Context);
NTSTATUS AppleDisplayDirectScanoutMap(const uint64_t *Pages, uint32_t Count,
    uint32_t Width, uint32_t Height, uint32_t Stride, uint32_t Format,
    APPLE_DISPLAY_SCANOUT_HANDLE *Handle, uint64_t *Dva);
NTSTATUS AppleDisplayDirectScanoutPresent(APPLE_DISPLAY_SCANOUT_HANDLE Handle,
    uint32_t *SwapId);
/* A video picture under the desktop. `dst` is in pixels of the desktop, `src`
 * in pixels of the video (asi_disp_video_layer_rects makes both). */
struct apple_display_video_layer {
    APPLE_DISPLAY_SCANOUT_HANDLE handle;
    struct asi_disp_rect src, dst;
};
/* Whether the panel's display processor and firmware take a video layer. Any
 * IRQL. */
BOOLEAN AppleDisplayDirectScanoutVideoSupported(VOID);
/* Format is ASI_DIRECT_SCANOUT_NV12 and up; both planes have the same Stride
 * and the chroma plane starts ChromaOffset bytes into the pages. Retired and
 * unmapped like a desktop surface. */
NTSTATUS AppleDisplayDirectScanoutMapVideo(const uint64_t *Pages,
    uint32_t Count, uint32_t Width, uint32_t Height, uint32_t Stride,
    uint32_t ChromaOffset, uint32_t Format,
    APPLE_DISPLAY_SCANOUT_HANDLE *Handle, uint64_t *Dva);
/* The desktop with a video under it, in one swap. The desktop must be BGRA8:
 * its alpha decides where the video shows. A plain
 * AppleDisplayDirectScanoutPresent takes the video away again. */
NTSTATUS AppleDisplayDirectScanoutPresentVideo(
    APPLE_DISPLAY_SCANOUT_HANDLE Handle,
    const struct apple_display_video_layer *Video, uint32_t *SwapId);
NTSTATUS AppleDisplayDirectScanoutRetired(APPLE_DISPLAY_SCANOUT_HANDLE Handle,
    uint32_t *Retired);
NTSTATUS AppleDisplayDirectScanoutUnmap(APPLE_DISPLAY_SCANOUT_HANDLE Handle);
/* The internal panel's monitor power; callable at IRQL <= APC_LEVEL. */
NTSTATUS AppleDisplayDirectOwnerSetPanelPower(_In_ BOOLEAN On);
/* Live panel power state (TRUE when panel is unblanked / D0). */
BOOLEAN AppleDisplayDirectOwnerPanelOn(VOID);
/* Deliver any external completion event settled during power/brightness ops.
 * PASSIVE_LEVEL, no AppleDisplay DcpRuntimeLock held. */
VOID AppleDisplayDirectOwnerDeliverPending(VOID);
/* Gate 7 ('D13H') only: Windows' brightness goes through the owner. */
BOOLEAN AppleDisplayDirectOwnerBrightnessEnabled(VOID);
/* Live saved/reported panel brightness in nits (0 if unavailable). */
ULONG AppleDisplayDirectOwnerGetBrightness(VOID);
/* Gate 7: show the POST framebuffer through the DCP (PASSIVE, unlocked). */
NTSTATUS AppleDisplayDirectOwnerAttachSurface(_In_ PHYSICAL_ADDRESS Physical,
                                            _In_ ULONG Width,
                                            _In_ ULONG Height,
                                            _In_ ULONG Pitch);
/* Gate 8 (items 69, 70): the same attach with a back buffer mapped first;
 * *FlipsEnabled when flips are on, *BackMapped when the DART maps the back
 * buffer (then it must never be freed). PASSIVE, unlocked. */
NTSTATUS AppleDisplayDirectOwnerAttachSurfaces(_In_ PHYSICAL_ADDRESS Physical,
                                             _In_ PHYSICAL_ADDRESS BackPhysical,
                                             _In_ ULONG64 BackLength,
                                             _In_ ULONG Width, _In_ ULONG Height,
                                             _In_ ULONG Pitch,
                                             _Out_ BOOLEAN *FlipsEnabled,
                                             _Out_ BOOLEAN *BackMapped);
/* Gate 7: a nits level from Windows; IRQL <= APC_LEVEL. */
NTSTATUS AppleDisplayDirectOwnerSetBrightness(_In_ ULONG Nits);
/*
 * Gate 8 ('D13I'): vsync-paced, tear-free flips (failure model items 55-71).
 * AttachSurfaces maps the back buffer before the first swap (items 69, 70).
 * FlipBegin (PASSIVE) records the
 * frame's damage (NULL = whole screen) as {left, top, right, bottom}, waits
 * for the previous flip, and on STATUS_SUCCESS returns with the owner lock
 * HELD: draw Copy into buffer Index (0 = the POST framebuffer, 1 = the back
 * buffer), then FlipCommit, which flips and releases the lock.
 * STATUS_DEVICE_BUSY: the frame was skipped (item 56); STATUS_DEVICE_NOT_READY:
 * no flips (use the gate 7 path).
 */
BOOLEAN AppleDisplayDirectOwnerFlipArmed(VOID);
NTSTATUS AppleDisplayDirectOwnerFlipBegin(_In_opt_ const LONG *Damage,
                                        _Out_ ULONG *Index, _Out_ LONG *Copy,
                                        _Out_ BOOLEAN *CopyValid);
VOID AppleDisplayDirectOwnerFlipCommit(_In_ BOOLEAN Drawn);
/* Adapter power (PASSIVE, no AppleDisplay lock held). Suspend holds the
 * service thread off the session from adapter D3. Resume, at adapter D0,
 * reads the DART roots again: a warm DCP runs on; one iBoot cold-booted
 * (S4) is restarted on its new roots and the panel given back to whoever
 * owned it; anything else stops the run without touching the DCP. */
VOID AppleDisplayDirectOwnerSuspend(VOID);
NTSTATUS AppleDisplayDirectOwnerResume(VOID);
/* PASSIVE_LEVEL. Stops the service thread and writes the final records. */
VOID AppleDisplayDirectOwnerStop(VOID);
/* Graceful normal lifecycle: exact POST restore plus all external token
 * unmaps, while service and completion delivery remain alive on BUSY. */
NTSTATUS AppleDisplayDirectOwnerQuiesce(VOID);
NTSTATUS AppleDisplayDirectOwnerTryStop(VOID);

/*
 * IRQ-driven J813 DCP mailbox completion (AIC 779 -> GSIV 779).
 *
 * When ACPI\AURA8171 publishes a 3rd interrupt descriptor (GSIV 779,
 * dcp-mbox recv-not-empty), AppleAgxWddm calls AppleDisplayDirectIrqPrepare
 * early in StartDevice (before GPU/DCP bring-up) so the DIRQL ISR always
 * drains the level-high ASC v4 I2A FIFO into a lockless 128-slot SPSC ring.
 * On older 2-IRQ UEFI tables, Prepare is not called and J813 falls back
 * seamlessly to its existing polling transport.
 */
typedef NTSTATUS (*APPLE_DISPLAY_DIRECT_SYNC_EXEC)(
    _In_opt_ PVOID Context,
    _In_ PKSYNCHRONIZE_ROUTINE SynchronizeRoutine,
    _In_opt_ PVOID RoutineContext,
    _Out_ PBOOLEAN ReturnValue);

NTSTATUS AppleDisplayDirectIrqPrepare(
    _In_opt_ APPLE_DISPLAY_DIRECT_SYNC_EXEC SyncExec,
    _In_opt_ PVOID SyncContext);
NTSTATUS AppleDisplayDirectIrqPrepareEx(
    _In_ const struct asi_dcp_board_config *Board,
    _In_opt_ APPLE_DISPLAY_DIRECT_SYNC_EXEC SyncExec,
    _In_opt_ PVOID SyncContext);
NTSTATUS AppleDisplayDirectIrqPreparePhys(
    _In_ uint64_t MailboxPhys,
    _In_ SIZE_T MailboxLen,
    _In_ BOOLEAN PostOffice,
    _In_opt_ APPLE_DISPLAY_DIRECT_SYNC_EXEC SyncExec,
    _In_opt_ PVOID SyncContext);
VOID AppleDisplayDirectIrqEnterRuntime(VOID);
VOID AppleDisplayDirectIrqSilence(VOID);

/*
 * A driver update without a restart (drivers/AppleAgxWddm/
 * FAILURE-MODES-live-update.md). The DCP keeps running and talking while no
 * driver is there, so the messages the leaving driver's ISR reads travel with
 * the hand-over in a Carry, which outlives both images.
 */
#define APPLE_DISPLAY_DIRECT_CARRY_MESSAGES 120u
typedef struct _APPLE_DISPLAY_DIRECT_CARRY {
    volatile LONG Count;
    volatile LONG Lost; /* messages that did not fit: no hand-over then */
    struct {
        uint64_t Low, High, RxTimeUs;
    } Message[APPLE_DISPLAY_DIRECT_CARRY_MESSAGES];
} APPLE_DISPLAY_DIRECT_CARRY, *PAPPLE_DISPLAY_DIRECT_CARRY;

/* TRUE before a stop that will be handed over: silence requests are ignored.
 * FALSE when the hand-over is off after all: silences at once. */
VOID AppleDisplayDirectIrqKeep(_In_ BOOLEAN Keep);
/* The next driver, before its device's interrupts are connected: the carried
 * messages first in the ring, then the mailbox. The later IrqPrepare only adds
 * the caller's synchronization. PASSIVE_LEVEL. */
NTSTATUS AppleDisplayDirectIrqAdopt(
    _In_ uint64_t MailboxPhys, _In_ SIZE_T MailboxLen, _In_ BOOLEAN PostOffice,
    _In_ const APPLE_DISPLAY_DIRECT_CARRY *Carry);

/* The panel owner as one driver leaves it to the next. Everything it points
 * to is pool or contiguous memory that no driver frees. */
typedef struct _APPLE_DISPLAY_DIRECT_HANDOVER {
    ULONG BoardId;     /* enum of asi_dcp_board_config.board_id */
    ULONG Arm;
    ULONG S2rEnabled;  /* the session was started to be powered off */
    ULONG PostOffice;
    uint64_t MailboxPhys; /* 0: the mailbox is polled, no interrupt */
    uint64_t MailboxLength;
    uint64_t Roots[ASI_DIRECT_STREAM_COUNT]; /* physical */
    struct asi_direct_session *Session;
    struct asi_direct_probe_result *Probe;
    PAPPLE_DISPLAY_DIRECT_CARRY Carry;
    struct asi_direct_owner_state Owner;
    uint64_t AllocatedBytes;
    ULONG Allocations, Tables;
    PVOID CursorRaw; /* NULL: no hardware cursor */
    PVOID CursorShadow;
    uint64_t CursorOffset;
    uint64_t CursorIova;
    PVOID BackVa;    /* Owner.kept[1]'s CPU address; AppleDisplay.c's */
} APPLE_DISPLAY_DIRECT_HANDOVER, *PAPPLE_DISPLAY_DIRECT_HANDOVER;

/* Before that stop: nothing is wrong with the running owner that would refuse
 * the release after it. PASSIVE_LEVEL. */
BOOLEAN AppleDisplayDirectOwnerHandoverReady(VOID);
/* The structures Session and Probe point to, for the version check. */
VOID AppleDisplayDirectHandoverSizes(_Out_ uint32_t *Session,
                                     _Out_ uint32_t *Probe);
/* After the adoption: what only the hand-over itself needed. */
VOID AppleDisplayDirectHandoverFree(
    _Inout_ PAPPLE_DISPLAY_DIRECT_HANDOVER In);

/* After a successful stop under AppleDisplayDirectIrqKeep(TRUE). On success the
 * session is Out's and this driver has no owner any more; on failure nothing
 * is handed over and the mailbox is silenced as after any other stop. */
NTSTATUS AppleDisplayDirectOwnerRelease(
    _Out_ PAPPLE_DISPLAY_DIRECT_HANDOVER Out);
/* In place of AppleDisplayDirectOwnerStartEx. Sends the DCP nothing. */
NTSTATUS AppleDisplayDirectOwnerAdopt(
    _In_ PDEVICE_OBJECT PhysicalDeviceObject,
    _In_ const struct asi_dcp_board_config *Board,
    _In_ const APPLE_DISPLAY_DIRECT_HANDOVER *In);
BOOLEAN AppleDisplayDirectIrqActive(VOID);
/* Callable at DIRQL from AgxwG17InterruptRoutine. Always drains I2A when
 * armed (or discards in silence state) so level-high AIC 779 can never storm. */
BOOLEAN AppleDisplayDirectInterruptRoutine(_Out_opt_ BOOLEAN *WakeDpc);
/* Callable at DISPATCH_LEVEL (backup wakeup from AgxwDpcRoutine). */
VOID AppleDisplayDirectDpcRoutine(VOID);

/*
 * J813 H17G DCP hardware cursor plane (32-bpp ARGB8888, up to 64x64 logical
 * centered inside 128x128 linear BGRA surfaces packed into the tail of scanout
 * window 0). Piggybacks on active primary flips (zero extra RPCs) and submits
 * coalesced standalone cursor swaps when DWM is idle.
 */
BOOLEAN AppleDisplayDirectCursorReady(VOID);
NTSTATUS AppleDisplayDirectCursorSetPosition(
    _In_ INT X, _In_ INT Y, _In_ BOOLEAN Visible, _In_ BOOLEAN UpdatePosition);
NTSTATUS AppleDisplayDirectCursorSetShape(
    _In_ ULONG Flags,
    _In_ const VOID *Pixels,
    _In_ ULONG Width, _In_ ULONG Height, _In_ ULONG Pitch,
    _In_ ULONG XHot, _In_ ULONG YHot);
VOID AppleDisplayDirectCursorSetSourceVisible(_In_ BOOLEAN Visible);

#endif
