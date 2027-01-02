/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DISPLAY_GPU_INTERFACE_H
#define ASI_APPLE_DISPLAY_GPU_INTERFACE_H

/*
 * AppleDisplay <-> 3D/GPU driver contract (the interface the display side
 * exposes; the render side is a separate driver and is NOT designed here).
 *
 * STATUS: Version 1 exposes the inherited framebuffer. Version 2 is an
 * implemented, separately identified interface for mapping render-owned
 * linear surfaces into both scanout DART streams and synchronously publishing
 * one through DCP. Version 2 deliberately exposes neither a display-complete
 * fence nor VSync: SET_SURFACE command acceptance is not scanout completion.
 * Version 3 adds present completion, exact swap-id transaction retirement
 * that removes v2's panel-power-cycle requirement in the normal path, and an
 * explicit definitive-death outcome. Its ABI is implemented under its own
 * GUID. Transport-uncertain swaps remain pinned until a late exact verdict or
 * a D3 + RTKit quiesce barrier.
 * Version 3 still exposes no VSync, because this hardware has none for
 * anybody -- see the v3 commentary below.
 * Nothing in
 * this header invents DCP protocol constants: v2 semantics are pinned to
 * the already host-tested codecs in drivers/AppleDcp (iboot ep 0x23 swap
 * interface, AppleDcpIbootCore.h) and to the Asahi-documented DART
 * topology (disp0_dart stream 0, DVA window base 0x100_0000_0000 size
 * 0x10_0000_0000, 42-bit DMA -- Asahi linux t602x-die0.dtsi:580-599 and
 * drivers/gpu/drm/apple/dcp.c:990; cited in docs/j414s-display-driver.md).
 *
 * TRANSPORT: standard WDDM QueryInterface plumbing.  The render KMD sends
 * IRP_MN_QUERY_INTERFACE with the appropriate GUID to the
 * AppleDisplay PDO stack (or receives it via DxgkDdiQueryInterface once
 * both adapters are dxgkrnl-managed).  The returned struct is refcounted
 * through the standard INTERFACE header.
 *
 * WINDOWS-LEVEL MODEL (context for the render side): AppleDisplay is a
 * display-only adapter; the render driver is expected to come up as a
 * render-only adapter.  Windows itself composes the two through
 * cross-adapter resources (the hybrid-graphics path).  This private
 * interface exists for what dxgkrnl does NOT broker on this platform:
 * scanout placement and DART mapping of render-owned pages. A later interface
 * version, under another GUID, is required for interrupt-backed completion.
 */

#include <stdint.h>

/* {B5E8A7C4-3D41-4A08-9C56-7E014414D15F} -- unique to this project. */
/* DEFINE_GUID(GUID_APPLE_DISPLAY_GPU_INTERFACE,
 *     0xb5e8a7c4, 0x3d41, 0x4a08,
 *     0x9c, 0x56, 0x7e, 0x01, 0x44, 0x14, 0xd1, 0x5f); */
#define APPLE_DISPLAY_GPU_INTERFACE_V1_GUID_INITIALIZER                 \
    {0xb5e8a7c4, 0x3d41, 0x4a08,                                      \
     {0x9c, 0x56, 0x7e, 0x01, 0x44, 0x14, 0xd1, 0x5f}}

/* {72F0F898-E20D-495D-8A4F-6A5C9F5B1651} -- v2 surface-switch ABI. */
/* DEFINE_GUID(GUID_APPLE_DISPLAY_GPU_INTERFACE_V2,
 *     0x72f0f898, 0xe20d, 0x495d,
 *     0x8a, 0x4f, 0x6a, 0x5c, 0x9f, 0x5b, 0x16, 0x51); */
#define APPLE_DISPLAY_GPU_INTERFACE_V2_GUID_INITIALIZER                 \
    {0x72f0f898, 0xe20d, 0x495d,                                      \
     {0x8a, 0x4f, 0x6a, 0x5c, 0x9f, 0x5b, 0x16, 0x51}}

