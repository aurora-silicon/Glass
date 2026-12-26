/* SPDX-License-Identifier: MIT */
/*
 * AppleAgxWddm -- the WDDM 2.2 hardware-scheduling and periodic-notification
 * DDIs, all of which this driver declines.
 *
 * WHY THIS FILE EXISTS AT ALL.  Nothing here is reachable at the revision the
 * driver currently declares: AGXW_DDI_INTERFACE_VERSION is 0x6003
 * (DXGKDDI_INTERFACE_VERSION_WDDM2_1) and every member below first appears in
 * the _WDDM2_2 block of DRIVER_INITIALIZATION_DATA.  Raising the pin to 0x700A
 * previously failed on the target with CM_PROB_FAILED_ADD / 0xC0000219
 * STATUS_DRIVER_UNABLE_TO_LOAD because this surface was simply absent, and the
 * only capability the driver actually wants from 2.2 --
 * DxgkDdiGetMultiPlaneOverlayCaps -- is unreachable until it is present.
 * Keeping the refusals here, compiled behind the same guard the WDK uses,
 * makes that uplift a change to one number rather than a new design.
 *
 * WHY REFUSALS AND NOT IMPLEMENTATIONS.  Hardware scheduling moves submission
 * ownership to user mode: the UMD writes a ring and rings a doorbell, and the
 * kernel is no longer in the path of an individual DMA buffer.  AGX genuinely
 * is a ring plus a doorbell, so this is attractive (CONTRACT.md SS7.2.5), but
 * this driver's submission path is a kernel transaction with rollback: it
 * materialises firmware records, publishes a channel, and can un-publish the
 * whole thing on failure.  None of that can be driven from user mode as it
 * stands, so a hardware queue here would have to either lie about ordering or
 * silently drop work.  Refusing is the honest answer and costs nothing: the
 * OS falls back to the packet-scheduled path this driver already implements.
 *
 * These are therefore not placeholders to be "filled in later" -- they are the
 * correct behaviour for a driver that reports no hardware-scheduling support,
 * and they must stay correct even after Stage 5.  dxgkrnl only calls them once
 * the adapter has opted in, which happens through the driver's own INF
 * (no KMD_HwSchSupportState value is written) and DXGK_DRIVERCAPS, neither of
 * which claims it.  Entering one of these is therefore itself a defect signal.
 */

#include "AppleAgxWddm.h"

#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_2)

/* ---------------------------------------------------------------------------
 * Hardware contexts and hardware queues.
 *
 * STATUS_NOT_SUPPORTED, not STATUS_NOT_IMPLEMENTED: the distinction dxgkrnl
 * draws is between "this adapter cannot do it" (fall back, do not retry) and
 * "the driver is incomplete" (which is reported to the user as a driver
 * fault).  This adapter cannot do it.
 *
 * The Create paths deliberately leave the caller's out-handle alone rather
 * than writing NULL over it: on a failure return dxgkrnl owns that field, and
 * a driver that both fails and writes output invites a destroy of something
 * that was never created.
 * ------------------------------------------------------------------------- */

_Use_decl_annotations_
NTSTATUS AgxwCreateHwContext(
    CONST HANDLE hDevice,
    DXGKARG_CREATEHWCONTEXT *Args)
{
    UNREFERENCED_PARAMETER(hDevice);
    UNREFERENCED_PARAMETER(Args);
    return STATUS_NOT_SUPPORTED;
}

/* Destroy of an object that was never created. Succeeding here would tell
 * dxgkrnl a teardown completed; failing is the accurate report, and there is
 * no state to release either way. */
_Use_decl_annotations_
NTSTATUS AgxwDestroyHwContext(CONST HANDLE hHwContext)
{
    UNREFERENCED_PARAMETER(hHwContext);
    return STATUS_NOT_SUPPORTED;
}

_Use_decl_annotations_
NTSTATUS AgxwCreateHwQueue(
    CONST HANDLE hHwContext,
    DXGKARG_CREATEHWQUEUE *Args)
{
    UNREFERENCED_PARAMETER(hHwContext);
    UNREFERENCED_PARAMETER(Args);
    return STATUS_NOT_SUPPORTED;
}

_Use_decl_annotations_
NTSTATUS AgxwDestroyHwQueue(CONST HANDLE hHwQueue)
{
    UNREFERENCED_PARAMETER(hHwQueue);
    return STATUS_NOT_SUPPORTED;
}

/* The one entry point here that could corrupt state rather than merely fail.
 * A hardware-queue submission carries a progress fence the OS expects the GPU
 * to signal; there is no queue to submit to, so the fence would never move and
 * every dependent wait would hang. Refuse before touching anything. */
_Use_decl_annotations_
NTSTATUS AgxwSubmitCommandToHwQueue(
    CONST HANDLE hAdapter,
    CONST DXGKARG_SUBMITCOMMANDTOHWQUEUE *Args)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(Args);
    return STATUS_NOT_SUPPORTED;
}

/* Instructs an engine to preempt to a named pair of hardware contexts. With no
 * hardware contexts there is nothing to switch between; the packet scheduler
 * this driver does implement owns engine occupancy instead. */
_Use_decl_annotations_
NTSTATUS AgxwSwitchToHwContextList(
    CONST HANDLE hAdapter,
    CONST DXGKARG_SWITCHTOHWCONTEXTLIST *Args)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(Args);
    return STATUS_NOT_SUPPORTED;
}

/* The hardware-scheduling analogue of DxgkDdiResetEngine, which this driver
 * does register.  Reporting support here would be the same lie
 * DXGK_DRIVERCAPS::SupportPerEngineTDR already refuses to tell: a per-engine
 * reset that does not reset the engine costs a whole-adapter recovery the
 * first time a job hangs, because the OS believes the narrower reset worked.
 * See AppleAgxWddmCaps.c. */
_Use_decl_annotations_
NTSTATUS AgxwResetHwEngine(
    CONST HANDLE hAdapter,
    DXGKARG_RESETHWENGINE *Args)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(Args);
    return STATUS_NOT_SUPPORTED;
}

/* ---------------------------------------------------------------------------
 * Periodic frame notifications.
 *
 * Delegated to AppleAgxWddmDisplay.c, which phase-locks high-resolution
 * one-shot timers to DCP's hardware VBlank timestamps (DisplayVsyncLastHwQpc)
 * and delivers DXGK_INTERRUPT_PERIODIC_MONITORED_FENCE_SIGNALED on the
 * dedicated P-core priority-24 VSync thread under the PASSIVE fast-mutex
 * synchronization boundary.
 * ------------------------------------------------------------------------- */

_Use_decl_annotations_
NTSTATUS AgxwCreatePeriodicFrameNotification(
    DXGKARG_CREATEPERIODICFRAMENOTIFICATION *Args)
{
    return AgxwDisplayCreatePeriodicFrameNotification(Args);
}

_Use_decl_annotations_
NTSTATUS AgxwDestroyPeriodicFrameNotification(
    CONST DXGKARG_DESTROYPERIODICFRAMENOTIFICATION *Args)
{
    return AgxwDisplayDestroyPeriodicFrameNotification(Args);
}

#endif /* DXGKDDI_INTERFACE_VERSION_WDDM2_2 */