/* {C1D7A25B-9F34-4E6A-B0D2-3A8E5C7419F6} -- v3 present-completion ABI. */
/* DEFINE_GUID(GUID_APPLE_DISPLAY_GPU_INTERFACE_V3,
 *     0xc1d7a25b, 0x9f34, 0x4e6a,
 *     0xb0, 0xd2, 0x3a, 0x8e, 0x5c, 0x74, 0x19, 0xf6); */
#define APPLE_DISPLAY_GPU_INTERFACE_V3_GUID_INITIALIZER                 \
    {0xc1d7a25b, 0x9f34, 0x4e6a,                                      \
     {0xb0, 0xd2, 0x3a, 0x8e, 0x5c, 0x74, 0x19, 0xf6}}

#define APPLE_DISPLAY_GPU_INTERFACE_VERSION_1 1u /* implemented: inherited fb */
#define APPLE_DISPLAY_GPU_INTERFACE_VERSION_2 2u /* implemented: new GUID */
#define APPLE_DISPLAY_GPU_INTERFACE_VERSION_3 3u /* present completion */

/* Pixel formats the scanout path accepts.  Values are LOCAL to this
 * interface (they are not DCP wire values; the display side translates to
 * ASI_DCP_FMT_* from AppleDcpIbootCore.h when it talks to DCP). */
enum apple_display_scanout_format {
    APPLE_DISPLAY_FMT_BGRA8888 = 1, /* the only rung-(a) format (proven live) */
    APPLE_DISPLAY_FMT_X2R10G10B10 = 2, /* J416s v3: L10R, red in bits 20..29 */
};

/* ---- Capabilities (v1) ---- */

struct apple_display_scanout_caps {
    uint32_t version;      /* highest interface version the display side implements */
    uint32_t width;        /* current scanout width in pixels */
    uint32_t height;       /* current scanout height */
    uint32_t stride;       /* current scanout stride in bytes */
    uint32_t format;       /* enum apple_display_scanout_format */
    /*
     * v1 truth: the scanout surface is FIXED -- one buffer, the inherited
     * framebuffer; no flips, no second buffer, stride == width*4.  A
     * render driver may treat the region below as a cross-adapter
     * scan-out target it can DMA/CPU-write into; tearing is unmitigated
     * (there is no vsync feedback in v1).
     */
    uint64_t scanout_physical;  /* PA of the inherited framebuffer */
    uint64_t scanout_size;      /* stride * height */
    /* Legacy reserved tail. All fields remain zero in v1 responses. V2 has
     * a separate GUID and capability structure; consumers must not infer
     * surface switching from this layout. */
    uint32_t max_layers;
    uint32_t supports_flip;
    uint64_t dva_window_base;
    uint64_t dva_window_size;
};

/* ---- Scanout surface interface (v2) ---- */

typedef void *APPLE_DISPLAY_SCANOUT_HANDLE;

/*
 * v2 allocation contract:
 *
 * 1. The RENDER driver owns surface memory (its segments, its residency).
 *    Scanout surfaces must be linear, stride = width*4 (only proven
 *    stride; other strides need DCP validation on hardware first), base
 *    and size aligned to the Apple DART's 16-KiB page size.
 *    Compressed/tiled scanout (AGX compression) is
 *    explicitly out of contract until someone proves DCP accepts it from a
 *    non-Apple producer.
 * 2. MapScanout receives PHYSICAL BYTE ADDRESSES, one per 16-KiB Apple DART
 *    page. They are not Windows 4-KiB PFNs. The render driver retains every
 *    backing page until UnmapScanout succeeds. The display driver maps the
 *    exact same DVA in DCP-DART stream 5 and DISP0-DART stream 0.
 * 3. PresentScanout synchronously submits DCP SET_SURFACE. A NULL handle
 *    restores the inherited framebuffer. Success means only that DCP accepted
 *    the command; it is not a WDDM fence completion or VSync indication.
 * 4. An active surface cannot be unmapped. Restore the inherited surface
 *    first. Because v2 has no display-complete signal, restore alone also
 *    cannot prove the old surface is retired: UnmapScanout remains busy until
 *    a successful adapter D3 panel-power-off + RTKit quiesce barrier. Failed
 *    DART invalidation retains the handle and page ownership requirement so
 *    the caller can retry safely.
 * 5. MapScanout can return STATUS_DEVICE_BUSY with a non-NULL handle when a
 *    failed map could not be rolled back safely. The surface is not
 *    presentable; retain its pages and call UnmapScanout until it succeeds.
 * 6. Every interface method is synchronous and must be called at
 *    PASSIVE_LEVEL. Methods serialize against display stop/restart; once the
 *    adapter is offline they return STATUS_DEVICE_NOT_READY rather than
 *    exposing a framebuffer mapping during teardown.
 * 7. A private surface must be restored to inherited scanout before a
 *    deliberate reset. Bugcheck-time callbacks cannot issue polling DCP
 *    commands, so AppleDisplay advertises SystemDisplayWrite only while the
 *    inherited surface is already active.
 */

struct apple_display_gpu_interface_v1 {
    /* Standard INTERFACE header fields (Size, Version, Context,
     * InterfaceReference, InterfaceDereference) precede these in the
     * kernel struct; omitted here so the header stays host-parsable. */
    void *context;

    /* v1 */
    int32_t (*query_scanout_caps)(void *context,
                                  struct apple_display_scanout_caps *out_caps);
};

struct apple_display_scanout_caps_v2 {
    uint32_t version;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t format;
    uint32_t dart_page_size;
    uint32_t supports_surface_switch;
    uint32_t supports_present_completion;
    uint32_t supports_vsync;
    uint32_t requires_quiesce_for_retirement;
    uint64_t dva_window_base;
    uint64_t dva_window_size;
};

/* Host-parsable representation; the kernel structure below additionally has
 * the standard INTERFACE header as its first member. */
struct apple_display_gpu_interface_v2 {
    void *context;
    int32_t (*query_scanout_caps)(
        void *context, struct apple_display_scanout_caps_v2 *out_caps);
    int32_t (*map_scanout)(void *context,
                           const uint64_t *physical_page_addresses,
                           uint32_t page_count, uint32_t width,
                           uint32_t height, uint32_t stride, uint32_t format,
                           APPLE_DISPLAY_SCANOUT_HANDLE *out_handle,
                           uint64_t *out_dva);
    int32_t (*present_scanout)(void *context,
                               APPLE_DISPLAY_SCANOUT_HANDLE handle);
    int32_t (*unmap_scanout)(void *context,
                             APPLE_DISPLAY_SCANOUT_HANDLE handle);
};

/* J813/H17G v3 implementation (0.8.7):
 * - The caller owns stable, full-panel BGRA pages and the GPU lease. Finish
 *   all GPU writers and transfer that lease before Present; do not resume
 *   GPU access until QuerySurfaceRetired. Release all GPU references before
 *   Unmap/free. This ABI proves display retirement only; it has no GPU fence
 *   or cache-policy field and cannot validate those allocation obligations.
 * - J813 maps DISP0 SID0 only, one 32-MiB L2 window per surface, using exact
 *   16-KiB physical page snapshots and range invalidation. Its H17G surface
 *   uses the full DVA directly; the older stream5 pairing is not applicable.
 * - D590 is one exact transaction event. supports_vsync and physical flip
 *   timestamp are zero. Unknown/aborted/crashed ownership stays retained.
 * - One v3 consumer may own this session. It must quiesce competing DOD
 *   consumers before acquisition; the owner additionally excludes its own
 *   flip, power and brightness swaps while external maps remain. The current
 *   separate AURA8180/AURA8170 registration is NOT a unified WDDM adapter.
 */

/* ---- Version 3: present completion ---- */

/*
 * WHAT V3 ADDS, AND WHY EACH PIECE EXISTS
 *
 * v2 can put a render-owned surface on the panel. It cannot say what happened
 * next, which costs three things:
 *
 *   1. Retirement. v2 can only prove a surface is off-screen by
 *      power-cycling the panel (adapter D3 + RTKit quiesce). That makes
 *      double buffering impossible -- you cannot flip A/B/A/B if releasing A
 *      costs a panel power cycle. FIXING THIS IS THE POINT OF V3.
 *   2. Correlation. A completion that does not name the swap it completes
 *      cannot retire a specific buffer.
 *   3. Death. A swap that will never complete is indistinguishable from one
 *      that has not completed yet. On Windows that stalls the present queue
 *      and then TDRs.
 *
 * V3 DELIBERATELY DOES NOT ADD any periodic signal, vblank, or scanline
 * position. Not because they are hard, but because THEY DO NOT EXIST on this
 * hardware. The T6020 DCP node carries no interrupt line at all (Asahi linux
 * arch/arm64/boot/dts/apple/t602x-die0.dtsi, `dcp@389c00000`: `mboxes` only),
 * Asahi's DRM driver registers no enable_vblank and never calls
 * drm_vblank_init (drivers/gpu/drm/apple/apple_drv.c:213-223), and the one
 * signal that exists -- dcpep callback D589 swap_complete_ap_gated
 * (drivers/gpu/drm/apple/iomfb_v13_3.c:96) -- is one-shot per submitted swap.
 * No swap in flight means no callback, ever; Asahi fake a vblank on a 5 ms
 * workqueue precisely because of that (dcp.c:213-220). A periodic report can
 * only be manufactured, and that is the display side's problem, not something
 * to launder through this interface. See docs/j414s-display-driver.md SS4.
 *
 * COMPLETION IS AN ORDERING SIGNAL, NOT A TIMING SIGNAL. The timestamp below
 * is advisory and carries roughly 0.5-2.5 ms of slack against an 8.33 ms
 * frame -- Asahi measured the floor at "around 2.3 ms" and compensate with a
 * heuristic (drivers/gpu/drm/apple/dcp.c:91-129). Do not schedule on it.
 */

/* Where present completion comes from, if anywhere. Reported rather than
 * assumed: the display driver reaches the panel by two routes and only one of
 * them can complete. */
enum apple_display_completion_source {
    /* No completion at all. The iboot (endpoint 0x23) fallback path, or DCP
     * takeover disabled. Behaves exactly like v2. */
    APPLE_DISPLAY_COMPLETION_NONE = 0,
    /* dcpep endpoint 0x37 callback D589 swap_complete_ap_gated, delivered by
     * an AIC-backed mailbox interrupt. */
    APPLE_DISPLAY_COMPLETION_DCPEP_D589 = 1,
    /*
     * The same D589 callback, observed by the bounded polling pump instead of
     * an interrupt.  The message is identical and so is the retirement it
     * proves -- only the delivery differs, and the pump has a hard deadline,
     * so a firmware that stops completing degrades to a timeout rather than a
     * hang.  This exists because no AIC line has ever been observed to fire in
     * any Windows driver on this machine, and waiting for that to be solved
     * would gate the entire flip path on an unrelated interrupt-controller
     * problem.
     *
     * ONLY report this after a completion has actually been observed.  It is a
     * measurement, never an assumption: a caps reply that promises exact
     * retirement without a delivered completion is what strands a SetAddress
     * generation until VIDEO_TDR_FAILURE.
     */
    APPLE_DISPLAY_COMPLETION_DCPEP_POLLED = 2,
    /*
     * The iboot endpoint's synchronous SET_SURFACE acknowledgement.
     *
     * Not a weaker substitute for D589 -- for retirement purposes it is the
     * same fact from a transport that actually delivers it. SET_SURFACE is an
     * EPIC command and afk_epic_command blocks until a matching CAT_REPLY
     * arrives (m1n1 src/afk.c:533-570), so the call returns only once DCP has
     * processed the surface change. Retirement still lags one swap, because a
     * processed command is not a latched scanout address.
     *
     * This is the only completion source available until the IOMFB AP client
     * exists: dcpep delivers swap_complete to the session first_client_open
     * creates, and we never create one.
     */
    APPLE_DISPLAY_COMPLETION_IBOOT_SYNC = 3,
    /* J813 H17G validated D590, serviced by its sole polling owner.
     * No periodic VSync and no physical flip timestamp are promised. */
    APPLE_DISPLAY_COMPLETION_H17G_D590_POLLED = 4,
    /* J813 H17G validated D590, driven by DCP mailbox IRQ (AIC 779 -> GSIV 779)
     * through a lockless DIRQL SPSC ring with a low-rate safety watchdog. */
    APPLE_DISPLAY_COMPLETION_H17G_D590_IRQ = 5,
    /* J516c / firmware 27.2 validated D594, serviced by its sole polling owner.
     * No periodic VSync and no physical flip timestamp are promised. */
    APPLE_DISPLAY_COMPLETION_V27_D594_POLLED = 6,
    /* J516c / firmware 27.2 validated D594, driven by DCP mailbox IRQ
     * (AIC3 1032 -> GSIV 993) through a lockless DIRQL SPSC ring. */
    APPLE_DISPLAY_COMPLETION_V27_D594_IRQ = 7,
};

/* How the display side proves a surface is no longer being scanned out. */
enum apple_display_retirement_model {
    /* v2 behaviour: UnmapScanout stays busy until an adapter power-off plus
     * RTKit quiesce barrier. Correct, and unusable for double buffering. */
    APPLE_DISPLAY_RETIREMENT_QUIESCE_BARRIER = 0,
    /*
     * A surface is retired only when the exact swap transaction which named
     * it as `old` completes.
     *
     * This is Asahi's rule. They keep a displaced framebuffer alive "until
     * after we get a swap complete for the swap unbinding it", because losing
     * that race means "the display gets IOVA faults and the DCP crashes"
     * (drivers/gpu/drm/apple/iomfb_template.c:1335-1354), and release it once
     * the tagged swap id stops matching the last completed one
     * (iomfb_template.c:741-751, :1148-1158).
     *
     * The display side retains a tombstone `{swap_id,new,old,state}`.  A D589
     * lookup must match that exact transaction; an unknown or earlier
     * completion cannot retire a later transaction's pages.  DCP ids may be
     * reused only after a definitive terminal verdict has removed ambiguity.
     *
     * An ABANDONED swap retires NOTHING: nothing reached the panel, so
     * nothing was displaced.
     */
    APPLE_DISPLAY_RETIREMENT_COMPLETION_GENERATION = 1,
    /* Preferred name for value 1.  The old enumerator remains ABI source
     * compatible; completion_generation in callbacks is diagnostic only. */
    APPLE_DISPLAY_RETIREMENT_EXACT_SWAP = 1,
};

enum apple_display_completion_status {
    APPLE_DISPLAY_PRESENT_COMPLETED = 0,
    /* Firmware gave a definitive D592 or A408 Ret!=0 verdict, or a physical
     * D3 + RTKit quiesce barrier resolved an uncertain transaction. */
    APPLE_DISPLAY_PRESENT_ABANDONED = 1,
};

/* Why a swap died. Distinct values because recovery differs: ABORTED and
 * REJECTED are firmware verdicts on that swap, DISPLAY_LOST clears at the
 * next modeset, DEADLINE means the display driver gave up while the firmware
 * may still be alive. */
enum apple_display_abandon_reason {
    /* dcpep callback D592 abort_swap_ap_gated named this swap outright
     * (m1n1 proxyclient/m1n1/fw/dcp/ipc.py:863; Asahi
     * drivers/gpu/drm/apple/iomfb_template.c:1057-1061). Unlike D589 this
     * callback's layout has no m1n1/Asahi conflict. */
    APPLE_DISPLAY_ABANDON_ABORTED = 0,
    /* A408 swap_submit_dcp returned non-zero: "we'll never get a swap
     * complete event" (Asahi iomfb_template.c:1133-1143). */
    APPLE_DISPLAY_ABANDON_REJECTED = 1,
    /* The display went away. "after unplug swap will not complete until the
     * next set_digital_out_mode" (Asahi iomfb_template.c:1034-1039). */
    APPLE_DISPLAY_ABANDON_DISPLAY_LOST = 2,
    /* Bounded wait elapsed with no verdict from firmware. */
    APPLE_DISPLAY_ABANDON_DEADLINE = 3,
};

struct apple_display_scanout_caps_v3 {
    uint32_t version;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t format;
    uint32_t dart_page_size;
    uint32_t supports_surface_switch;
    uint32_t completion_source;  /* enum apple_display_completion_source */
    uint32_t retirement_model;   /* enum apple_display_retirement_model */
    /* Still zero, and still honest: there is no VSync on this hardware for
     * anybody. Kept in the layout so nobody has to ask again. */
    uint32_t supports_vsync;
    /*
     * Highest IRQL at which the completion callback may run, as a KIRQL
     * value. The display side reports what it will actually do; the CONTRACT
     * is stricter -- see register_present_completion. This reads
     * PASSIVE_LEVEL while the completion path is polled and becomes
     * DISPATCH_LEVEL once the DCP mailbox interrupt is connected, WITHOUT an
     * interface version change, which is why callers must be written for
     * DISPATCH_LEVEL from the start.
     */
    uint32_t completion_max_irql;
    uint32_t max_outstanding_presents; /* at least 1 */
    /* Nominal frame period of the current mode in nanoseconds (16 666 667 at
     * fixed 60 Hz, 8 333 333 at native 120 Hz). Informational: the mode's
     * period, NOT a promise that completions arrive at that rate. */
    uint64_t frame_period_ns;
    uint64_t dva_window_base;
    uint64_t dva_window_size;
};

/* A present completion. Delivered once per swap that reached a terminal
 * outcome -- never twice, never for a swap the caller did not submit. */
struct apple_display_present_completion {
    uint32_t swap_id;  /* the value present_scanout returned */
    uint32_t status;   /* enum apple_display_completion_status */
    uint32_t reason;   /* enum apple_display_abandon_reason, if ABANDONED */
    uint32_t reserved;
    /*
     * ADVISORY estimate of when the pixels reached the panel, on the
     * KeQueryPerformanceCounter timebase. Carries Asahi's slack compensation
     * (dcp.c:106-129) and still ~0.5-2.5 ms of residual uncertainty. For
     * diagnostics and a display-side phase model. Not a fence timestamp; must
     * not drive scheduling. Zero if unavailable.
     */
    uint64_t flip_timestamp_qpc;
    /*
     * Monotonic count of exact completions observed by the display side.
     * Diagnostic ordering only: it never authorizes page release. Use
     * query_surface_retired or the transaction-correlated callback.
     */
    uint64_t completion_generation;
};

/*
 * v3 contract additions on top of v2's rules 1, 2, 5, 6 and 7, which all
 * still apply unchanged:
 *
 * A. RETIREMENT. When caps.retirement_model is EXACT_SWAP (numeric value 1),
 *    UnmapScanout succeeds as soon as the surface is retired -- no panel
 *    power cycle, no adapter D3. That is what makes A/B double buffering
 *    possible. The render driver must still retain every backing page until
 *    UnmapScanout returns success. When the model is QUIESCE_BARRIER the v2
 *    rule applies verbatim; check the cap, do not assume.
 *
 * B. CORRELATION. present_scanout writes the A407 swap_id before entering
 *    A408, so a reentrant D589 can already be correlated. If A408 transport or
 *    response parsing is uncertain, the call may fail with a nonzero
 *    out_swap_id: retain both surfaces until a late callback or quiesce.
 *
 * C. CALLBACK IRQL AND REENTRANCY -- read before writing the handler:
 *      - Write the callback for DISPATCH_LEVEL. Non-paged code, non-paged
 *        data, no blocking, no waits.
 *      - It MUST NOT call any method of this interface, including
 *        UnmapScanout. It may signal a DPC or a dispatcher object.
 *      - It MAY be invoked reentrantly on the caller's own thread from inside
 *        present_scanout: while the path is polled, a completion for swap N-1
 *        is drained on the thread submitting swap N. Do not take a lock in
 *        the callback that the presenting thread already holds.
 *      - Completions are delivered in generation order.
 *      - Registration replaces any previous callback. Unregister by passing
 *        NULL; unregistration is synchronous and, on return, no callback is
 *        running or will run.
 *
 * D. DEATH. D592 and a syntactically valid A408 Ret!=0 are definitive.
 *    Timeout, transport failure, and response-parse failure are UNCERTAIN,
 *    close further presents, retain both surfaces, and are resolved only by a
 *    late exact verdict or D3 + RTKit quiesce.  DEADLINE is reported as a
 *    terminal callback only after that physical barrier.
 *
 * E. NO COMPLETION SOURCE. When caps.completion_source is NONE, registration
 *    succeeds but nothing is ever delivered, present_scanout still returns a
 *    swap_id for symmetry, and retirement follows QUIESCE_BARRIER. Read the
 *    caps and choose single buffering.
 */

typedef void (*APPLE_DISPLAY_PRESENT_COMPLETION_CALLBACK)(
    void *CallbackContext,
    const struct apple_display_present_completion *Completion);

struct apple_display_gpu_interface_v3 {
    void *context;
    int32_t (*query_scanout_caps)(
        void *context, struct apple_display_scanout_caps_v3 *out_caps);
    int32_t (*map_scanout)(void *context,
                           const uint64_t *physical_page_addresses,
                           uint32_t page_count, uint32_t width,
                           uint32_t height, uint32_t stride, uint32_t format,
                           APPLE_DISPLAY_SCANOUT_HANDLE *out_handle,
                           uint64_t *out_dva);
    /* As v2's present_scanout, plus the swap id the completion will carry. A
     * NULL handle restores the inherited framebuffer and is itself a present:
     * it produces a swap_id and a completion. */
    int32_t (*present_scanout)(void *context,
                               APPLE_DISPLAY_SCANOUT_HANDLE handle,
                               uint32_t *out_swap_id);
    int32_t (*unmap_scanout)(void *context,
                             APPLE_DISPLAY_SCANOUT_HANDLE handle);
    int32_t (*register_present_completion)(
        void *context, APPLE_DISPLAY_PRESENT_COMPLETION_CALLBACK callback,
        void *callback_context);
    /* Poll form of the same fact, for a caller that would rather not hold a
     * callback. Sets *out_retired non-zero when the surface is provably off
     * the panel. An unknown handle is reported not retired: "unknown" must
     * never read as "safe to unmap". */
    int32_t (*query_surface_retired)(void *context,
                                     APPLE_DISPLAY_SCANOUT_HANDLE handle,
                                     uint32_t *out_retired);
};

#ifdef _KERNEL_MODE
/* Actual v1 kernel interface returned by DxgkDdiQueryInterface.  INTERFACE
 * must be first for IRP_MN_QUERY_INTERFACE compatibility.  V2 methods are
 * intentionally absent: extending this structure under the same GUID would
 * violate the Windows interface versioning rules. */
typedef NTSTATUS (*PAPPLE_DISPLAY_QUERY_SCANOUT_CAPS)(
    PVOID Context, struct apple_display_scanout_caps *OutCaps);

typedef struct _APPLE_DISPLAY_GPU_KERNEL_INTERFACE_V1 {
    INTERFACE InterfaceHeader;
    PAPPLE_DISPLAY_QUERY_SCANOUT_CAPS QueryScanoutCaps;
} APPLE_DISPLAY_GPU_KERNEL_INTERFACE_V1,
  *PAPPLE_DISPLAY_GPU_KERNEL_INTERFACE_V1;

typedef NTSTATUS (*PAPPLE_DISPLAY_QUERY_SCANOUT_CAPS_V2)(
    PVOID Context, struct apple_display_scanout_caps_v2 *OutCaps);
typedef NTSTATUS (*PAPPLE_DISPLAY_MAP_SCANOUT)(
    PVOID Context, const uint64_t *PhysicalPageAddresses,
    uint32_t PageCount, uint32_t Width, uint32_t Height,
    uint32_t Stride, uint32_t Format,
    APPLE_DISPLAY_SCANOUT_HANDLE *OutHandle, uint64_t *OutDva);
typedef NTSTATUS (*PAPPLE_DISPLAY_PRESENT_SCANOUT)(
    PVOID Context, APPLE_DISPLAY_SCANOUT_HANDLE Handle);
typedef NTSTATUS (*PAPPLE_DISPLAY_UNMAP_SCANOUT)(
    PVOID Context, APPLE_DISPLAY_SCANOUT_HANDLE Handle);

typedef struct _APPLE_DISPLAY_GPU_KERNEL_INTERFACE_V2 {
    INTERFACE InterfaceHeader;
    PAPPLE_DISPLAY_QUERY_SCANOUT_CAPS_V2 QueryScanoutCaps;
    PAPPLE_DISPLAY_MAP_SCANOUT MapScanout;
    PAPPLE_DISPLAY_PRESENT_SCANOUT PresentScanout;
    PAPPLE_DISPLAY_UNMAP_SCANOUT UnmapScanout;
} APPLE_DISPLAY_GPU_KERNEL_INTERFACE_V2,
  *PAPPLE_DISPLAY_GPU_KERNEL_INTERFACE_V2;

typedef NTSTATUS (*PAPPLE_DISPLAY_QUERY_SCANOUT_CAPS_V3)(
    PVOID Context, struct apple_display_scanout_caps_v3 *OutCaps);
typedef NTSTATUS (*PAPPLE_DISPLAY_PRESENT_SCANOUT_V3)(
    PVOID Context, APPLE_DISPLAY_SCANOUT_HANDLE Handle, uint32_t *OutSwapId);
typedef NTSTATUS (*PAPPLE_DISPLAY_REGISTER_PRESENT_COMPLETION)(
    PVOID Context, APPLE_DISPLAY_PRESENT_COMPLETION_CALLBACK Callback,
    PVOID CallbackContext);
typedef NTSTATUS (*PAPPLE_DISPLAY_QUERY_SURFACE_RETIRED)(
    PVOID Context, APPLE_DISPLAY_SCANOUT_HANDLE Handle, uint32_t *OutRetired);

typedef struct _APPLE_DISPLAY_GPU_KERNEL_INTERFACE_V3 {
    INTERFACE InterfaceHeader;
    PAPPLE_DISPLAY_QUERY_SCANOUT_CAPS_V3 QueryScanoutCaps;
    PAPPLE_DISPLAY_MAP_SCANOUT MapScanout;
    PAPPLE_DISPLAY_PRESENT_SCANOUT_V3 PresentScanout;
    PAPPLE_DISPLAY_UNMAP_SCANOUT UnmapScanout;
    PAPPLE_DISPLAY_REGISTER_PRESENT_COMPLETION RegisterPresentCompletion;
    PAPPLE_DISPLAY_QUERY_SURFACE_RETIRED QuerySurfaceRetired;
} APPLE_DISPLAY_GPU_KERNEL_INTERFACE_V3,
  *PAPPLE_DISPLAY_GPU_KERNEL_INTERFACE_V3;
#endif

#endif
