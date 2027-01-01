/* SPDX-License-Identifier: MIT */
/*
 * AppleAgxWddm -- DxgkDdiQueryAdapterInfo.
 *
 * This file is where the driver tells dxgkrnl what kind of GPU it is, and it
 * is where CONTRACT.md SS4 stops being a document and becomes a number. Every
 * value below has a citation, either into the pinned WDK or into the AGX
 * hardware description.
 *
 * PROOF LEVEL: compiles against the pinned WDK; never executed.
 */

#include "AppleAgxWddm.h"
#include "agxw_agx3_boot.h"
#include "agxw_scheduler_notification.h"

static uint32_t AgxwDiagRead32(_In_ volatile LONG *Value)
{
    return (uint32_t)InterlockedCompareExchange(Value, 0, 0);
}

_Static_assert(sizeof(DXGK_64_BIT_ONLY_CAPS) == sizeof(UINT32),
               "pinned WDK 64-bit-only caps ABI drift");
_Static_assert(sizeof(DXGK_DISPLAY_DRIVERCAPS_EXTENSION) == sizeof(UINT32),
               "pinned WDDM 2.0 display caps extension ABI drift");

/* GetPhysicalAdapterCapsSizeFromInterfaceVersion excludes the C structure's
 * trailing alignment padding.  On ARM64 the fields through Flags occupy 20
 * bytes although sizeof(DXGK_PHYSICALADAPTERCAPS) is larger.  The live 26200
 * WDDM-2.0 query supplied that exact 20-byte wire prefix.
 *
 * WDDM 2.1 appends VPRPagingNode, so a 2.1 OS sends 24 bytes instead.  This
 * stays the MINIMUM the handler will accept rather than becoming 24: the extra
 * field is only meaningful to a driver that reports
 * DXGK_PHYSICALADAPTERFLAGS::VPRPagingContextRequired, which this one does
 * not, and the handler zero-fills exactly OutputDataSize -- so a shorter
 * buffer is served correctly and a longer one leaves VPRPagingNode at 0,
 * naming the single execution node this part has. */
#define AGXW_PHYSICAL_ADAPTER_CAPS_WDDM20_BYTES                         \
    ((ULONG)(FIELD_OFFSET(DXGK_PHYSICALADAPTERCAPS, Flags) +            \
             sizeof(DXGK_PHYSICALADAPTERFLAGS)))
_Static_assert(AGXW_PHYSICAL_ADAPTER_CAPS_WDDM20_BYTES == 20u,
               "WDDM 2.0 physical-adapter caps wire ABI drift");

/* Performance QAI values 24-27 were added after the WDDM 2.0 interface this
 * driver deliberately compiles against, so the pinned WDK hides their kernel
 * output types behind a newer DXGKDDI_INTERFACE_VERSION. Windows 26200 still
 * sends the interval queries to a WDDM 2.0 render adapter during admission.
 * Keep the stable wire prefixes local instead of raising the callback-table
 * version merely to name later telemetry structures. */
struct agxw_node_perfdata_wire {
    ULONGLONG Frequency;
    ULONGLONG MaxFrequency;
    ULONGLONG MaxFrequencyOC;
    ULONG Voltage;
    ULONG VoltageMax;
    ULONG VoltageMaxOC;
};

struct agxw_adapter_perfdata_wire {
    ULONGLONG MemoryFrequency;
    ULONGLONG MaxMemoryFrequency;
    ULONGLONG MaxMemoryFrequencyOC;
    ULONGLONG MemoryBandwidth;
    ULONGLONG PCIEBandwidth;
    ULONG FanRPM;
    ULONG Power;
    ULONG Temperature;
    UCHAR PowerStateOverride;
};

struct agxw_adapter_perfdata_caps_wire {
    ULONGLONG MaxMemoryBandwidth;
    ULONGLONG MaxPCIEBandwidth;
    ULONG MaxFanRPM;
    ULONG TemperatureMax;
    ULONG TemperatureWarning;
};

#define AGXW_QAI_NODEPERFDATA UINT32_C(24)
#define AGXW_QAI_ADAPTERPERFDATA UINT32_C(25)
#define AGXW_QAI_ADAPTERPERFDATA_CAPS UINT32_C(26)
#define AGXW_QAI_GPUVERSION UINT32_C(27)

_Static_assert(sizeof(struct agxw_node_perfdata_wire) == 40u,
               "node performance wire ABI drift");
_Static_assert(sizeof(struct agxw_adapter_perfdata_wire) == 56u,
               "adapter performance wire ABI drift");
_Static_assert(sizeof(struct agxw_adapter_perfdata_caps_wire) == 32u,
               "adapter performance caps wire ABI drift");

/* ---------------------------------------------------------------------------
 * DXGKQAITYPE_DRIVERCAPS
 * ------------------------------------------------------------------------- */

static NTSTATUS AgxwQueryDriverCaps(PAGXW_ADAPTER Adapter,
                                    const DXGKARG_QUERYADAPTERINFO *Query)
{
    DXGK_DRIVERCAPS *caps;

    if (Query->pOutputData == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Query->OutputDataSize < sizeof(DXGK_DRIVERCAPS)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    caps = (DXGK_DRIVERCAPS *)Query->pOutputData;
    /* The running OS can append fields beyond the WDDM 2.1 prefix this driver
     * compiled.  Clear the complete caller-owned output, as the working UTM
     * miniport does, so unknown/reserved tail bits cannot fail AddAdapter
     * validation. */
    RtlZeroMemory(caps, Query->OutputDataSize);

    /* AGX addresses system memory through the UAT; there is no bounce
     * requirement below any particular physical address. */
    caps->HighestAcceptableAddress.QuadPart = -1;

    /*
     * Live 0.1.18/0.1.19 A/B evidence on the target OS settles the otherwise
     * contradictory documentation: this field must report the model that
     * matches the registered callback table, not a lower "safe" one.  Zero
     * stopped admission immediately after DRIVERCAPS; 0x2000 advanced through
     * physical-adapter and 64-bit caps while the table was WDDM 2.0.
     *
     * The table is now WDDM 2.1 (AGXW_DDI_INTERFACE_VERSION 0x6003, see
     * AppleAgxWddm.h), so this has to move with it: DXGK_WDDMDEVICECAPS
     * documents WDDMVersion as "same value as DXGK_DRIVERCAPS::WDDMVersion",
     * and dxgkrnl cross-checks the model against DRIVER_INITIALIZATION_DATA::
     * Version.  Reporting 0x2000 from a 0x6003 table is the same class of
     * mismatch that produced STATUS_REVISION_MISMATCH when the two last
     * disagreed in the other direction.
     */
#if ASI_J416S_PANEL == 2
    caps->WDDMVersion = DXGKDDI_WDDMv2_5;
#else
    caps->WDDMVersion = DXGKDDI_WDDMv2_4;
#endif

    /* --- memory management: the load-bearing block --- */
    caps->MemoryManagementCaps.VirtualAddressingSupported = 1;
    caps->MemoryManagementCaps.GpuMmuSupported = 1;
    caps->MemoryManagementCaps.IoMmuSupported = 0;
    /* The standard shared primary is mapped through our aperture without an
     * alternate CPU VA.  WDDM recommends a section-backed primary for exactly
     * this shape; the display handoff resolves the actual scanout pages from
     * the allocation-owned aperture ledger rather than conflating VidMm's
     * section backing segment with the hardware aperture segment. */
    caps->MemoryManagementCaps.SectionBackedPrimary = 1;
    /* Direct-scanout DEFAULT resources are GPU/DCP-only. Standard shared/GDI
     * primaries remain CPU-visible, but WDDM must permit this explicit class
     * to reject Lock instead of manufacturing a second stale CPU domain. */
    caps->MemoryManagementCaps.NonCpuVisiblePrimary = 1;
    /* Shared resources are used by Vulkan/DXGI interop even though display
     * and render now live on this same physical adapter. */
    caps->MemoryManagementCaps.CrossAdapterResource = 1;
    caps->MemoryManagementCaps.PagingNode = AGXW_NODE_3D;

    /* This WDDM 2.0 GPUVA driver does not use dxgkrnl's single internal-VA
     * reservation.  Kernel/shared UAT carve-outs are enforced by the driver's
     * own VA validator and root-table construction; reporting that private
     * reservation here caused VidMm to validate it as an OS-owned range. */
    caps->InternalGpuVirtualAddressRangeStart = 0u;
    caps->InternalGpuVirtualAddressRangeEnd = 0u;

    /* --- engine topology: 3D/Compute (0), Video Decode (1), Video Encode (2),
     *     Copy (3), Video Processing (4) --- */
    caps->GpuEngineTopology.NbAsymetricProcessingNodes = AGXW_NODE_COUNT;

#if APPLE_DISPLAY_HARDWARE_CURSOR_ENABLED
    /* Publish the one DCP cursor format only when its transport satisfies the
     * independent legacy-pointer contract. */
    if (AppleDisplayLibraryHardwareCursorReady(&Adapter->Display)) {
        caps->MaxPointerWidth = ASI_DISP_CURSOR_MAX_WIDTH;
        caps->MaxPointerHeight = ASI_DISP_CURSOR_MAX_HEIGHT;
        caps->PointerCaps.Monochrome = 1;
        caps->PointerCaps.Color = 1;
        caps->PointerCaps.MaskedColor = 1;
    }
#endif
    /* AppleDisplay's v3 direct-session contract maps a single primary swap
     * surface alongside the dedicated hardware cursor plane across M1-M6, so
     * advertise one hardware overlay/MPO plane truthfully until a multi-layer
     * v4 scanout ABI exists. The switch adds one plane for a video;
     * MaxOverlays counts the overlays of the older interface, not planes. */
    caps->MaxOverlays = 1;
    caps->MaxOverlayPlanes = Adapter->VideoPlane.Enabled ? 2 : 1;
    caps->SupportNonVGA = TRUE; /* there is no VGA on this platform, ever */
    caps->SupportSmoothRotation = FALSE;
    /* DirectFlip means DWM's own composition surface may become scanout.
     * Reporting FALSE while FlipCaps.FlipIndependent is TRUE is
     * self-contradictory (FlipIndependent is a DirectFlip refinement: "MMIO
     * flip to redirected surfaces bypassing DWM Present"), and DXGI resolves
     * the contradiction by refusing a flip-model composition target for this
     * adapter entirely -- the decision is made from these caps via
     * D3DKMTQueryAdapterInfo, BEFORE any UMD entry point is called, which is
     * why nothing in the user-mode driver ever reported an error.  Measured
     * 0.1.355: DWM built "3 back buffers (pPrimaryDesc==NULL) + 1 separate
     * primary + SetDisplayMode" -- the legacy blt-model fullscreen shape --
     * then tore it down ~0.75x/s forever, pfnRotateResourceIdentities was
     * never called once, and dxgkrnl held the source hidden
     * (SetVidPnSourceVisibility on x1 / off x176, source_visible=0).
     * DxgkDdiSetVidPnSourceAddress already flips an arbitrary allocation to
     * DCP, which is all DirectFlip requires. */
    caps->SupportDirectFlip = TRUE;
    /* One plane, and it is DWM's own primary. Without this DWM will not offer
     * a flip-model composition target at all and every present arrives as a
     * blt. See the MPO block in AppleAgxWddmDisplay.c for the exact
     * configuration this driver accepts. */
    /* MEASURED 0.1.590 -> EXPERIMENT 0.1.591: claimed FALSE for now.
     *
     * This driver reports DXGKDDI_INTERFACE_VERSION 0x6003 (WDDM 2.1), so
     * dxgkrnl only reads DRIVER_INITIALIZATION_DATA up to the 2.1 boundary.
     * The MPO entry points it can see there are
     * DxgkDdiCheckMultiPlaneOverlaySupport (dispmprt.h:168) and
     * DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay (:144) -- and this
     * driver leaves BOTH null, registering only the ...Support2/...Overlay2
     * (2.2, :190/:193) and ...Support3/...Overlay3 (2.5+, :204/:205) variants
     * that a 2.1 dxgkrnl never reads.
     *
     * So SupportMultiPlaneOverlay = TRUE was the same kind of self-
     * contradiction this file already documents for SupportDirectFlip: the cap
     * claims MPO while every MPO handler reachable at the reported DDI version
     * is null. Measured on 0.1.590 with a live desktop: mpo_check_count 0 (the
     * 2.1 CheckMultiPlaneOverlaySupport is never called because it is null),
     * FLIP_PRESENT entry 0 and CDD_PRESENT entry 0 -- no present of ANY kind
     * reached the driver, from DWM or from a plain D3D11 flip-model app, while
     * render submission stayed healthy (397 DDI submissions, 11085 scheduler
     * DPCs) and the source was visible (on 1 / off 0).
     *
     * Claiming FALSE removes the contradiction and should make DWM fall back
     * to a present path this driver does implement. If presents start
     * arriving, the real fix is to implement the two 2.1 MPO DDIs (or uplift
     * the reported DDI version so the *2 handlers become reachable) rather
     * than to leave this FALSE. */
    /* REVERTED to TRUE in 0.1.592. Setting this FALSE in 0.1.591 was an
     * experiment to remove a suspected caps contradiction (we report DDI 2.1
     * but register only the Support2 and Support3 MPO entry points, leaving
     * the two 2.1 ones
     * null). MEASURED: it changed NOTHING -- mpo_check_count, FLIP_PRESENT
     * entry and CDD_PRESENT entry were byte-identical before and after, so the
     * cap was not the gate. It also correlated with instability (a 0xC8
     * IRQL_UNEXPECTED_VALUE and a boot that never reached ssh), where 0.1.590
     * booted reliably. An unjustified change that buys nothing does not stay. */
    caps->SupportMultiPlaneOverlay = TRUE;
    /* The DCP request runs on the PASSIVE flip worker and completes at the
     * panel latch, so it is VSync-only -- not an MMIO-immediate MPO engine.
     * Keep MaxQueuedMultiPlaneOverlayFlipVSync = 1 to match AppleDisplay v3's
     * max_outstanding_presents == 1 and strict-FIFO VSync slot retirement.
     *
     * CursorScaledWithMultiPlaneOverlayPlane0 stays FALSE: no hardware cursor
     * scaling with the plane.  HybridAcpiChainingRequired stays FALSE for the
     * same reason HybridDiscrete/HybridIntegrated do -- there is one adapter. */
    caps->SupportMultiPlaneOverlayImmediateFlip = FALSE;
    caps->MaxQueuedMultiPlaneOverlayFlipVSync = 1;

    /* DXGK_PRESENTATIONCAPS dimensions are 2^(shift + 11).  Leaving this
     * structure zero advertised a 2048x2048 ceiling, smaller than the native
     * 3024x1964 panel, and let DWM size its primary around that false limit.
     * Four-byte pitch alignment is the documented minimum.  The internal GDI
     * Present path implements CDD's bounded shadow-to-primary BLT/ColorFill
     * contract.  It deliberately rejects source==destination operations, so
     * publish that limitation with the CDD/DWM interop capability. */
    caps->PresentationCaps.AlignmentShift = 2;
    caps->PresentationCaps.MaxTextureWidthShift = 1;
    caps->PresentationCaps.MaxTextureHeightShift = 1;
    /* NoScreenToScreenBlt says "this driver cannot blt primary->primary".
     * That is true of the internal GDI path, but DXGI reads it as a statement
     * about the blt PRESENT path as a whole.  DXGI already declines flip-model
     * for this adapter (measured 0.1.377: DWM's swapchain comes back
     * bind=0xa8 with pPrimaryDesc on the primary only -- the blt-model shape),
     * so advertising "no blt" on top of that leaves the compositor with no
     * present path at all, which is exactly what the counters show:
     * Present=0, Blt=0, Rotate=0 while DWM rebuilds the swapchain forever.
     * The offscreen->primary blt a present actually needs is not
     * screen-to-screen, and AgxwExecuteCddPresent services it. */
    caps->PresentationCaps.NoScreenToScreenBlt = 0;
    caps->PresentationCaps.DriverSupportsCddDwmInterop = 1;
    /* AGX user UAT leaves use Asahi's non-snooping AttrIndex-2 memory class.
     * The CPU and GPU share physical pages, but not a coherent cache domain.
     * Advertising coherent aperture memory lets VidMm legitimately omit the
     * cache ownership transition requested by D3DKMTInvalidateCache. */
    caps->PresentationCaps.NoCacheCoherentApertureMemory = 1;

    /*
     * dxgkrnl 26200 requires bit 1 of FlipCaps for every WDDM >= 2.0
     * render core unless the adapter is MCDM.  This is the MMIO-vsync
     * scheduling contract used by Microsoft's render-only sample and the
     * working UTM/Neptune miniport; it does not claim a scanout source,
     * DirectFlip, or a VidPN topology.
     */
    caps->FlipCaps.FlipOnVSyncMmIo = TRUE;
    /* Advertise the depth this driver can actually service.  A retained
     * pending surface is latched at the next synthesized VSync, and the flip
     * queue holds AGXW_DISPLAY_FLIP_SLOT_COUNT (8) reservations -- claiming 1
     * under-reported that by 8x.  A depth of 1 tells the runtime only a single
     * composition flip may ever be outstanding, which is not enough for DWM's
     * 3-buffer flip-model swapchain: measured 0.1.353, DWM built a swapchain
     * (3 back buffers + 1 primary), called SetDisplayMode successfully, then
     * discarded and rebuilt it ~0.75x/s forever without ever presenting, and
     * pfnRotateResourceIdentities -- which the runtime calls only for a
     * flip-model swapchain -- was never called once.  Keep a margin below the
     * 8 physical slots so a deferred/occluded flip always has room. */
    caps->MaxQueuedFlipOnVSync = 3;
    /* With one source/child dxgkrnl creates a display core and applies the
     * full-WDDM >=1.3 validator.  Independent flip is mandatory there (and
     * is set by Microsoft's full render sample); the former render-only FDO
     * skipped that branch because it had no display core. */
    caps->FlipCaps.FlipIndependent = TRUE;
    /* FlipIndependent alone says "this driver CAN flip a redirected surface
     * without a DWM Present"; DdiPresentForIFlip is what actually makes
     * dxgkrnl ROUTE that present to DxgkDdiPresent.  Claiming the first
     * without the second is why the flip DDI has never been entered once --
     * measured FLIP_PRESENT entry=0 on every boot while DWM built the
     * blt-model swapchain shape instead (3 back buffers with
     * pPrimaryDesc==NULL plus a separate primary, and
     * pfnRotateResourceIdentities never called).  The flip path exists and is
     * fully instrumented (AGXW_FLIP_REJECT_*); it has simply never been asked.
     *
     * FlipImmediateMmIo is the same statement for the non-VSync case:
     * DxgkDdiSetVidPnSourceAddress already programs DCP by MMIO the moment it
     * is called, which IS an immediate MMIO flip. */
    caps->FlipCaps.DdiPresentForIFlip = TRUE;
    caps->FlipCaps.FlipImmediateMmIo = FALSE;

    /* One NTAS0024 FDO owns AGX render/compute and the DCP panel. It is not a
     * hybrid pair and must not trigger dList selection or cross-adapter DWM. */
    caps->HybridDiscrete = FALSE;
    caps->HybridIntegrated = FALSE;

    /* --- scheduling and TDR --- */
    /* This driver creates and consumes real context handles, so it remains
     * multi-engine aware. AGX has no hardware mid-command cancel/preempt yet,
     * so advertising PreemptionAware=1 / DMA_BUFFER_BOUNDARY causes VidSch to
     * issue mandatory preempts under concurrent 3D + DWM contention that stall
     * Node 0 and trigger repeating per-engine resets. Keep Windows 7 FIFO
     * scheduling and full-adapter TDR until real hardware preemption exists. */
    caps->SchedulingCaps.MultiEngineAware = 1;
    caps->SchedulingCaps.PreemptionAware = 0;
    caps->SupportPerEngineTDR = FALSE;
    caps->PreemptionCaps.GraphicsPreemptionGranularity =
        D3DKMDT_GRAPHICS_PREEMPTION_NONE;
    caps->PreemptionCaps.ComputePreemptionGranularity =
        D3DKMDT_COMPUTE_PREEMPTION_NONE;

    caps->SupportSurpriseRemoval = FALSE;
    /* G6.4: opt-in WDDM PoFx runtime PM (AgxwEnableRuntimePm, default 0 on AGX3)
     * so default Modern Standby (Glass#248) & legacy D3 fail-stop remain untouched
     * unless explicitly enabled for hardware PoFx/DRIPS validation. */
    caps->SupportRuntimePowerManagement =
        (Adapter->RuntimePmEnabled && AgxwUsesAgx3Backend(Adapter)) ? TRUE : FALSE;

    /* Every allocation is system memory behind the UAT.  This is the bounded
     * software-aperture commit budget, not a claim of dedicated VRAM. */
    caps->ApertureSegmentCommitLimit = (SIZE_T)Adapter->ApertureSegmentSize;

    /* G17 render-only (checkpoint 2) reports the same caps as G14. 0.19.3.0
     * zeroed the scanout caps in G17 mode, guessing at boot 80's
     * StartAdapter_PostDeviceIsRenderOnly; that refusal was the Display class
     * (fixed by class System, 0.19.4.0), and the zeroed FlipCaps then failed
     * ADAPTER_RENDER creation (boots 84/86, ETW: "WDDM version 2.0 or higher
     * but does not support FlipOnVSyncMmIo cap", STATUS_INVALID_PARAMETER at
     * StartAdapter_AddAdapterFailed). FlipOnVSyncMmIo is required above. */
    return STATUS_SUCCESS;
}

/* ---------------------------------------------------------------------------
 * DXGKQAITYPE_GPUMMUCAPS -- the AGX UAT, described to VidMm
 * ------------------------------------------------------------------------- */

static NTSTATUS AgxwQueryGpuMmuCaps(PAGXW_ADAPTER Adapter, const DXGKARG_QUERYADAPTERINFO *Query)
{
    /* Reaching here at all is half the answer the caps probe exists to get:
     * dxgkrnl only asks for GPUMMUCAPS when it is considering the GpuMmu path. */
    DXGK_GPUMMUCAPS *mmu;

    if (Query->OutputDataSize < sizeof(DXGK_GPUMMUCAPS)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    mmu = (DXGK_GPUMMUCAPS *)Query->pOutputData;
    RtlZeroMemory(mmu, sizeof(*mmu));

    /* MEASURED, Asahi pgtable.rs:39,47-63 and agx_uat.h:68 -- a 3-level
     * ARMv8-style walk over 16 KiB pages with a 39-bit input address size. */
    mmu->VirtualAddressBitCount = AGXW_VA_BITS;
    mmu->PageTableLevelCount = AGXW_PAGE_TABLE_LEVELS;
    /* A WDDM 64 KiB leaf covers the same 32 MiB VA span as the 4 KiB leaf
     * with one sixteenth as many logical entries. Both are materialized into
     * the same 16 KiB AGX hardware table: every 64 KiB entry expands to four
     * native 16 KiB UAT PTEs. */
    mmu->LeafPageTableSizeFor64KPagesInBytes = (UINT)AGXW_PAGE_SIZE;

    /* We write PTEs with the CPU: the UAT lives in a firmware-shared carveout
     * that AppleAgxGpu already maps and journals writes into (uat.c). */
    mmu->PageTableUpdateMode = DXGK_PAGETABLEUPDATE_CPU_VIRTUAL;

    /* UAT AP bits give read-only; UXN/PXN give no-execute. */
    mmu->ReadOnlyMemorySupported = 1;
    mmu->NoExecuteMemorySupported = 1;
    /* User mappings are always encoded with the non-snooping AttrIndex-2
     * class.  UMDs must publish CPU writes and acquire GPU writes explicitly
     * through D3DKMTInvalidateCache. */
    mmu->CacheCoherentMemorySupported = 0;

    /* We own TLB invalidation: TLBI ASIDE1OS + DSB SY, per ASID. The existing
     * driver's build gate disassembles uat.obj and fails if those two
     * instructions are absent, which is the level of seriousness this warrants. */
    mmu->ExplicitPageTableInvalidation = 1;

    /* Not in v0.1. Large pages and dual PTEs are optimisations, and claiming an
     * optimisation we have not implemented corrupts mappings rather than
     * merely being slow. */
    mmu->LargePageSupported = 0;
    mmu->DualPteSupported = 0;
    mmu->ZeroInPteSupported = 0;
    mmu->PageTableUpdateRequireAddressSpaceIdle = 0;
    AgxwProfileMmuCaps(Adapter, mmu);

    return STATUS_SUCCESS;
}

/* ---------------------------------------------------------------------------
 * DXGKQAITYPE_PAGETABLELEVELDESC
 *
 * Level 0 is expressed in VidMm's fixed 4 KiB PTE units. Its logical 13 index
 * bits therefore include the two subpage bits that the hardware's 16 KiB leaf
 * folds together: 13 + 11 + 3 + 12 == the 39-bit input address size. The
 * separate DXGK_PTE input carries those logical entries; PageTableSizeInBytes
 * is the hardware allocation, so the UAT leaf remains 2048 entries / 16 KiB.
 * ------------------------------------------------------------------------- */

static NTSTATUS AgxwQueryPageTableLevelDesc(PAGXW_ADAPTER Adapter,
                                            const DXGKARG_QUERYADAPTERINFO *Query)
{
    const DXGK_QUERYPAGETABLELEVELDESCIN *in;
    DXGK_PAGE_TABLE_LEVEL_DESC *desc;

    if (Query->InputDataSize < sizeof(DXGK_QUERYPAGETABLELEVELDESCIN) ||
        Query->OutputDataSize < sizeof(DXGK_PAGE_TABLE_LEVEL_DESC)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    in = (const DXGK_QUERYPAGETABLELEVELDESCIN *)Query->pInputData;
    desc = (DXGK_PAGE_TABLE_LEVEL_DESC *)Query->pOutputData;
    RtlZeroMemory(desc, sizeof(*desc));

    /* Record WHICH levels dxgkrnl asks about before validating: a request for
     * a level we do not report is itself the interesting datum. */
    agxw_probe_note_pagetable_level(&Adapter->Probe, in->LevelIndex);

    if (in->LevelIndex >= AGXW_PAGE_TABLE_LEVELS) {
        return STATUS_INVALID_PARAMETER;
    }

    return AgxwProfileLevelDesc(Adapter, in->LevelIndex, desc);
}

/* ---------------------------------------------------------------------------
 * DXGKQAITYPE_QUERYSEGMENT4
 *
 * Segment 1 is the system-memory aperture. Segment 2 is a CPU-visible,
 * firmware-reserved AGBP local carveout whose 64-KiB placements are four
 * directly representable 16-KiB AGX leaves.
 * ------------------------------------------------------------------------- */

static NTSTATUS AgxwQuerySegment4(PAGXW_ADAPTER Adapter,
                                  const DXGKARG_QUERYADAPTERINFO *Query)
{
    const DXGK_QUERYSEGMENTIN4 *in;
    DXGK_QUERYSEGMENTOUT4 *out;
    DXGK_SEGMENTDESCRIPTOR4 *seg;
    DXGK_SEGMENTDESCRIPTOR4 *local;
    BYTE *suppliedDescriptors;
    UINT suppliedCount;
    UINT segmentCount;
    SIZE_T suppliedStride;

    if (Query->pInputData == NULL ||
        Query->InputDataSize < sizeof(DXGK_QUERYSEGMENTIN4)) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Query->OutputDataSize < sizeof(DXGK_QUERYSEGMENTOUT4)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    in = (const DXGK_QUERYSEGMENTIN4 *)Query->pInputData;
    if (in->PhysicalAdapterIndex != 0u) {
        return STATUS_INVALID_PARAMETER;
    }
    out = (DXGK_QUERYSEGMENTOUT4 *)Query->pOutputData;

    /* The count query is identified by NbSegment==0.  The WDDM contract says
     * every other output member is undefined on that call, so do not even read
     * them before returning the count. */
    /* G17: expose Local Segment 2 when Option A's firmware-reserved contiguous
     * GPU pool is initialized; otherwise keep 1 segment (aperture only) for
     * 16-resource backwards compatibility. */
    {
        BOOLEAN g17 = AgxwUsesAgx3Backend(Adapter);
        BOOLEAN g17Local = AgxwG17LocalPoolReady(Adapter);
        BOOLEAN g17UmaReportedLocal =
            (g17 && !g17Local && Adapter->UmaDedicatedVramSize != 0u);

        segmentCount = (g17 && !g17Local && !g17UmaReportedLocal)
            ? 1u
            : AGXW_SEGMENT_COUNT;
        if (out->NbSegment == 0u) {
            out->NbSegment = segmentCount;
            return STATUS_SUCCESS;
        }

        suppliedCount = out->NbSegment;
        suppliedStride = out->SegmentDescriptorStride;
        suppliedDescriptors = out->pSegmentDescriptor;

        out->NbSegment = segmentCount;
        out->PagingBufferSegmentId = 0u;
        out->PagingBufferSize = (UINT)AGXW_PAGE_SIZE;
        out->PagingBufferPrivateDataSize = 0u;
        out->SegmentDescriptorStride = suppliedStride;

        if (suppliedCount < segmentCount) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        if (suppliedDescriptors == NULL ||
            suppliedStride < sizeof(DXGK_SEGMENTDESCRIPTOR4)) {
            return STATUS_BUFFER_TOO_SMALL;
        }

        seg = (DXGK_SEGMENTDESCRIPTOR4 *)(
            suppliedDescriptors +
            ((AGXW_SEGMENT_APERTURE - 1u) * suppliedStride));
        RtlZeroMemory(seg, sizeof(*seg));

        /*
         * There is no VRAM on this part. Everything is system memory reached
         * through the UAT, and the same physical pages are visible to both the CPU
         * and the GPU -- which is exactly what AppleAgxGpu's GEM_MMAP already does
         * (ioctl_gem.c:522-609).
         */
        seg->Flags.Aperture = 1;
        /* Same physical UMA pages does not imply I/O cache coherency. */
        seg->Flags.CacheCoherent = 0;
        /* 0.1.431: on G14 this segment holds the directly flippable primary.
         * 0.44.0.0: on J813 unified display owner, direct-scanout primaries are
         * backed directly by G17PrimaryPool pages in DISP0 SID0 DART with zero
         * per-frame CPU copies, so advertise DirectFlip on Segment 1. */
        seg->Flags.DirectFlip = (!g17 || AgxwIsUnifiedOwner(Adapter)) ? 1 : 0;
        /* VidMm may select its 64 KiB leaf format only when both allocation
         * alignment/size and the resident segment advertise this capability. */
        seg->Flags.Use64KBPages = 1;
        seg->Size = Adapter->ApertureSegmentSize;
        seg->CommitLimit = Adapter->ApertureSegmentSize;
        if (segmentCount == 1u || g17UmaReportedLocal) {
            /* Pure Dynamic UMA (zero static firmware VRAM carveout).
             * Classify the unified aperture as LocalBudgetGroup so DXGI/games
             * retain the full dynamic ~50%-RAM UMA budget. When
             * UmaDedicatedVramSize != 0, also publish a reporting-only local
             * memory Segment 2 (Aperture=0, CpuVisible=0,
             * PopulatedFromSystemMemory=0, LocalBudgetGroup=1): dxgmms2 skips
             * physical RAM allocation, keeps the dynamic UMA local budget group
             * (HasNonLocalBudgetGroup remains 0), and reports non-zero
             * DedicatedVideoMemory so Windows Settings -> System -> About,
             * dxdiag, and DXGI apps recognize the GPU. All allocations remain
             * restricted to Segment 1 while !AgxwG17LocalPoolReady(Adapter). */
            seg->Flags.LocalBudgetGroup = 1;
            seg->Flags.NonLocalBudgetGroup = 0;
            /* No scanout on the render-only adapter (Basic Display keeps it);
             * unified J813/J516c still owns scanout in Pure UMA. */
            seg->Flags.DirectFlip = AgxwIsUnifiedOwner(Adapter) ? 1 : 0;
            if (g17UmaReportedLocal) {
                local = (DXGK_SEGMENTDESCRIPTOR4 *)(
                    suppliedDescriptors +
                    ((AGXW_SEGMENT_LOCAL - 1u) * suppliedStride));
                RtlZeroMemory(local, sizeof(*local));
                local->Flags.Aperture = 0;
                local->Flags.CpuVisible = 0;
                local->Flags.PopulatedFromSystemMemory = 0;
                local->Flags.Use64KBPages = 1;
                local->Flags.DirectFlip = 0;
                local->Flags.LocalBudgetGroup = 1;
                local->Flags.NonLocalBudgetGroup = 0;
                local->BaseAddress.QuadPart = 0;
                local->CpuTranslatedAddress.QuadPart = 0;
                local->Size = Adapter->UmaDedicatedVramSize;
                local->CommitLimit = 0u;
                AgxwG17RenderJournal(Adapter, AGXW_G17_DDI_QUERY_SEGMENT,
                                     AGXW_G17_REASON_OK, STATUS_SUCCESS, 2u,
                                     segmentCount | ((ULONGLONG)local->Size << 8));
                return STATUS_SUCCESS;
            }
            AgxwG17RenderJournal(Adapter, AGXW_G17_DDI_QUERY_SEGMENT,
                                 AGXW_G17_REASON_OK, STATUS_SUCCESS, 0u,
                                 segmentCount | ((ULONGLONG)seg->Size << 8));
            return STATUS_SUCCESS;
        }
        /* Native render BOs may move between this aperture and the local memory
         * segment. VidMm rejects a supported segment set that mixes a budgeted
         * segment with one outside both budget groups, so classify the system
         * memory aperture as non-local and the reserved memory segment as local. */
        seg->Flags.NonLocalBudgetGroup = 1;

        if (g17Local) {
            uint64_t poolBase = Adapter->BackingPoolPartition.vidmm_local_base;
            uint64_t poolSize = Adapter->BackingPoolPartition.vidmm_local_size;

            if (poolSize < AGXW_UNIFIED_LOCAL_POOL_MIN_SIZE ||
                poolSize > AGXW_UNIFIED_LOCAL_POOL_MAX_SIZE ||
                ((poolBase | poolSize) & (AGXW_UNIFIED_LOCAL_POOL_ALIGN - 1u)) != 0u ||
                poolBase > (uint64_t)MAXLONGLONG ||
                poolSize > (uint64_t)MAXSIZE_T) {
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
        } else if (InterlockedCompareExchange(&Adapter->BackingPoolReady, 0, 0) == 0 ||
                   Adapter->BackingPoolPartition.vidmm_local_size <
                       AGXW_BACKING_POOL_LOCAL_SEGMENT_SIZE ||
                   Adapter->BackingPoolPartition.vidmm_local_size >
                       AGXW_BACKING_POOL_V1_MAX_DATA_SIZE ||
                   (Adapter->BackingPoolPartition.vidmm_local_base &
                    (AGXW_WDDM_LARGE_PAGE_SIZE - 1u)) != 0u ||
                   Adapter->BackingPoolPartition.vidmm_local_base >
                       (uint64_t)MAXLONGLONG ||
                   Adapter->BackingPoolPartition.vidmm_local_size >
                       (uint64_t)MAXSIZE_T) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        local = (DXGK_SEGMENTDESCRIPTOR4 *)(
            suppliedDescriptors +
            ((AGXW_SEGMENT_LOCAL - 1u) * suppliedStride));
        RtlZeroMemory(local, sizeof(*local));
        local->Flags.CpuVisible = 1;
        local->Flags.Use64KBPages = 1;
        local->Flags.LocalBudgetGroup = 1;
        /* S9: DirectFlip remains 0 on local segment until display accepts local pages. */
        local->Flags.DirectFlip = 0;
        local->BaseAddress.QuadPart = (LONGLONG)
            Adapter->BackingPoolPartition.vidmm_local_base;
        local->CpuTranslatedAddress.QuadPart = (LONGLONG)
            Adapter->BackingPoolPartition.vidmm_local_base;
        local->Size = (SIZE_T)Adapter->BackingPoolPartition.vidmm_local_size;
        /* CommitLimit applies only to aperture segments. */
        local->CommitLimit = 0u;
        if (g17Local) {
            AgxwG17RenderJournal(Adapter, AGXW_G17_DDI_QUERY_SEGMENT,
                                 AGXW_G17_REASON_OK, STATUS_SUCCESS, 1u,
                                 segmentCount | ((ULONGLONG)local->Size << 8));
        }
    }

    /*
     * PAGING BUFFER SEGMENT -- 0 means system memory, and 0 is correct here.
     *
     * This read AGXW_SEGMENT_APERTURE until the UTM/virtio-gpu prior art
     * flagged the paging-pool segment choice as a trap that turns every TDR
     * into an 0x7E. Re-deriving it from our own design rather than copying
     * their value: we report PageTableUpdateMode = DXGK_PAGETABLEUPDATE_CPU_VIRTUAL,
     * so the paging buffer is a CPU-written scratch buffer that the GPU never
     * executes and never needs mapped. Placing it in the aperture segment would
     * make every paging operation depend on an aperture mapping being live --
     * including the paging operations issued during reset, when it may not be.
     * That is a deadlock that only manifests under TDR, i.e. only once something
     * has already gone wrong.
     *
     * System memory has no such dependency, costs nothing (every allocation is
     * system memory behind the UAT anyway), and removes the reset-path coupling
     * entirely.
     */
    return STATUS_SUCCESS;
}

/* ---------------------------------------------------------------------------
 * DXGKQAITYPE_UMDRIVERPRIVATE -- the identity blob and paging diagnostics
 * (CONTRACT.md SS2.4)
 *
 * This is how userspace recognises an AppleAgxWddm adapter. It is deliberately
 * answerable before any device or context exists, and deliberately truthful
 * even when firmware boot has failed -- an adapter that cannot say what it is
 * cannot be diagnosed.
 * ------------------------------------------------------------------------- */

enum agxw_diag_copy_kind {
    AGXW_DIAG_COPY_ATOMIC32 = 0,
    AGXW_DIAG_COPY_ATOMIC64 = 1,
    AGXW_DIAG_COPY_PLAIN32 = 2,
    AGXW_DIAG_COPY_PLAIN64 = 3,
    AGXW_DIAG_COPY_BYTES = 4,
};

struct agxw_diag_field_desc {
    uint32_t adapter_off;
    uint16_t diag_off;
    uint16_t count;
    uint8_t kind;
};

struct agxw_diag_global64_desc {
    uint16_t diag_off;
    volatile LONG64 *src;
};

struct agxw_diag_global32_desc {
    uint16_t diag_off;
    volatile LONG *src;
};

#define AGXW_DIAG_CHECK(Cond) \
    (0u * (uint32_t)sizeof(struct { int ok : ((Cond) ? 1 : -1); }))

#define AGXW_D32(DiagField, AdapterField)                                      \
    { (uint32_t)offsetof(AGXW_ADAPTER, AdapterField) +                         \
          AGXW_DIAG_CHECK(                                                     \
              sizeof(((struct agxw_paging_diagnostics *)0)->DiagField) == 4u && \
              sizeof(((PAGXW_ADAPTER)0)->AdapterField) == 4u &&                \
              (offsetof(struct agxw_paging_diagnostics, DiagField) % 4u) == 0u && \
              (offsetof(AGXW_ADAPTER, AdapterField) % 4u) == 0u),              \
      (uint16_t)offsetof(struct agxw_paging_diagnostics, DiagField), 1u,       \
      AGXW_DIAG_COPY_ATOMIC32 }

#define AGXW_D64(DiagField, AdapterField)                                      \
    { (uint32_t)offsetof(AGXW_ADAPTER, AdapterField) +                         \
          AGXW_DIAG_CHECK(                                                     \
              sizeof(((struct agxw_paging_diagnostics *)0)->DiagField) == 8u && \
              sizeof(((PAGXW_ADAPTER)0)->AdapterField) == 8u &&                \
              (offsetof(struct agxw_paging_diagnostics, DiagField) % 8u) == 0u && \
              (offsetof(AGXW_ADAPTER, AdapterField) % 8u) == 0u),              \
      (uint16_t)offsetof(struct agxw_paging_diagnostics, DiagField), 1u,       \
      AGXW_DIAG_COPY_ATOMIC64 }

#define AGXW_P32(DiagField, AdapterField)                                      \
    { (uint32_t)offsetof(AGXW_ADAPTER, AdapterField) +                         \
          AGXW_DIAG_CHECK(                                                     \
              sizeof(((struct agxw_paging_diagnostics *)0)->DiagField) == 4u && \
              sizeof(((PAGXW_ADAPTER)0)->AdapterField) == 4u &&                \
              (offsetof(struct agxw_paging_diagnostics, DiagField) % 4u) == 0u && \
              (offsetof(AGXW_ADAPTER, AdapterField) % 4u) == 0u),              \
      (uint16_t)offsetof(struct agxw_paging_diagnostics, DiagField), 1u,       \
      AGXW_DIAG_COPY_PLAIN32 }

#define AGXW_P64(DiagField, AdapterField)                                      \
    { (uint32_t)offsetof(AGXW_ADAPTER, AdapterField) +                         \
          AGXW_DIAG_CHECK(                                                     \
              sizeof(((struct agxw_paging_diagnostics *)0)->DiagField) == 8u && \
              sizeof(((PAGXW_ADAPTER)0)->AdapterField) == 8u &&                \
              (offsetof(struct agxw_paging_diagnostics, DiagField) % 8u) == 0u && \
              (offsetof(AGXW_ADAPTER, AdapterField) % 8u) == 0u),              \
      (uint16_t)offsetof(struct agxw_paging_diagnostics, DiagField), 1u,       \
      AGXW_DIAG_COPY_PLAIN64 }

#define AGXW_A32(DiagField, AdapterField, Count)                               \
    { (uint32_t)offsetof(AGXW_ADAPTER, AdapterField) +                         \
          AGXW_DIAG_CHECK(                                                     \
              sizeof(((struct agxw_paging_diagnostics *)0)->DiagField) ==      \
                  (size_t)(Count) * 4u &&                                      \
              sizeof(((PAGXW_ADAPTER)0)->AdapterField) ==                      \
                  (size_t)(Count) * 4u &&                                      \
              (offsetof(struct agxw_paging_diagnostics, DiagField) % 4u) == 0u && \
              (offsetof(AGXW_ADAPTER, AdapterField) % 4u) == 0u),              \
      (uint16_t)offsetof(struct agxw_paging_diagnostics, DiagField),           \
      (uint16_t)(Count), AGXW_DIAG_COPY_ATOMIC32 }

#define AGXW_A64(DiagField, AdapterField, Count)                               \
    { (uint32_t)offsetof(AGXW_ADAPTER, AdapterField) +                         \
          AGXW_DIAG_CHECK(                                                     \
              sizeof(((struct agxw_paging_diagnostics *)0)->DiagField) ==      \
                  (size_t)(Count) * 8u &&                                      \
              sizeof(((PAGXW_ADAPTER)0)->AdapterField) ==                      \
                  (size_t)(Count) * 8u &&                                      \
              (offsetof(struct agxw_paging_diagnostics, DiagField) % 8u) == 0u && \
              (offsetof(AGXW_ADAPTER, AdapterField) % 8u) == 0u),              \
      (uint16_t)offsetof(struct agxw_paging_diagnostics, DiagField),           \
      (uint16_t)(Count), AGXW_DIAG_COPY_ATOMIC64 }

#define AGXW_MEM(DiagField, AdapterField)                                      \
    { (uint32_t)offsetof(AGXW_ADAPTER, AdapterField) +                         \
          AGXW_DIAG_CHECK(                                                     \
              sizeof(((struct agxw_paging_diagnostics *)0)->DiagField) ==      \
              sizeof(((PAGXW_ADAPTER)0)->AdapterField)),                       \
      (uint16_t)offsetof(struct agxw_paging_diagnostics, DiagField),           \
      (uint16_t)sizeof(((struct agxw_paging_diagnostics *)0)->DiagField),      \
      AGXW_DIAG_COPY_BYTES }

#define AGXW_STAGE3(DiagPrefix, AdapterPrefix)                                 \
    AGXW_D64(DiagPrefix##_ticks, AdapterPrefix##Ticks),                        \
    AGXW_D64(DiagPrefix##_count, AdapterPrefix##Count),                        \
    AGXW_D64(DiagPrefix##_max_ticks, AdapterPrefix##MaxTicks)

#define AGXW_G64(DiagField, GlobalVar)                                         \
    { (uint16_t)(offsetof(struct agxw_paging_diagnostics, DiagField) +         \
                 AGXW_DIAG_CHECK(                                              \
                     sizeof(((struct agxw_paging_diagnostics *)0)->DiagField) == 8u && \
                     (offsetof(struct agxw_paging_diagnostics, DiagField) % 8u) == 0u)), \
      &(GlobalVar) }

#define AGXW_G32(DiagField, GlobalVar)                                         \
    { (uint16_t)(offsetof(struct agxw_paging_diagnostics, DiagField) +         \
                 AGXW_DIAG_CHECK(                                              \
                     sizeof(((struct agxw_paging_diagnostics *)0)->DiagField) == 4u && \
                     (offsetof(struct agxw_paging_diagnostics, DiagField) % 4u) == 0u)), \
      &(GlobalVar) }

static const struct agxw_diag_field_desc g_AgxwDiagFieldTable[] = {
    AGXW_D32(failure_count, PagingFailureCount),
    AGXW_D32(failure_status, PagingFailureStatus),
    AGXW_D32(failure_operation, PagingFailureOperation),
    AGXW_D32(poisoned, PagingPoisoned),
    AGXW_P32(aperture_mapping_count, ApertureMappingCount),
    AGXW_P32(page_table_shadow_count, PageTableShadowCount),
    AGXW_P32(user_uat_live_count, UserUat.live_count),
    AGXW_D32(last_completed_fence, LastCompletedFence),
    AGXW_P32(legacy_notification_count, LegacySchedulerCount),
    AGXW_D32(scheduler_timer_armed, SchedulerCompletionTimerArmed),
    AGXW_D32(completion_poisoned, CompletionPoisoned),
    AGXW_D32(accepted_submission_count, AcceptedSubmissionCount),
    AGXW_D32(publication_in_flight, SubmissionPublicationInFlight),
    AGXW_P32(allocation_count, AllocationCount),
    AGXW_D32(allocation_shadow_bound_pages, AllocationShadowBoundPages),
    AGXW_D32(allocation_shadow_dirty_pages, AllocationShadowDirtyPages),
    AGXW_D32(allocation_shadow_sync_failures, AllocationShadowSyncFailures),
    AGXW_D64(allocation_shadow_copy_in_bytes, AllocationShadowCopyInBytes),
    AGXW_D64(allocation_shadow_copy_out_bytes, AllocationShadowCopyOutBytes),
    AGXW_D32(hardware_completion_poll_armed, HardwareCompletionPollTimerArmed),
    AGXW_D32(hardware_completion_poll_arm_count, HardwareCompletionPollArmCount),
    AGXW_D32(hardware_completion_poll_fire_count, HardwareCompletionPollFireCount),
    AGXW_D32(hardware_completion_poll_drain_count, HardwareCompletionPollDrainCount),
    AGXW_D32(failure_detail, PagingFailureDetail),
    AGXW_D32(update_flags, PagingUpdateFlags),
    AGXW_D32(page_table_level, PagingUpdateLevel),
    AGXW_D32(start_index, PagingUpdateStartIndex),
    AGXW_D32(entry_count, PagingUpdateEntryCount),
    AGXW_D32(allocation_present, PagingUpdateAllocationPresent),
    AGXW_D32(update_mode, PagingUpdateMode),
    AGXW_D32(pte_page_table_page_size, PagingUpdatePtePageSize),
    AGXW_D32(pte_valid, PagingUpdatePteValid),
    AGXW_D32(pte_segment, PagingUpdatePteSegment),
    AGXW_D32(first_pte_va_low, PagingUpdateFirstVaLow),
    AGXW_D32(first_pte_va_high, PagingUpdateFirstVaHigh),
    AGXW_D32(allocation_offset_low, PagingUpdateAllocationOffsetLow),
    AGXW_D32(allocation_offset_high, PagingUpdateAllocationOffsetHigh),
    AGXW_D32(pte_page_address_low, PagingUpdatePteAddressLow),
    AGXW_D32(pte_page_address_high, PagingUpdatePteAddressHigh),
    AGXW_D32(update_driver_protection_low, PagingUpdateDriverProtectionLow),
    AGXW_D32(update_driver_protection_high, PagingUpdateDriverProtectionHigh),
    AGXW_D32(update_effective_driver_protection_low, PagingUpdateEffectiveDriverProtectionLow),
    AGXW_D32(update_effective_driver_protection_high, PagingUpdateEffectiveDriverProtectionHigh),
    AGXW_D32(update_protection_canonicalization_count, PagingUpdateProtectionCanonicalizationCount),
    AGXW_D32(update_protection_canonicalization_reason, PagingUpdateProtectionCanonicalizationReason),
    AGXW_D32(update_first_pte_flags_low, PagingUpdateFirstPteFlagsLow),
    AGXW_D32(update_first_pte_flags_high, PagingUpdateFirstPteFlagsHigh),
    AGXW_D32(update_first_pte_no_execute, PagingUpdateFirstPteNoExecute),
    AGXW_D32(update_first_pte_read_only, PagingUpdateFirstPteReadOnly),
    AGXW_D32(update_first_pte_zero, PagingUpdateFirstPteZero),
    AGXW_D32(update_first_pte_large_page, PagingUpdateFirstPteLargePage),
    AGXW_D32(update_allocation_size_low, PagingUpdateAllocationSizeLow),
    AGXW_D32(update_allocation_size_high, PagingUpdateAllocationSizeHigh),
    AGXW_D32(allocation_fallback_capacity, AllocationFallbackCapacity),
    AGXW_D32(allocation_fallback_in_use, AllocationFallbackInUse),
    AGXW_D32(allocation_fallback_high_water, AllocationFallbackHighWater),
    AGXW_D32(allocation_fallback_exhaustions, AllocationFallbackExhaustions),
    AGXW_P32(allocation_shadow_lookup_count, AllocationShadowLookupCount),
    AGXW_D32(display_scanout_mode, DisplayScanoutMode),
    AGXW_P32(display_scanout_caps_version, DisplayScanoutCaps.version),
    AGXW_P32(display_completion_source, DisplayScanoutCaps.completion_source),
    AGXW_P32(display_retirement_model, DisplayScanoutCaps.retirement_model),
    AGXW_D32(display_map_count, DisplayScanoutMapCount),
    AGXW_D32(display_resync_flip_queued, DisplayResyncFlipQueuedCount),
    AGXW_D32(display_resync_bail_reason, DisplayResyncBailReason),
    AGXW_D32(vidpn_visibility_on_count, VidPnVisibilityOnCount),
    AGXW_D32(vidpn_visibility_off_count, VidPnVisibilityOffCount),
    AGXW_D32(vidpn_visibility_last, VidPnVisibilityLast),
    AGXW_D32(vidpn_visibility_last_source, VidPnVisibilityLastSource),
    AGXW_D32(display_present_attempt_count, DisplayScanoutPresentAttemptCount),
    AGXW_D32(display_present_submitted_count, DisplayScanoutPresentSubmittedCount),
    AGXW_D32(display_present_uncertain_count, DisplayScanoutPresentUncertainCount),
    AGXW_D32(display_completion_count, DisplayScanoutCompletionCount),
    AGXW_D32(display_completion_completed_count, DisplayScanoutCompletionCompletedCount),
    AGXW_D32(display_completion_abandoned_count, DisplayScanoutCompletionAbandonedCount),
    AGXW_D32(display_retirement_count, DisplayScanoutRetirementCount),
    AGXW_D32(display_occluded_status_count, DisplayOccludedStatusCount),
    AGXW_D32(display_occluded_immediate_retire_count, DisplayOccludedImmediateRetireCount),
    AGXW_D32(display_occluded_defer_attempt_count, DisplayOccludedDeferAttemptCount),
    AGXW_D32(display_occluded_defer_success_count, DisplayOccludedDeferSuccessCount),
    AGXW_D32(display_occluded_defer_failure_count, DisplayOccludedDeferFailureCount),
    AGXW_D32(display_occluded_retry_reference_acquired_count, DisplayOccludedRetryReferenceAcquiredCount),
    AGXW_D32(display_occluded_retry_reference_validation_released_count, DisplayOccludedRetryReferenceValidationReleasedCount),
    AGXW_D32(display_occluded_retry_reference_acquired_transferred_count, DisplayOccludedRetryReferenceAcquiredTransferredCount),
    AGXW_P32(display_refresh_hz, Display.ActiveRefreshHz),
    AGXW_P32(display_refresh_millihz, Display.ActiveRefreshMilliHz),
    AGXW_P32(display_dcp_timing_fps_16_16, Display.ActiveDcpTimingFps16_16),
    AGXW_D32(display_vsync_period_100ns, DisplayVsyncPeriod100ns),
    AGXW_D32(display_vsync_enabled, DisplayVsyncEnabled),
    AGXW_D32(display_resume_success_count, Display.RefreshResumeSuccessCount),
    AGXW_D32(display_resume_rate_mismatch_count, Display.RefreshResumeRateMismatchCount),
    AGXW_D32(display_resume_last_status, Display.RefreshResumeLastStatus),
    AGXW_D32(display_resume_selected_fps_16_16, Display.RefreshResumeSelectedFps16_16),
    AGXW_D32(queue_create_failure_step, QueueCreateFailureStep),
    AGXW_D32(queue_create_failure_status, QueueCreateFailureStatus),
    AGXW_D32(root_publish_failure_reason, RootPublishFailureReason),
    AGXW_D32(root_publish_device_references, RootPublishDeviceReferences),
    AGXW_D32(root_publish_matching_vm_count, RootPublishMatchingVmCount),
    AGXW_D32(root_publish_old_root_low, RootPublishOldRootLow),
    AGXW_D32(root_publish_old_root_high, RootPublishOldRootHigh),
    AGXW_D32(root_publish_new_root_low, RootPublishNewRootLow),
    AGXW_D32(root_publish_new_root_high, RootPublishNewRootHigh),
    AGXW_D32(submit_generation, SubmitDiagGeneration),
    AGXW_D32(submit_phase, SubmitDiagPhase),
    AGXW_D32(submit_vm_id, SubmitDiagVmId),
    AGXW_D32(submit_queue_id, SubmitDiagQueueId),
    AGXW_D32(submit_hardware_command_count, SubmitDiagHardwareCommandCount),
    AGXW_D32(submit_notification_count, SubmitDiagNotificationCount),
    AGXW_D32(submit_pipe_mask, SubmitDiagPipeMask),
    AGXW_A32(submit_command_count, SubmitDiagCommandCount, 3u),
    AGXW_A32(submit_event_count, SubmitDiagEventCount, 3u),
    AGXW_D32(submit_cdm_base_low, SubmitDiagCdmBaseLow),
    AGXW_D32(submit_cdm_base_high, SubmitDiagCdmBaseHigh),
    AGXW_D32(submit_cdm_end_low, SubmitDiagCdmEndLow),
    AGXW_D32(submit_cdm_end_high, SubmitDiagCdmEndHigh),
    AGXW_D32(submit_cdm_walk_status, SubmitDiagCdmWalkStatus),
    AGXW_D32(submit_cdm_physical_low, SubmitDiagCdmPhysicalLow),
    AGXW_D32(submit_cdm_physical_high, SubmitDiagCdmPhysicalHigh),
    AGXW_A32(submit_cdm_word, SubmitDiagCdmWord, 4u),
    AGXW_D32(submit_usc_base_low, SubmitDiagUscBaseLow),
    AGXW_D32(submit_usc_base_high, SubmitDiagUscBaseHigh),
    AGXW_D32(submit_usc_walk_status, SubmitDiagUscWalkStatus),
    AGXW_D32(submit_usc_physical_low, SubmitDiagUscPhysicalLow),
    AGXW_D32(submit_usc_physical_high, SubmitDiagUscPhysicalHigh),
    AGXW_D32(submit_work_dva_low, SubmitDiagWorkDvaLow),
    AGXW_D32(submit_work_dva_high, SubmitDiagWorkDvaHigh),
    AGXW_D32(submit_compute_ring_count, SubmitDiagComputeRingCount),
    AGXW_D32(submit_target_stamp, SubmitDiagTargetStamp),
    AGXW_D32(submit_ddi_entry_count, SubmitDiagDdiEntryCount),
    AGXW_D32(submit_ddi_stage, SubmitDiagDdiStage),
    AGXW_D32(submit_ddi_status, SubmitDiagDdiStatus),
    AGXW_D32(submit_ddi_failure_count, SubmitDiagDdiFailureCount),
    AGXW_D32(submit_ddi_first_failure_stage, SubmitDiagDdiFirstFailureStage),
    AGXW_D32(submit_ddi_first_failure_status, SubmitDiagDdiFirstFailureStatus),
    AGXW_D32(submit_ddi_last_success_entry, SubmitDiagDdiLastSuccessEntry),
    AGXW_D32(submit_ddi_first_failure_entry, SubmitDiagDdiFirstFailureEntry),
    AGXW_D32(submit_ddi_first_failure_pid, SubmitDiagDdiFirstFailurePid),
    AGXW_D32(submit_ddi_first_failure_context_low, SubmitDiagDdiFirstFailureContextLow),
    AGXW_D32(submit_ddi_first_failure_context_high, SubmitDiagDdiFirstFailureContextHigh),
    AGXW_D32(submit_ddi_first_failure_fence_low, SubmitDiagDdiFirstFailureFenceLow),
    AGXW_D32(submit_ddi_first_failure_fence_high, SubmitDiagDdiFirstFailureFenceHigh),
    AGXW_D32(submit_ddi_first_failure_vm, SubmitDiagDdiFirstFailureVm),
    AGXW_D32(submit_ddi_first_failure_owner_pid, SubmitDiagDdiFirstFailureOwnerPid),
    AGXW_D32(submit_ddi_first_failure_plan_va_low, SubmitDiagDdiFirstFailurePlanVaLow),
    AGXW_D32(submit_ddi_first_failure_plan_va_high, SubmitDiagDdiFirstFailurePlanVaHigh),
    AGXW_D64(submit_perf_calls, SubmitPerfCalls),
    AGXW_D64(submit_perf_ticks, SubmitPerfTicks),
    AGXW_D64(submit_perf_read_set_calls, SubmitPerfReadSetCalls),
    AGXW_D64(submit_perf_read_set_ranges, SubmitPerfReadSetRanges),
    AGXW_D64(submit_perf_read_set_bytes, SubmitPerfReadSetBytes),
    AGXW_D64(submit_perf_read_set_pages, SubmitPerfReadSetPages),
    AGXW_D64(submit_perf_read_set_shadow_pages, SubmitPerfReadSetShadowPages),
    AGXW_D64(submit_perf_read_set_direct_pages, SubmitPerfReadSetDirectPages),
    AGXW_D64(submit_perf_read_set_unmapped_pages, SubmitPerfReadSetUnmappedPages),
    AGXW_D64(submit_perf_read_set_ticks, SubmitPerfReadSetTicks),
    AGXW_D64(submit_perf_read_retain_calls, SubmitPerfReadRetainCalls),
    AGXW_D64(submit_perf_read_retain_pages, SubmitPerfReadRetainPages),
    AGXW_D64(submit_perf_read_retain_refs, SubmitPerfReadRetainRefs),
    AGXW_D64(submit_perf_read_retain_ticks, SubmitPerfReadRetainTicks),
    AGXW_D64(submit_perf_write_retain_calls, SubmitPerfWriteRetainCalls),
    AGXW_D64(submit_perf_write_retain_pages, SubmitPerfWriteRetainPages),
    AGXW_D64(submit_perf_write_retain_refs, SubmitPerfWriteRetainRefs),
    AGXW_D64(submit_perf_write_retain_ticks, SubmitPerfWriteRetainTicks),
    AGXW_D64(submit_perf_writeback_calls, SubmitPerfWritebackCalls),
    AGXW_D64(submit_perf_writeback_refs, SubmitPerfWritebackRefs),
    AGXW_D64(submit_perf_writeback_ticks, SubmitPerfWritebackTicks),
    AGXW_D64(submit_perf_writeback_batch_attempts, SubmitPerfWritebackBatchAttempts),
    AGXW_D64(submit_perf_writeback_batch_successes, SubmitPerfWritebackBatchSuccesses),
    AGXW_D64(submit_perf_writeback_batch_refs, SubmitPerfWritebackBatchRefs),
    AGXW_D64(submit_perf_writeback_batch_fallbacks, SubmitPerfWritebackBatchFallbacks),
    AGXW_D64(submit_perf_writeback_deferred_refs, SubmitPerfWritebackDeferredRefs),
    AGXW_D64(submit_perf_writeback_canonical_refs, SubmitPerfWritebackCanonicalRefs),
    AGXW_D64(display_vsync_notify_legacy_count, DisplayVsyncNotifyLegacyCount),
    AGXW_D64(display_vsync_notify_mpo_count, DisplayVsyncNotifyMpoCount),
    AGXW_D64(display_vsync_notify_mpo2_count, DisplayVsyncNotifyMpo2Count),
    AGXW_D64(display_vsync_last_reported_address, DisplayVsyncLastReportedAddress),
    AGXW_D64(submit_perf_read_set_flush_ticks, SubmitPerfReadSetFlushTicks),
    AGXW_D64(submit_perf_read_set_flush_runs, SubmitPerfReadSetFlushRuns),
    AGXW_D64(submit_perf_read_set_flush_pages, SubmitPerfReadSetFlushPages),
    AGXW_D64(submit_perf_read_set_flush_fallback_pages, SubmitPerfReadSetFlushFallbackPages),
    AGXW_D64(submit_perf_transport_wait_ticks, SubmitPerfTransportWaitTicks),
    AGXW_D64(submit_perf_transport_wait_sleeps, SubmitPerfTransportWaitSleeps),
    AGXW_D64(display_first_frame_held_count, DisplayFirstFrameHeldCount),
    AGXW_D64(display_first_frame_forced_count, DisplayFirstFrameForcedCount),
    AGXW_D32(allocation_shadow_gate_bypass_count, AllocationShadowGateBypassCount),
    AGXW_D32(allocation_shadow_gate_acquire_count, AllocationShadowGateAcquireCount),
    AGXW_D32(allocation_shadow_gate_wait_count, AllocationShadowGateWaitCount),
    AGXW_D32(set_address_primary_segment, SetAddressTrace.SetAddressPrimarySegment),
    AGXW_D32(set_address_primary_address_low, SetAddressTrace.SetAddressPrimaryAddressLow),
    AGXW_D32(set_address_primary_address_high, SetAddressTrace.SetAddressPrimaryAddressHigh),
    AGXW_D32(set_address_flags, SetAddressTrace.SetAddressFlags),
    AGXW_STAGE3(display_present_scanout, DisplayPresentScanout),
    AGXW_STAGE3(present_stage_queue, PresentStageQueue),
    AGXW_STAGE3(present_stage_map, PresentStageMap),
    AGXW_STAGE3(present_stage_dcp, PresentStageDcp),
    AGXW_STAGE3(present_stage_drain, PresentStageDrain),
    AGXW_STAGE3(present_stage_retire, PresentStageRetire),
    AGXW_D64(present_stage_retire_vsync_ticks, PresentStageRetireVsyncTicks),
    AGXW_STAGE3(present_stage_turnaround, PresentStageTurnaround),
    AGXW_STAGE3(present_round_trip, PresentRoundTrip),
    AGXW_STAGE3(present_wake_flip_worker, PresentWakeFlipWorker),
    AGXW_STAGE3(present_wake_vsync_worker, PresentWakeVsyncWorker),
    AGXW_STAGE3(present_wake_dpc, PresentWakeDpc),
    AGXW_D64(present_vsync_notify_ticks, PresentVsyncNotifyTicks),
    AGXW_D64(present_vsync_notify_count, PresentVsyncNotifyCostCount),
    AGXW_D64(present_vsync_notify_max_ticks, PresentVsyncNotifyMaxTicks),
    AGXW_D64(present_vsync_tick_coalesced, PresentVsyncTickCoalesced),
    AGXW_D64(present_vsync_synchronize_busy, PresentVsyncSynchronizeBusy),
    AGXW_STAGE3(submit_to_completion, SubmitToCompletion),
    AGXW_D64(submit_to_completion_unmatched, SubmitToCompletionUnmatched),
    AGXW_D32(submit_exec_failure_count, SubmitExecFailureCount),
    AGXW_D32(submit_exec_failure_boundary, SubmitExecFailureBoundary),
    AGXW_D32(submit_exec_failure_command_index, SubmitExecFailureCommandIndex),
    AGXW_D32(submit_exec_failure_pipeline_index, SubmitExecFailurePipelineIndex),
    AGXW_D32(submit_exec_failure_sync_mode, SubmitExecFailureSyncMode),
    AGXW_D32(submit_exec_failure_clean_pipeline_covered, SubmitExecFailureCleanPipelineCovered),
    AGXW_D32(submit_exec_failure_clean_code_covered, SubmitExecFailureCleanCodeCovered),
    AGXW_D32(submit_exec_failure_pipeline_walk_status, SubmitExecFailurePipelineWalkStatus),
    AGXW_D32(submit_exec_failure_code_walk_status, SubmitExecFailureCodeWalkStatus),
    AGXW_D32(submit_exec_failure_republish_status, SubmitExecFailureRepublishStatus),
    AGXW_D32(submit_exec_failure_post_copy_status, SubmitExecFailurePostCopyStatus),
    AGXW_D32(submit_exec_failure_shadow_status, SubmitExecFailureShadowStatus),
    AGXW_D32(submit_exec_failure_direct_status, SubmitExecFailureDirectStatus),
    AGXW_D32(submit_exec_failure_direct_cache_class, SubmitExecFailureDirectCacheClass),
    AGXW_D32(submit_exec_failure_source_nonzero_words, SubmitExecFailureSourceNonzeroWords),
    AGXW_D32(submit_exec_failure_shadow_nonzero_words, SubmitExecFailureShadowNonzeroWords),
    AGXW_D32(submit_exec_failure_post_nonzero_words, SubmitExecFailurePostNonzeroWords),
    AGXW_D32(submit_exec_failure_post_first_nonzero_word, SubmitExecFailurePostFirstNonzeroWord),
    AGXW_D32(submit_exec_failure_post_hash, SubmitExecFailurePostHash),
    AGXW_D32(submit_exec_failure_source_hash, SubmitExecFailureSourceHash),
    AGXW_D32(submit_exec_failure_shadow_hash, SubmitExecFailureShadowHash),
    AGXW_D64(submit_exec_failure_pipeline_va, SubmitExecFailurePipelineVa),
    AGXW_D64(submit_exec_failure_code_va, SubmitExecFailureCodeVa),
    AGXW_D64(submit_exec_failure_pipeline_physical, SubmitExecFailurePipelinePhysical),
    AGXW_D64(submit_exec_failure_pipeline_leaf, SubmitExecFailurePipelineLeaf),
    AGXW_D64(submit_exec_failure_code_physical, SubmitExecFailureCodePhysical),
    AGXW_D64(submit_exec_failure_code_leaf, SubmitExecFailureCodeLeaf),
    AGXW_D64(submit_exec_failure_shadow_source_physical, SubmitExecFailureShadowSourcePhysical),
    AGXW_D64(submit_exec_failure_mapping_generation, SubmitExecFailureMappingGeneration),
    AGXW_D64(submit_exec_failure_direct_binding_generation, SubmitExecFailureDirectBindingGeneration),
    AGXW_D64(submit_exec_failure_pfn_conflict_generation, SubmitExecFailurePfnConflictGeneration),
    AGXW_D64(submit_exec_failure_shadow_generation, SubmitExecFailureShadowGeneration),
    AGXW_D32(submit_compute_exec_failure_count, SubmitComputeExecFailureCount),
    AGXW_D32(submit_compute_exec_failure_boundary, SubmitComputeExecFailureBoundary),
    AGXW_D32(submit_compute_exec_failure_status, SubmitComputeExecFailureStatus),
    AGXW_D32(submit_compute_exec_failure_command_index, SubmitComputeExecFailureCommandIndex),
    AGXW_D32(submit_compute_exec_failure_sync_mode, SubmitComputeExecFailureSyncMode),
    AGXW_D32(submit_compute_exec_failure_cdm_block_type, SubmitComputeExecFailureCdmBlockType),
    AGXW_D32(submit_compute_exec_failure_code_offset, SubmitComputeExecFailureCodeOffset),
    AGXW_D32(submit_compute_exec_failure_zero_attribution, SubmitComputeExecFailureZeroAttribution),
    AGXW_D32(submit_compute_exec_failure_cdm_copy_status, SubmitComputeExecFailureCdmCopyStatus),
    AGXW_D32(submit_compute_exec_failure_pipeline_copy_status, SubmitComputeExecFailurePipelineCopyStatus),
    AGXW_D32(submit_compute_exec_failure_code_copy_status, SubmitComputeExecFailureCodeCopyStatus),
    AGXW_D32(submit_compute_exec_failure_cdm_snapshot_status, SubmitComputeExecFailureCdmSnapshotStatus),
    AGXW_D32(submit_compute_exec_failure_pipeline_snapshot_status, SubmitComputeExecFailurePipelineSnapshotStatus),
    AGXW_D32(submit_compute_exec_failure_code_snapshot_status, SubmitComputeExecFailureCodeSnapshotStatus),
    AGXW_D32(submit_compute_exec_failure_shadow_capture_status, SubmitComputeExecFailureShadowCaptureStatus),
    AGXW_D32(submit_compute_exec_failure_republish_status, SubmitComputeExecFailureRepublishStatus),
    AGXW_D32(submit_compute_exec_failure_post_copy_status, SubmitComputeExecFailurePostCopyStatus),
    AGXW_D32(submit_compute_exec_failure_source_nonzero_words, SubmitComputeExecFailureSourceNonzeroWords),
    AGXW_D32(submit_compute_exec_failure_shadow_nonzero_words, SubmitComputeExecFailureShadowNonzeroWords),
    AGXW_D32(submit_compute_exec_failure_post_nonzero_words, SubmitComputeExecFailurePostNonzeroWords),
    AGXW_D32(submit_compute_exec_failure_source_hash, SubmitComputeExecFailureSourceHash),
    AGXW_D32(submit_compute_exec_failure_shadow_hash, SubmitComputeExecFailureShadowHash),
    AGXW_D32(submit_compute_exec_failure_post_hash, SubmitComputeExecFailurePostHash),
    AGXW_D32(submit_compute_exec_failure_post_first_nonzero_word, SubmitComputeExecFailurePostFirstNonzeroWord),
    AGXW_D64(submit_compute_exec_failure_cdm_cursor, SubmitComputeExecFailureCdmCursor),
    AGXW_D64(submit_compute_exec_failure_cdm_end, SubmitComputeExecFailureCdmEnd),
    AGXW_D64(submit_compute_exec_failure_shadow_source_physical, SubmitComputeExecFailureShadowSourcePhysical),
    AGXW_D64(submit_compute_exec_failure_mapping_generation, SubmitComputeExecFailureMappingGeneration),
    AGXW_D64(submit_compute_exec_failure_direct_binding_generation, SubmitComputeExecFailureDirectBindingGeneration),
    AGXW_D64(submit_compute_exec_failure_pfn_conflict_generation, SubmitComputeExecFailurePfnConflictGeneration),
    AGXW_D64(submit_compute_exec_failure_shadow_generation, SubmitComputeExecFailureShadowGeneration),
    AGXW_A64(submit_compute_exec_failure_range_va, SubmitComputeExecFailureRangeVa, AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT),
    AGXW_A64(submit_compute_exec_failure_range_physical, SubmitComputeExecFailureRangePhysical, AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT),
    AGXW_A64(submit_compute_exec_failure_range_leaf, SubmitComputeExecFailureRangeLeaf, AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT),
    AGXW_A32(submit_compute_exec_failure_range_walk_status, SubmitComputeExecFailureRangeWalkStatus, AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT),
    AGXW_A32(submit_compute_exec_failure_range_shadow_status, SubmitComputeExecFailureRangeShadowStatus, AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT),
    AGXW_A32(submit_compute_exec_failure_range_direct_status, SubmitComputeExecFailureRangeDirectStatus, AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT),
    AGXW_A32(submit_compute_exec_failure_range_cache_class, SubmitComputeExecFailureRangeCacheClass, AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT),
    AGXW_A32(submit_compute_exec_failure_range_clean_covered, SubmitComputeExecFailureRangeCleanCovered, AGXW_COMPUTE_EXEC_FAILURE_RANGE_COUNT),
    AGXW_A32(submit_compute_exec_failure_cdm_words, SubmitComputeExecFailureCdmWords, 2u),
    AGXW_A32(submit_compute_exec_failure_pipeline_words, SubmitComputeExecFailurePipelineWords, AGXW_COMPUTE_DIAG_PIPELINE_WORDS),
    AGXW_A32(submit_compute_exec_failure_code_words, SubmitComputeExecFailureCodeWords, AGXW_COMPUTE_DIAG_CODE_WORDS),
    AGXW_A32(submit_compute_exec_failure_post_words, SubmitComputeExecFailurePostWords, AGXW_COMPUTE_DIAG_CODE_WORDS),
    AGXW_D64(submit_scratch_hit_count, SubmitScratchHitCount),
    AGXW_D64(submit_scratch_miss_count, SubmitScratchMissCount),
    AGXW_D64(display_seed_count, DisplaySeedCount),
    AGXW_D64(display_seed_pages, DisplaySeedPages),
    AGXW_D64(display_seed_failure_count, DisplaySeedFailureCount),
    AGXW_D32(display_seed_policy, TunableDisplaySeedPolicy),
    AGXW_D32(allocation_shadow_gate_high_water, AllocationShadowGateHighWater),
    AGXW_D32(display_vsync_legacy_enabled, DisplayVsyncLegacyEnabled),
    AGXW_D32(display_vsync_mpo_enabled, DisplayVsyncMpoEnabled),
    AGXW_D32(display_vsync_mpo2_enabled, DisplayVsyncMpo2Enabled),
    AGXW_D32(queue_destroy_live_records, QueueDestroyLiveRecords),
    AGXW_D32(queue_destroy_prepared_record, QueueDestroyPreparedRecord),
    AGXW_D32(queue_destroy_pending_commands, QueueDestroyPendingCommands),
    AGXW_D32(submit_walk_fail_site, SubmitDiagWalkFailSite),
    AGXW_D32(submit_walk_fail_vm, SubmitDiagWalkFailVm),
    AGXW_D32(submit_walk_fail_va_low, SubmitDiagWalkFailVaLow),
    AGXW_D32(display_blt_flip_queued, DisplayBltFlipQueuedCount),
    AGXW_D32(display_blt_flip_no_slot, DisplayBltFlipNoSlotCount),
    AGXW_D32(display_blt_flip_refused, DisplayBltFlipRefusedCount),
    AGXW_D32(alias_byte_or, AliasByteOr),
    AGXW_D32(alias_pages_sampled, AliasPagesSampled),
    AGXW_D32(alias_pages_nonzero, AliasPagesNonZero),
    AGXW_D32(alias_refresh_ok, AliasRefreshOk),
    AGXW_D32(alias_refresh_skipped_dirty, AliasRefreshSkippedDirty),
    AGXW_D32(alias_refresh_failed, AliasRefreshFailed),
    AGXW_D32(flip_alloc_width, FlipAllocWidth),
    AGXW_D32(flip_alloc_height, FlipAllocHeight),
    AGXW_D32(flip_alloc_format, FlipAllocFormat),
    AGXW_D32(flip_alloc_size_low, FlipAllocSizeLow),
    AGXW_D32(flip_alloc_size_high, FlipAllocSizeHigh),
    AGXW_D32(display_compat_copy_skipped, DisplayCompatCopySkippedCount),
    AGXW_D32(cdd_vm_translate_mask, CddVmTranslateMask),
    AGXW_D32(cdd_vm_content_mask, CddVmContentMask),
    AGXW_D32(cdd_vm_used, CddVmSweepUsedVm),
    AGXW_D32(display_scanout_fallback_backed, DisplayScanoutFallbackBacked),
    AGXW_D32(display_fallback_resync_count, DisplayFallbackResyncCount),
    AGXW_D32(display_fallback_resync_failures, DisplayFallbackResyncFailures),
    AGXW_D32(flip_alloc_shadow_pages, FlipAllocShadowPages),
    AGXW_D32(alias_mirror_byte_or, AliasMirrorByteOr),
    AGXW_D32(mpo_check_count, MpoCheckCount),
    AGXW_D32(mpo_check_supported_count, MpoCheckSupportedCount),
    AGXW_D32(mpo_check_last_reject, MpoCheckLastReject),
    AGXW_D32(mpo_set_address_count, MpoSetAddressCount),
    AGXW_D32(mpo_check21_count, MpoCheck21Count),
    AGXW_D32(mpo_set_address21_count, MpoSetAddress21Count),
    AGXW_D32(display_scanout_stride, DisplayScanoutLastStride),
    AGXW_D32(reserved_v89_tail, DisplayMpoTypedNotifyCount),
    AGXW_D32(mpo_flip_policy, TunableMpoAllowFlip),
    AGXW_D32(control_interrupt_last_type, ControlInterruptLastType),
    AGXW_D32(control_interrupt_last_enable, ControlInterruptLastEnable),
    AGXW_D32(control_interrupt_refused_count, ControlInterruptRefusedCount),
    AGXW_D32(control_interrupt_vsync_disable_count, ControlInterruptVsyncDisableCount),
    AGXW_D32(reserved_v90_tail, DisplayMpoTypedNotifyFailureCount),
    AGXW_D32(cdd_alias_map_fail_page, CddAliasMapFailPage),
    AGXW_D32(cdd_alias_map_fail_site, CddAliasMapFailSite),
    AGXW_D32(create_shareable_count, CreateShareableCount),
    AGXW_D32(create_scanout_candidate_count, CreateScanoutCandidateCount),
    AGXW_D32(create_scanout_donor_count, CreateScanoutDonorCount),
    AGXW_D32(create_adopt_content_count, CreateAdoptContentCount),
    AGXW_D32(create_primary_count, CreatePrimaryCount),
    AGXW_D32(alias_map_null_unbound, AliasMapNullUnbound),
    AGXW_D32(create_scanout_donor_attempts, CreateScanoutDonorAttemptCount),
    AGXW_D32(create_adopt_attempts, CreateAdoptAttemptCount),
    AGXW_D32(display_scanout_reference_kind, DisplayScanoutReferenceKind),
    AGXW_D32(fullscreen_render_count, FullscreenRenderCount),
    AGXW_D32(fullscreen_render_generation, FullscreenRenderGeneration),
    AGXW_D32(fullscreen_render_width, FullscreenRenderWidth),
    AGXW_D32(fullscreen_render_height, FullscreenRenderHeight),
    AGXW_D32(fullscreen_render_target_dva_low, FullscreenRenderTargetDvaLow),
    AGXW_D32(fullscreen_render_target_dva_high, FullscreenRenderTargetDvaHigh),
    AGXW_D32(fullscreen_render_target_pa_low, FullscreenRenderTargetPaLow),
    AGXW_D32(fullscreen_render_target_pa_high, FullscreenRenderTargetPaHigh),
    AGXW_D32(fullscreen_render_target_walk_status, FullscreenRenderTargetWalkStatus),
    AGXW_D32(fullscreen_render_event_count, FullscreenRenderEventCount),
    AGXW_MEM(fullscreen_render_events, FullscreenRenderEvents),
    AGXW_D32(scanout_event_count, ScanoutEventCount),
    AGXW_MEM(scanout_events, ScanoutEvents),
    AGXW_D32(scanout_writeback_sample_pages, ScanoutWritebackSamplePages),
    AGXW_D32(scanout_writeback_nonzero_pages, ScanoutWritebackNonzeroPages),
    AGXW_D32(scanout_writeback_byte_or, ScanoutWritebackByteOr),
    AGXW_D32(scanout_writeback_last_page_or, ScanoutWritebackLastPageOr),
    AGXW_D32(mailbox_drain_fail_status, MailboxDrainFailStatus),
    AGXW_D32(completion_drain_not_ready_count, CompletionDrainNotReadyCount),
    AGXW_D32(completion_drain_not_ready_streak, CompletionDrainNotReadyStreak),
    AGXW_P64(firmware_status_physical, FirmwareStatusPhysicalLatched),
    AGXW_D32(tdr_fence_census_outstanding, TdrFenceCensusOutstanding),
    AGXW_D32(tdr_fence_census_notify_in_progress, TdrFenceCensusNotifyInProgress),
    AGXW_D32(tdr_fence_census_oldest_slot, TdrFenceCensusOldestSlot),
    AGXW_D32(tdr_fence_census_oldest_fence, TdrFenceCensusOldestFence),
    AGXW_D32(tdr_fence_census_oldest_queue, TdrFenceCensusOldestQueue),
    AGXW_D32(tdr_fence_census_oldest_token_low, TdrFenceCensusOldestTokenLow),
    AGXW_D32(tdr_fence_census_oldest_token_high, TdrFenceCensusOldestTokenHigh),
    AGXW_D32(resubmission_completed_count, ResubmissionCompletedCount),
    AGXW_D32(resubmission_last_fence, ResubmissionLastFence),
    AGXW_D32(write_set_fault_count, WriteSetFaultCount),
    AGXW_D32(write_set_fault_last_flags, WriteSetFaultLastFlags),
    AGXW_D32(gate_fault_count, GateFaultCount),
    AGXW_D32(paging_unexpected_node_count, PagingUnexpectedNodeCount),
    AGXW_D32(paging_unexpected_node_last, PagingUnexpectedNodeLast),
    AGXW_D32(paging_unexpected_engine_last, PagingUnexpectedEngineLast),
    AGXW_D32(legacy_unexpected_shape_count, LegacyUnexpectedShapeCount),
    AGXW_D32(legacy_unexpected_shape_flags, LegacyUnexpectedShapeFlags),
    AGXW_D32(legacy_unexpected_shape_fence, LegacyUnexpectedShapeFence),
    AGXW_D32(completion_fault_reports, CompletionFaultReports),
    AGXW_D32(completion_first_fault_fence, CompletionFirstFaultFence),
    AGXW_D32(completion_first_fault_reason, CompletionFirstFaultReason),
    AGXW_D32(preempt_command_count, PreemptCommandCount),
    AGXW_D32(preempt_last_fence, PreemptLastFence),
    AGXW_D32(preempt_enqueue_refused, PreemptEnqueueRefused),
    AGXW_D32(tdr_preempt_depth, TdrPreemptDepth),
    AGXW_D32(tdr_preempt_head_fence, TdrPreemptHeadFence),
    AGXW_D32(query_engine_status_count, QueryEngineStatusCount),
    AGXW_D32(query_engine_status_last_responsive, QueryEngineStatusLastResponsive),
    AGXW_D32(preempt_immediate_attempts, PreemptImmediateAttempts),
    AGXW_D32(preempt_immediate_irql, PreemptImmediateIrql),
    AGXW_D32(preempt_immediate_accepted, PreemptImmediateAccepted),
    AGXW_D32(preempt_immediate_publishing, PreemptImmediatePublishing),
    AGXW_D32(preempt_immediate_legacy_depth, PreemptImmediateLegacyDepth),
    AGXW_D32(preempt_deferred_attempts, PreemptDeferredAttempts),
    AGXW_D32(preempt_deferred_can_acknowledge, PreemptDeferredCanAcknowledge),
    AGXW_D32(preempt_deferred_sync_status, PreemptDeferredSyncStatus),
    AGXW_D32(preempt_deferred_successes, PreemptDeferredSuccesses),
    AGXW_D32(completion_post_notify_marked, CompletionPostNotifyMarked),
    AGXW_D32(completion_post_notify_resume_attempts, CompletionPostNotifyResumeAttempts),
    AGXW_D32(completion_post_notify_retire_failures, CompletionPostNotifyRetireFailures),
    AGXW_D32(completion_post_notify_retire_status, CompletionPostNotifyRetireStatus),
    AGXW_D32(legacy_notify_enqueued, LegacyNotifyEnqueued),
    AGXW_D32(legacy_notify_refused, LegacyNotifyRefused),
    AGXW_D32(tdr_legacy_notify_depth, TdrLegacyNotifyDepth),
    AGXW_D32(tdr_legacy_notify_head_fence, TdrLegacyNotifyHeadFence),
    AGXW_D32(kick_send_attempts, KickSendAttempts),
    AGXW_D32(kick_send_timeouts, KickSendTimeouts),
    AGXW_D32(kick_send_failures, KickSendFailures),
    AGXW_D32(kick_send_not_ready, KickSendNotReady),
    AGXW_D32(mailbox_poisoned, MailboxPoisoned),
    AGXW_D32(mailbox_overflow, MailboxOverflow),
    AGXW_D32(firmware_down_first_site, FirmwareDownFirstSite),
    AGXW_D32(firmware_down_count, FirmwareDownCount),
    AGXW_D32(create_allocation_entry_reason, CreateAllocationEntryReason),
    AGXW_D32(submit_advisory_unmapped_count, SubmitDiagAdvisoryUnmappedCount),
    AGXW_D32(submit_walk_fail_va_high, SubmitDiagWalkFailVaHigh),
    AGXW_D32(queue_destroy_pending_events, QueueDestroyPendingEvents),
    AGXW_D32(submit_ddi_flags, SubmitDiagDdiFlags),
    AGXW_D32(submit_ddi_node, SubmitDiagDdiNode),
    AGXW_D32(submit_ddi_engine, SubmitDiagDdiEngine),
    AGXW_D32(submit_ddi_dma_size, SubmitDiagDdiDmaSize),
    AGXW_D32(submit_ddi_umd_private_size, SubmitDiagDdiUmdPrivateSize),
    AGXW_D32(submit_ddi_private_size, SubmitDiagDdiPrivateSize),
    AGXW_D32(submit_ddi_va_low, SubmitDiagDdiVaLow),
    AGXW_D32(submit_ddi_va_high, SubmitDiagDdiVaHigh),
    AGXW_D32(submit_ddi_context_low, SubmitDiagDdiContextLow),
    AGXW_D32(submit_ddi_context_high, SubmitDiagDdiContextHigh),
    AGXW_D32(legacy_submit_entry_count, LegacySubmitDiagEntryCount),
    AGXW_D32(legacy_submit_flags, LegacySubmitDiagFlags),
    AGXW_D32(legacy_submit_node, LegacySubmitDiagNode),
    AGXW_D32(legacy_submit_engine, LegacySubmitDiagEngine),
    AGXW_D32(legacy_submit_segment, LegacySubmitDiagSegment),
    AGXW_D32(legacy_submit_dma_size, LegacySubmitDiagDmaSize),
    AGXW_D32(legacy_submit_start, LegacySubmitDiagStart),
    AGXW_D32(legacy_submit_end, LegacySubmitDiagEnd),
    AGXW_D32(legacy_submit_private_size, LegacySubmitDiagPrivateSize),
    AGXW_D32(legacy_submit_private_start, LegacySubmitDiagPrivateStart),
    AGXW_D32(legacy_submit_private_end, LegacySubmitDiagPrivateEnd),
    AGXW_D32(legacy_submit_va_low, LegacySubmitDiagVaLow),
    AGXW_D32(legacy_submit_va_high, LegacySubmitDiagVaHigh),
    AGXW_D32(legacy_submit_physical_low, LegacySubmitDiagPhysicalLow),
    AGXW_D32(legacy_submit_physical_high, LegacySubmitDiagPhysicalHigh),
    AGXW_D32(legacy_submit_context_low, LegacySubmitDiagContextLow),
    AGXW_D32(legacy_submit_context_high, LegacySubmitDiagContextHigh),
    AGXW_D32(legacy_submit_fence, LegacySubmitDiagFence),
    AGXW_D32(submit_dma_vm_id, SubmitDiagDmaVmId),
    AGXW_D32(submit_dma_fetch_status, SubmitDiagDmaFetchStatus),
    AGXW_D32(submit_dma_walk_status, SubmitDiagDmaWalkStatus),
    AGXW_D32(submit_dma_path_status, SubmitDiagDmaPathStatus),
    AGXW_D32(submit_dma_failure_va_low, SubmitDiagDmaFailureVaLow),
    AGXW_D32(submit_dma_failure_va_high, SubmitDiagDmaFailureVaHigh),
    AGXW_D32(submit_dma_ttbr0_low, SubmitDiagDmaTtbr0Low),
    AGXW_D32(submit_dma_ttbr0_high, SubmitDiagDmaTtbr0High),
    AGXW_D32(submit_dma_ttbr1_low, SubmitDiagDmaTtbr1Low),
    AGXW_D32(submit_dma_ttbr1_high, SubmitDiagDmaTtbr1High),
    AGXW_D32(submit_dma_path_count, SubmitDiagDmaPathCount),
    AGXW_A32(submit_dma_path_pa_low, SubmitDiagDmaPathPaLow, 3u),
    AGXW_A32(submit_dma_path_pa_high, SubmitDiagDmaPathPaHigh, 3u),
    AGXW_A32(submit_dma_path_value_low, SubmitDiagDmaPathValueLow, 3u),
    AGXW_A32(submit_dma_path_value_high, SubmitDiagDmaPathValueHigh, 3u),
    AGXW_D32(submit_transport_attempts, SubmitTransportAttempts),
    AGXW_D32(submit_transport_status, SubmitTransportStatus),
    AGXW_D32(submit_transport_committed, SubmitTransportCommitted),
    AGXW_D32(submit_transport_irreversible, SubmitTransportIrreversible),
    AGXW_D32(submit_terminal_faulted, SubmitTerminalFaulted),
    AGXW_D32(submit_publish_status, SubmitPublishStatus),
    AGXW_D32(completion_notify_count, CompletionNotifyCount),
    AGXW_D32(completion_notify_succeeded, CompletionNotifySucceeded),
    AGXW_D32(completion_notify_fault, CompletionNotifyFault),
    AGXW_D32(completion_notify_fence, CompletionNotifyFence),
    AGXW_D32(completion_notify_interrupt_type, CompletionNotifyInterruptType),
    AGXW_D32(completion_notify_page_fault_flags, CompletionNotifyPageFaultFlags),
    AGXW_D32(completion_notify_status, CompletionNotifyStatus),
    AGXW_D32(tdr_deferred_abandon, TdrDeferredAbandon),
    AGXW_D32(completion_message_endpoint, CompletionMessageEndpoint),
    AGXW_D32(completion_message_payload_low, CompletionMessagePayloadLow),
    AGXW_D32(completion_message_payload_high, CompletionMessagePayloadHigh),
    AGXW_D32(completion_event_prepare_result, CompletionEventPrepareResult),
    AGXW_D32(completion_event_kind, CompletionEventKind),
    AGXW_D32(completion_event_timeout_counter, CompletionEventTimeoutCounter),
    AGXW_D32(completion_event_timeout_unk, CompletionEventTimeoutUnk),
    AGXW_D32(completion_event_timeout_slot, CompletionEventTimeoutSlot),
    AGXW_D32(completion_event_before_rptr, CompletionEventBeforeRptr),
    AGXW_D32(completion_event_before_wptr, CompletionEventBeforeWptr),
    AGXW_D32(completion_event_action_count, CompletionEventActionCount),
    AGXW_D32(completion_event_action_token_low, CompletionEventActionTokenLow),
    AGXW_D32(completion_event_action_token_high, CompletionEventActionTokenHigh),
    AGXW_D32(completion_progress_status, CompletionProgressStatus),
    AGXW_D32(completion_progress_queue_id, CompletionProgressQueueId),
    AGXW_D32(completion_progress_queue_generation, CompletionProgressQueueGeneration),
    AGXW_D32(completion_progress_priority, CompletionProgressPriority),
    AGXW_A32(completion_pipe_channel_rptr, CompletionPipeChannelRptr, NTASI_AGX_QUEUE_PIPE_COUNT),
    AGXW_A32(completion_pipe_channel_wptr, CompletionPipeChannelWptr, NTASI_AGX_QUEUE_PIPE_COUNT),
    AGXW_A32(completion_work_queue_doneptr, CompletionWorkQueueDoneptr, NTASI_AGX_QUEUE_PIPE_COUNT),
    AGXW_A32(completion_work_queue_rptr, CompletionWorkQueueRptr, NTASI_AGX_QUEUE_PIPE_COUNT),
    AGXW_A32(completion_work_queue_wptr, CompletionWorkQueueWptr, NTASI_AGX_QUEUE_PIPE_COUNT),
    AGXW_D32(submit_compute_helper_binary, SubmitComputeHelperBinary),
    AGXW_D32(submit_compute_helper_cfg, SubmitComputeHelperCfg),
    AGXW_D32(submit_compute_sampler_count, SubmitComputeSamplerCount),
    AGXW_D32(submit_compute_helper_data_low, SubmitComputeHelperDataLow),
    AGXW_D32(submit_compute_helper_data_high, SubmitComputeHelperDataHigh),
    AGXW_D32(submit_compute_sampler_heap_low, SubmitComputeSamplerHeapLow),
    AGXW_D32(submit_compute_sampler_heap_high, SubmitComputeSamplerHeapHigh),
    AGXW_D32(submit_compute_shader_dva_low, SubmitComputeShaderDvaLow),
    AGXW_D32(submit_compute_shader_dva_high, SubmitComputeShaderDvaHigh),
    AGXW_A32(submit_compute_pointer_dva_low, SubmitComputePointerDvaLow, AGXW_COMPUTE_DIAG_POINTER_COUNT),
    AGXW_A32(submit_compute_pointer_dva_high, SubmitComputePointerDvaHigh, AGXW_COMPUTE_DIAG_POINTER_COUNT),
    AGXW_A32(submit_compute_pointer_walk_status, SubmitComputePointerWalkStatus, AGXW_COMPUTE_DIAG_POINTER_COUNT),
    AGXW_A32(submit_compute_pointer_physical_low, SubmitComputePointerPhysicalLow, AGXW_COMPUTE_DIAG_POINTER_COUNT),
    AGXW_A32(submit_compute_pointer_physical_high, SubmitComputePointerPhysicalHigh, AGXW_COMPUTE_DIAG_POINTER_COUNT),
    AGXW_A32(submit_compute_work_head, SubmitComputeWorkHead, AGXW_COMPUTE_DIAG_WORK_HEAD_WORDS),
    AGXW_A32(submit_compute_work_tail, SubmitComputeWorkTail, AGXW_COMPUTE_DIAG_WORK_TAIL_WORDS),
    AGXW_A32(submit_compute_work_meta, SubmitComputeWorkMeta, AGXW_COMPUTE_DIAG_WORK_META_WORDS),
    AGXW_A32(submit_compute_micro_head, SubmitComputeMicroHead, AGXW_COMPUTE_DIAG_MICRO_HEAD_WORDS),
    AGXW_D32(submit_compute_pipeline_copy_status, SubmitComputePipelineCopyStatus),
    AGXW_A32(submit_compute_pipeline_word, SubmitComputePipelineWord, AGXW_COMPUTE_DIAG_PIPELINE_WORDS),
    AGXW_D32(submit_compute_code_offset, SubmitComputeCodeOffset),
    AGXW_D32(submit_compute_code_dva_low, SubmitComputeCodeDvaLow),
    AGXW_D32(submit_compute_code_dva_high, SubmitComputeCodeDvaHigh),
    AGXW_D32(submit_compute_code_walk_status, SubmitComputeCodeWalkStatus),
    AGXW_D32(submit_compute_code_physical_low, SubmitComputeCodePhysicalLow),
    AGXW_D32(submit_compute_code_physical_high, SubmitComputeCodePhysicalHigh),
    AGXW_D32(submit_compute_code_copy_status, SubmitComputeCodeCopyStatus),
    AGXW_D32(submit_compute_code_nonzero_words, SubmitComputeCodeNonzeroWords),
    AGXW_A32(submit_compute_code_word, SubmitComputeCodeWord, AGXW_COMPUTE_DIAG_CODE_WORDS),
    AGXW_D32(context_destroy_entry_count, ContextDestroyEntryCount),
    AGXW_D32(context_destroy_success_count, ContextDestroySuccessCount),
    AGXW_D32(context_destroy_failure_count, ContextDestroyFailureCount),
    AGXW_D32(context_destroy_last_status, ContextDestroyLastStatus),
    AGXW_D32(context_destroy_last_backend_status, ContextDestroyLastBackendStatus),
    AGXW_D32(context_destroy_last_result, ContextDestroyLastResult),
    AGXW_D32(device_destroy_entry_count, DeviceDestroyEntryCount),
    AGXW_D32(device_destroy_success_count, DeviceDestroySuccessCount),
    AGXW_D32(device_destroy_failure_count, DeviceDestroyFailureCount),
    AGXW_D32(device_destroy_last_status, DeviceDestroyLastStatus),
    AGXW_D32(device_destroy_last_detail, DeviceDestroyLastDetail),
    AGXW_D32(device_destroy_last_vm_result, DeviceDestroyLastVmResult),
    AGXW_D32(device_destroy_last_backend_status, DeviceDestroyLastBackendStatus),
    AGXW_D32(process_destroy_entry_count, ProcessDestroyEntryCount),
    AGXW_D32(process_destroy_success_count, ProcessDestroySuccessCount),
    AGXW_D32(process_destroy_failure_count, ProcessDestroyFailureCount),
    AGXW_D32(process_destroy_last_status, ProcessDestroyLastStatus),
    AGXW_D32(process_destroy_last_detail, ProcessDestroyLastDetail),
    AGXW_P32(vm_live_count, VmTable.live_count),
    AGXW_P32(context_live_count, ContextTable.live_count),
    AGXW_D32(queue_destroy_entry_count, QueueDestroyEntryCount),
    AGXW_D32(queue_destroy_success_count, QueueDestroySuccessCount),
    AGXW_D32(queue_destroy_failure_count, QueueDestroyFailureCount),
    AGXW_D32(queue_destroy_last_context_id, QueueDestroyLastContextId),
    AGXW_D32(queue_destroy_last_stage, QueueDestroyLastStage),
    AGXW_D32(queue_destroy_last_status, QueueDestroyLastStatus),
    AGXW_D32(render_generation, SubmitRenderGeneration),
    AGXW_D32(render_vm_id, SubmitRenderVmId),
    AGXW_D32(render_queue_id, SubmitRenderQueueId),
    AGXW_D32(render_pipe_mask, SubmitRenderPipeMask),
    AGXW_A32(render_event_slot, SubmitRenderEventSlot, 3u),
    AGXW_A32(render_start_stamp, SubmitRenderStartStamp, 3u),
    AGXW_A32(render_target_stamp, SubmitRenderTargetStamp, 3u),
    AGXW_D32(render_flags, SubmitRenderFlags),
    AGXW_D32(render_isp_zls_pixels, SubmitRenderIspZlsPixels),
    AGXW_D32(render_vdm_base_low, SubmitRenderVdmBaseLow),
    AGXW_D32(render_vdm_base_high, SubmitRenderVdmBaseHigh),
    AGXW_D32(render_vertex_helper_binary, SubmitRenderVertexHelperBinary),
    AGXW_D32(render_vertex_helper_cfg, SubmitRenderVertexHelperCfg),
    AGXW_D32(render_vertex_helper_data_low, SubmitRenderVertexHelperDataLow),
    AGXW_D32(render_vertex_helper_data_high, SubmitRenderVertexHelperDataHigh),
    AGXW_D32(render_fragment_helper_binary, SubmitRenderFragmentHelperBinary),
    AGXW_D32(render_fragment_helper_cfg, SubmitRenderFragmentHelperCfg),
    AGXW_D32(render_fragment_helper_data_low, SubmitRenderFragmentHelperDataLow),
    AGXW_D32(render_fragment_helper_data_high, SubmitRenderFragmentHelperDataHigh),
    AGXW_D32(render_bg_usc, SubmitRenderBgUsc),
    AGXW_D32(render_bg_rsrc_spec, SubmitRenderBgRsrcSpec),
    AGXW_D32(render_eot_usc, SubmitRenderEotUsc),
    AGXW_D32(render_eot_rsrc_spec, SubmitRenderEotRsrcSpec),
    AGXW_D32(render_partial_bg_usc, SubmitRenderPartialBgUsc),
    AGXW_D32(render_partial_bg_rsrc_spec, SubmitRenderPartialBgRsrcSpec),
    AGXW_D32(render_partial_eot_usc, SubmitRenderPartialEotUsc),
    AGXW_D32(render_partial_eot_rsrc_spec, SubmitRenderPartialEotRsrcSpec),
    AGXW_D32(render_depth_base_low, SubmitRenderDepthBaseLow),
    AGXW_D32(render_depth_base_high, SubmitRenderDepthBaseHigh),
    AGXW_D32(render_depth_stride, SubmitRenderDepthStride),
    AGXW_D32(render_stencil_base_low, SubmitRenderStencilBaseLow),
    AGXW_D32(render_stencil_base_high, SubmitRenderStencilBaseHigh),
    AGXW_D32(render_stencil_stride, SubmitRenderStencilStride),
    AGXW_D32(render_zls_ctrl_low, SubmitRenderZlsCtrlLow),
    AGXW_D32(render_zls_ctrl_high, SubmitRenderZlsCtrlHigh),
    AGXW_D32(render_width_px, SubmitRenderWidthPx),
    AGXW_D32(render_height_px, SubmitRenderHeightPx),
    AGXW_D32(render_layers, SubmitRenderLayers),
    AGXW_D32(render_samples, SubmitRenderSamples),
    AGXW_D32(render_sample_size_b, SubmitRenderSampleSizeB),
    AGXW_D32(render_usc_base_low, SubmitRenderUscBaseLow),
    AGXW_D32(render_usc_base_high, SubmitRenderUscBaseHigh),
    AGXW_D32(render_tvb_block_count, SubmitRenderTvbBlockCount),
    AGXW_D32(render_clustering, SubmitRenderClustering),
    AGXW_D32(render_tile_count, SubmitRenderTileCount),
    AGXW_D32(render_tiles_x, SubmitRenderTilesX),
    AGXW_D32(render_tiles_y, SubmitRenderTilesY),
    AGXW_A32(render_pointer_dva_low, SubmitRenderPointerDvaLow, AGXW_RENDER_DIAG_POINTER_COUNT),
    AGXW_A32(render_pointer_dva_high, SubmitRenderPointerDvaHigh, AGXW_RENDER_DIAG_POINTER_COUNT),
    AGXW_A32(render_pointer_walk_status, SubmitRenderPointerWalkStatus, AGXW_RENDER_DIAG_POINTER_COUNT),
    AGXW_A32(render_pointer_physical_low, SubmitRenderPointerPhysicalLow, AGXW_RENDER_DIAG_POINTER_COUNT),
    AGXW_A32(render_pointer_physical_high, SubmitRenderPointerPhysicalHigh, AGXW_RENDER_DIAG_POINTER_COUNT),
    AGXW_D32(render_vdm_copy_status, SubmitRenderVdmCopyStatus),
    AGXW_A32(render_vdm_word, SubmitRenderVdmWord, AGXW_RENDER_DIAG_VDM_WORDS),
    AGXW_A32(render_zero_first_nonzero, SubmitRenderZeroFirstNonzero, AGXW_RENDER_DIAG_ZERO_ROLE_COUNT),
    AGXW_D32(render_vertex_work_dva_low, SubmitRenderVertexWorkDvaLow),
    AGXW_D32(render_vertex_work_dva_high, SubmitRenderVertexWorkDvaHigh),
    AGXW_D32(render_fragment_work_dva_low, SubmitRenderFragmentWorkDvaLow),
    AGXW_D32(render_fragment_work_dva_high, SubmitRenderFragmentWorkDvaHigh),
    AGXW_A32(render_vertex_work_head, SubmitRenderVertexWorkHead, AGXW_RENDER_DIAG_WORK_HEAD_WORDS),
    AGXW_A32(render_fragment_work_head, SubmitRenderFragmentWorkHead, AGXW_RENDER_DIAG_WORK_HEAD_WORDS),
    AGXW_A32(render_vertex_micro_head, SubmitRenderVertexMicroHead, AGXW_RENDER_DIAG_MICRO_HEAD_WORDS),
    AGXW_A32(render_fragment_micro_head, SubmitRenderFragmentMicroHead, AGXW_RENDER_DIAG_MICRO_HEAD_WORDS),
    AGXW_A32(render_block_dva_low, SubmitRenderBlockDvaLow, AGXW_RENDER_DIAG_BLOCK_COUNT),
    AGXW_A32(render_block_dva_high, SubmitRenderBlockDvaHigh, AGXW_RENDER_DIAG_BLOCK_COUNT),
    AGXW_A32(render_block_walk_status, SubmitRenderBlockWalkStatus, AGXW_RENDER_DIAG_BLOCK_COUNT),
    AGXW_A32(render_block_physical_low, SubmitRenderBlockPhysicalLow, AGXW_RENDER_DIAG_BLOCK_COUNT),
    AGXW_A32(render_block_physical_high, SubmitRenderBlockPhysicalHigh, AGXW_RENDER_DIAG_BLOCK_COUNT),
    AGXW_A32(render_block_leaf_low, SubmitRenderBlockLeafLow, AGXW_RENDER_DIAG_BLOCK_COUNT),
    AGXW_A32(render_block_leaf_high, SubmitRenderBlockLeafHigh, AGXW_RENDER_DIAG_BLOCK_COUNT),
    AGXW_A32(render_block_copy_status, SubmitRenderBlockCopyStatus, AGXW_RENDER_DIAG_BLOCK_COUNT),
    AGXW_A32(render_block_declared_words, SubmitRenderBlockDeclaredWords, AGXW_RENDER_DIAG_BLOCK_COUNT),
    AGXW_A32(render_block_word, SubmitRenderBlockWord, AGXW_RENDER_DIAG_BLOCK_COUNT * AGXW_RENDER_DIAG_BLOCK_WORDS),
    AGXW_D32(render_post_generation, SubmitRenderPostGeneration),
    AGXW_A32(render_post_size_low, SubmitRenderPostSizeLow, AGXW_RENDER_DIAG_POST_ROLE_COUNT),
    AGXW_A32(render_post_size_high, SubmitRenderPostSizeHigh, AGXW_RENDER_DIAG_POST_ROLE_COUNT),
    AGXW_A32(render_post_nonzero_words, SubmitRenderPostNonzeroWords, AGXW_RENDER_DIAG_POST_ROLE_COUNT),
    AGXW_A32(render_post_first_nonzero, SubmitRenderPostFirstNonzero, AGXW_RENDER_DIAG_POST_ROLE_COUNT),
    AGXW_A32(render_post_last_nonzero, SubmitRenderPostLastNonzero, AGXW_RENDER_DIAG_POST_ROLE_COUNT),
    AGXW_A32(render_post_xor, SubmitRenderPostXor, AGXW_RENDER_DIAG_POST_ROLE_COUNT),
    AGXW_A32(render_post_hash, SubmitRenderPostHash, AGXW_RENDER_DIAG_POST_ROLE_COUNT),
    AGXW_D32(render_fragment_attachment_count, SubmitRenderFragmentAttachmentCount),
    AGXW_D32(render_fragment_attachment_dva_low, SubmitRenderFragmentAttachmentDvaLow),
    AGXW_D32(render_fragment_attachment_dva_high, SubmitRenderFragmentAttachmentDvaHigh),
    AGXW_D32(render_fragment_attachment_cache_lines, SubmitRenderFragmentAttachmentCacheLines),
    AGXW_D32(render_fragment_attachment_flags, SubmitRenderFragmentAttachmentFlags),
    AGXW_D32(render_fragment_attachment_walk_status, SubmitRenderFragmentAttachmentWalkStatus),
    AGXW_D32(render_fragment_attachment_physical_low, SubmitRenderFragmentAttachmentPhysicalLow),
    AGXW_D32(render_fragment_attachment_physical_high, SubmitRenderFragmentAttachmentPhysicalHigh),
    AGXW_D32(render_fragment_attachment_leaf_low, SubmitRenderFragmentAttachmentLeafLow),
    AGXW_D32(render_fragment_attachment_leaf_high, SubmitRenderFragmentAttachmentLeafHigh),
    AGXW_D32(render_fragment_attachment_copy_status, SubmitRenderFragmentAttachmentCopyStatus),
    AGXW_A32(render_fragment_attachment_word, SubmitRenderFragmentAttachmentWord, AGXW_RENDER_DIAG_ATTACHMENT_WORDS),
    AGXW_D32(render_plan_command_index, SubmitRenderPlanCommandIndex),
    AGXW_D32(render_plan_explicit_barrier_mask, SubmitRenderPlanExplicitBarrierMask),
    AGXW_A32(render_plan_explicit_barrier_index, SubmitRenderPlanExplicitBarrierIndex, AGXW_RENDER_DIAG_BARRIER_KIND_COUNT),
    AGXW_A32(render_barrier_source_owner_queue, SubmitRenderBarrierSourceOwnerQueue, AGXW_RENDER_DIAG_BARRIER_KIND_COUNT),
    AGXW_A32(render_barrier_source_owner_generation, SubmitRenderBarrierSourceOwnerGeneration, AGXW_RENDER_DIAG_BARRIER_KIND_COUNT),
    AGXW_A32(render_barrier_source_pipe, SubmitRenderBarrierSourcePipe, AGXW_RENDER_DIAG_BARRIER_KIND_COUNT),
    AGXW_A32(render_barrier_source_slot, SubmitRenderBarrierSourceSlot, AGXW_RENDER_DIAG_BARRIER_KIND_COUNT),
    AGXW_A32(render_barrier_source_target_stamp, SubmitRenderBarrierSourceTargetStamp, AGXW_RENDER_DIAG_BARRIER_KIND_COUNT),
    AGXW_A32(render_barrier_source_stamp_status, SubmitRenderBarrierSourceStampStatus, AGXW_RENDER_DIAG_BARRIER_KIND_COUNT),
    AGXW_A32(render_barrier_source_driver_stamp, SubmitRenderBarrierSourceDriverStamp, AGXW_RENDER_DIAG_BARRIER_KIND_COUNT),
    AGXW_A32(render_barrier_source_firmware_stamp, SubmitRenderBarrierSourceFirmwareStamp, AGXW_RENDER_DIAG_BARRIER_KIND_COUNT),
    AGXW_A32(render_barrier_destination_pipe, SubmitRenderBarrierDestinationPipe, AGXW_RENDER_DIAG_BARRIER_KIND_COUNT),
    AGXW_A32(render_barrier_destination_slot, SubmitRenderBarrierDestinationSlot, AGXW_RENDER_DIAG_BARRIER_KIND_COUNT),
    AGXW_A32(render_barrier_destination_start_stamp, SubmitRenderBarrierDestinationStartStamp, AGXW_RENDER_DIAG_BARRIER_KIND_COUNT),
    AGXW_A32(render_barrier_destination_target_stamp, SubmitRenderBarrierDestinationTargetStamp, AGXW_RENDER_DIAG_BARRIER_KIND_COUNT),
    AGXW_A32(render_barrier_destination_barrier_stamp, SubmitRenderBarrierDestinationBarrierStamp, AGXW_RENDER_DIAG_BARRIER_KIND_COUNT),
    AGXW_D32(render_init_prediction_valid, SubmitRenderInitPredictionValid),
    AGXW_D32(render_init_predicted, SubmitRenderInitPredicted),
    AGXW_D32(render_init_actual_mask_low, SubmitRenderInitActualMaskLow),
    AGXW_D32(render_init_actual_mask_high, SubmitRenderInitActualMaskHigh),
    AGXW_D32(render_init_emitted, SubmitRenderInitEmitted),
    AGXW_A32(render_reserved_ring_count, SubmitRenderReservedRingCount, NTASI_AGX_QUEUE_PIPE_COUNT),
    AGXW_A32(render_materialized_ring_count, SubmitRenderMaterializedRingCount, NTASI_AGX_QUEUE_PIPE_COUNT),
    AGXW_A32(render_vertex_ring_role, SubmitRenderVertexRingRole, AGXW_RENDER_DIAG_VERTEX_RING_HEAD_COUNT),
    AGXW_A32(render_vertex_ring_dva_low, SubmitRenderVertexRingDvaLow, AGXW_RENDER_DIAG_VERTEX_RING_HEAD_COUNT),
    AGXW_A32(render_vertex_ring_dva_high, SubmitRenderVertexRingDvaHigh, AGXW_RENDER_DIAG_VERTEX_RING_HEAD_COUNT),
    AGXW_D32(render_scheduler_fence_low, SubmitRenderSchedulerFenceLow),
    AGXW_D32(render_scheduler_fence_high, SubmitRenderSchedulerFenceHigh),
    AGXW_D32(tdr_recovery_attempts, TdrInPlaceRecoveryAttempts),
    AGXW_D32(tdr_recovery_stage, TdrInPlaceRecoveryStage),
    AGXW_D32(tdr_recovery_status, TdrInPlaceRecoveryLastStatus),
    AGXW_D32(tdr_recovery_halt_count_entry_low, TdrInPlaceRecoveryHaltCountEntryLow),
    AGXW_D32(tdr_recovery_halt_count_entry_high, TdrInPlaceRecoveryHaltCountEntryHigh),
    AGXW_D32(tdr_recovery_halt_count_exit_low, TdrInPlaceRecoveryHaltCountExitLow),
    AGXW_D32(tdr_recovery_halt_count_exit_high, TdrInPlaceRecoveryHaltCountExitHigh),
    AGXW_D32(tdr_recovery_halted_at_entry, TdrInPlaceRecoveryHaltedAtEntry),
    AGXW_D32(tdr_recovery_poll_count, TdrInPlaceRecoveryPollCount),
    AGXW_D32(tdr_recovery_boundary_status, TdrInPlaceRecoveryBoundaryStatus),
    AGXW_D32(tdr_recovery_abandon_status, TdrInPlaceRecoveryAbandonStatus),
    AGXW_D32(tdr_recovery_event_discard_status, TdrInPlaceRecoveryEventDiscardStatus),
    AGXW_D32(tdr_recovery_queue_prepare_status, TdrInPlaceRecoveryQueuePrepareStatus),
    AGXW_D32(tdr_recovery_ready, TdrInPlaceRecoveryReadyObserved),
    AGXW_D32(tdr_recovery_successes, TdrInPlaceRecoverySuccesses),
    AGXW_D32(tdr_recovery_fallback_attempts, TdrRecoveryFallbackAttempts),
    AGXW_D32(tdr_recovery_fallback_successes, TdrRecoveryFallbackSuccesses),
    AGXW_D32(tdr_recovery_fallback_status, TdrRecoveryFallbackStatus),
    AGXW_D32(tdr_recovery_restart_status, TdrRecoveryRestartStatus),
    AGXW_D32(barrier_elision_attempt_count, SubmitBarrierElisionAttemptCount),
    AGXW_D32(barrier_elision_count, SubmitBarrierElisionCount),
    AGXW_D32(barrier_elision_original_mask, SubmitBarrierElisionOriginalMask),
    AGXW_D32(barrier_elision_post_mask, SubmitBarrierElisionPostMask),
    AGXW_D32(barrier_elision_last_reason, SubmitBarrierElisionLastReason),
    AGXW_D32(barrier_elision_last_command_index, SubmitBarrierElisionLastCommandIndex),
    AGXW_D32(barrier_elision_last_kind, SubmitBarrierElisionLastKind),
    AGXW_D32(barrier_elision_source_queue, SubmitBarrierElisionSourceQueue),
    AGXW_D32(barrier_elision_source_generation, SubmitBarrierElisionSourceGeneration),
    AGXW_D32(barrier_elision_source_pipe, SubmitBarrierElisionSourcePipe),
    AGXW_D32(barrier_elision_source_slot, SubmitBarrierElisionSourceSlot),
    AGXW_D32(barrier_elision_source_target_stamp, SubmitBarrierElisionSourceTargetStamp),
    AGXW_D32(barrier_elision_source_driver_stamp, SubmitBarrierElisionSourceDriverStamp),
    AGXW_D32(barrier_elision_source_firmware_stamp, SubmitBarrierElisionSourceFirmwareStamp),
    AGXW_D32(barrier_elision_source_token_low, SubmitBarrierElisionSourceTokenLow),
    AGXW_D32(barrier_elision_source_token_high, SubmitBarrierElisionSourceTokenHigh),
    AGXW_D32(barrier_elision_source_scheduler_fence, SubmitBarrierElisionSourceSchedulerFence),
    AGXW_D32(render_tdr_generation, SubmitRenderTdrGeneration),
    AGXW_D32(render_tdr_fragment_micro_dva_low, SubmitRenderTdrFragmentMicroDvaLow),
    AGXW_D32(render_tdr_fragment_micro_dva_high, SubmitRenderTdrFragmentMicroDvaHigh),
    AGXW_D32(render_tdr_progress_status, SubmitRenderTdrProgressStatus),
    AGXW_D32(render_tdr_fragment_work_copy_status, SubmitRenderTdrFragmentWorkCopyStatus),
    AGXW_A32(render_tdr_fragment_work_tail, SubmitRenderTdrFragmentWorkTail, AGXW_RENDER_TDR_FRAGMENT_WORK_TAIL_WORDS),
    AGXW_D32(render_tdr_fragment_attachment_copy_status, SubmitRenderTdrFragmentAttachmentCopyStatus),
    AGXW_A32(render_tdr_fragment_attachment_word, SubmitRenderTdrFragmentAttachmentWord, AGXW_RENDER_TDR_FRAGMENT_ATTACHMENT_WORDS),
    AGXW_D32(render_tdr_fragment_count_copy_status, SubmitRenderTdrFragmentCountCopyStatus),
    AGXW_D32(render_tdr_fragment_count, SubmitRenderTdrFragmentCount),
    AGXW_D32(render_tdr_fragment_finalize_copy_status, SubmitRenderTdrFragmentFinalizeCopyStatus),
    AGXW_D32(render_tdr_fragment_finalize_has_attachments, SubmitRenderTdrFragmentFinalizeHasAttachments),
    AGXW_D32(render_tdr_fragment_work_dva_low, SubmitRenderTdrFragmentWorkDvaLow),
    AGXW_D32(render_tdr_fragment_work_dva_high, SubmitRenderTdrFragmentWorkDvaHigh),
    AGXW_D32(render_tdr_retained_backing_count, SubmitRenderTdrRetainedBackingCount),
    AGXW_D32(pnp_stop_attempts, PnpStopAttempts),
    AGXW_D32(pnp_stop_successes, PnpStopSuccesses),
    AGXW_D32(pnp_restart_attempts, PnpRestartAttempts),
    AGXW_D32(pnp_restart_successes, PnpRestartSuccesses),
    AGXW_D32(pnp_restart_status, PnpRestartStatus),
    AGXW_D32(lifecycle_restart_stage, LifecycleRestartStage),
    AGXW_D32(lifecycle_restart_status, LifecycleRestartStatus),
    AGXW_D32(lifecycle_owner_mask, LifecycleOwnerMask),
    AGXW_D32(lifecycle_owner_polls, LifecycleOwnerPolls),
    AGXW_D32(hardware_completion_poll_work_requests, HardwareCompletionPollWorkRequestCount),
    AGXW_D32(hardware_completion_poll_work_enqueued, HardwareCompletionPollWorkEnqueueCount),
    AGXW_D32(hardware_completion_poll_work_coalesced, HardwareCompletionPollWorkCoalescedCount),
    AGXW_D32(hardware_completion_poll_work_queued, HardwareCompletionPollWorkQueued),
    AGXW_D32(hardware_completion_poll_work_followup, HardwareCompletionPollWorkFollowup),
    AGXW_D32(hardware_completion_poll_work_active, HardwareCompletionPollWorkActive),
    AGXW_D32(hardware_completion_poll_work_active_peak, HardwareCompletionPollWorkActivePeak),
    AGXW_D32(hardware_completion_poll_work_entries, HardwareCompletionPollWorkEntryCount),
    AGXW_D32(hardware_completion_poll_work_exits, HardwareCompletionPollWorkExitCount),
    AGXW_D32(hardware_completion_poll_work_last_status, HardwareCompletionPollWorkLastStatus),
    AGXW_D32(application_completion_drain_entries, ApplicationCompletionDrainEntryCount),
    AGXW_D32(application_completion_drain_owner_busy, ApplicationCompletionDrainOwnerBusyCount),
    AGXW_D32(application_completion_drain_owned, ApplicationCompletionDrainOwnedCount),
    AGXW_D32(application_completion_drain_exits, ApplicationCompletionDrainExitCount),
    AGXW_D32(scheduler_dpc_request_generation, SchedulerDpcRequestGeneration),
    AGXW_D32(scheduler_dpc_ack_generation, SchedulerDpcAckGeneration),
    AGXW_D32(scheduler_dpc_active, SchedulerDpcActive),
    AGXW_D32(scheduler_dpc_requests, SchedulerDpcRequestCount),
    AGXW_D32(scheduler_dpc_queue_attempts, SchedulerDpcQueueAttemptCount),
    AGXW_D32(scheduler_dpc_queue_successes, SchedulerDpcQueueSuccessCount),
    AGXW_D32(scheduler_dpc_queue_false, SchedulerDpcQueueFalseCount),
    AGXW_D32(scheduler_dpc_coalesced, SchedulerDpcCoalescedCount),
    AGXW_D32(scheduler_dpc_entries, SchedulerDpcEntryCount),
    AGXW_D32(scheduler_dpc_exits, SchedulerDpcExitCount),
    AGXW_D32(scheduler_dpc_notifies, SchedulerDpcNotifyCount),
    AGXW_D32(scheduler_dpc_reruns, SchedulerDpcRerunCount),
    AGXW_D32(scheduler_dpc_retry_attempts, SchedulerDpcRetryAttemptCount),
    AGXW_D32(scheduler_dpc_retry_queued, SchedulerDpcRetryQueuedCount),
    AGXW_D32(scheduler_dpc_retry_coalesced, SchedulerDpcRetryCoalescedCount),
    AGXW_D32(scheduler_dpc_retry_fires, SchedulerDpcRetryFireCount),
    AGXW_D32(cdd_present_entries, CddPresentEntryCount),
    AGXW_D32(cdd_present_blts, CddPresentBltCount),
    AGXW_D32(cdd_present_color_fills, CddPresentColorFillCount),
    AGXW_D32(cdd_present_packets_accepted, CddPresentPacketAcceptedCount),
    AGXW_D32(cdd_present_packets_executed, CddPresentPacketExecutedCount),
    AGXW_D32(cdd_present_failures, CddPresentFailureCount),
    AGXW_D32(cdd_present_last_status, CddPresentLastStatus),
    AGXW_D32(cdd_present_diagnostic_refreshes, CddPresentDiagnosticRefreshCount),
    AGXW_D32(cdd_present_diagnostic_refresh_status, CddPresentDiagnosticRefreshStatus),
    AGXW_D32(cdd_present_last_reject_reason, CddPresentLastRejectReason),
    AGXW_D32(cdd_present_last_flags, CddPresentLastFlags),
    AGXW_D32(cdd_present_last_context_flags, CddPresentLastContextFlags),
    AGXW_D32(cdd_present_last_source_shape, CddPresentLastSourceShape),
    AGXW_D32(cdd_present_last_destination_shape, CddPresentLastDestinationShape),
    AGXW_D32(cdd_present_last_num_src_allocations, CddPresentLastNumSrcAllocations),
    AGXW_D32(cdd_present_last_num_dst_allocations, CddPresentLastNumDstAllocations),
    AGXW_D32(cdd_present_last_subrect_count, CddPresentLastSubRectCount),
    AGXW_D32(cdd_present_last_multipass_offset, CddPresentLastMultipassOffset),
    AGXW_D32(cdd_present_execute_stage, CddPresentExecuteStage),
    AGXW_D32(cdd_present_execute_raw_status, CddPresentExecuteRawStatus),
    AGXW_D32(cdd_present_execute_source_state, CddPresentExecuteSourceState),
    AGXW_D32(cdd_present_execute_destination_state, CddPresentExecuteDestinationState),
    AGXW_D32(cdd_present_execute_source_format, CddPresentExecuteSourceFormat),
    AGXW_D32(cdd_present_execute_destination_format, CddPresentExecuteDestinationFormat),
    AGXW_D32(cdd_present_execute_source_width, CddPresentExecuteSourceWidth),
    AGXW_D32(cdd_present_execute_source_height, CddPresentExecuteSourceHeight),
    AGXW_D32(cdd_present_execute_destination_width, CddPresentExecuteDestinationWidth),
    AGXW_D32(cdd_present_execute_destination_height, CddPresentExecuteDestinationHeight),
    AGXW_D32(cdd_present_execute_source_rect_width, CddPresentExecuteSourceRectWidth),
    AGXW_D32(cdd_present_execute_source_rect_height, CddPresentExecuteSourceRectHeight),
    AGXW_D32(cdd_present_execute_destination_rect_width, CddPresentExecuteDestinationRectWidth),
    AGXW_D32(cdd_present_execute_destination_rect_height, CddPresentExecuteDestinationRectHeight),
    AGXW_D32(cdd_present_execute_source_resolve_status, CddPresentExecuteSourceResolveStatus),
    AGXW_D32(cdd_present_execute_destination_resolve_status, CddPresentExecuteDestinationResolveStatus),
    AGXW_D32(display_flip_last_status, DisplayFlipLastStatus),
    AGXW_D32(display_get_or_map_attempts, DisplayGetOrMapAttemptCount),
    AGXW_D32(display_get_or_map_last_status, DisplayGetOrMapLastStatus),
    AGXW_D32(display_get_or_map_last_stage, DisplayGetOrMapLastStage),
    AGXW_D32(display_map_scanout_attempts, DisplayMapScanoutAttemptCount),
    AGXW_D32(display_map_scanout_last_status, DisplayMapScanoutLastStatus),
    AGXW_D32(display_map_scanout_last_stage, DisplayMapScanoutLastStage),
    AGXW_D32(display_compatibility_copy_attempts, DisplayCompatibilityCopyAttemptCount),
    AGXW_D32(display_compatibility_copy_successes, DisplayCompatibilityCopySuccessCount),
    AGXW_D32(display_compatibility_copy_last_stage, DisplayCompatibilityCopyLastStage),
    AGXW_D32(display_compatibility_copy_last_status, DisplayCompatibilityCopyLastStatus),
    AGXW_D32(display_compatibility_copy_last_page_index, DisplayCompatibilityCopyLastPageIndex),
    AGXW_D32(display_compatibility_copy_last_page_state, DisplayCompatibilityCopyLastPageState),
    AGXW_D32(display_compatibility_copy_last_source, DisplayCompatibilityCopyLastSource),
    AGXW_D32(display_compatibility_copy_last_length, DisplayCompatibilityCopyLastLength),
    AGXW_D32(set_root_calls, SetRootCalls),
    AGXW_D32(set_root_successes, SetRootSuccesses),
    AGXW_D32(set_root_failures, SetRootFailures),
    AGXW_D32(set_root_last_stage, SetRootLastStage),
    AGXW_D32(set_root_last_detail, SetRootLastDetail),
    AGXW_D32(set_root_context_low, SetRootContextLow),
    AGXW_D32(set_root_context_high, SetRootContextHigh),
    AGXW_D32(set_root_segment_id, SetRootSegmentId),
    AGXW_D32(set_root_offset_low, SetRootOffsetLow),
    AGXW_D32(set_root_offset_high, SetRootOffsetHigh),
    AGXW_D32(set_root_num_entries, SetRootNumEntries),
    AGXW_D32(set_root_vm_id, SetRootVmId),
    AGXW_D32(set_root_process_low, SetRootProcessLow),
    AGXW_D32(set_root_process_high, SetRootProcessHigh),
    AGXW_D32(set_root_desired_low, SetRootDesiredLow),
    AGXW_D32(set_root_desired_high, SetRootDesiredHigh),
    AGXW_D32(set_root_current_low, SetRootCurrentLow),
    AGXW_D32(set_root_current_high, SetRootCurrentHigh),
    AGXW_D32(set_root_resolved_low, SetRootResolvedLow),
    AGXW_D32(set_root_resolved_high, SetRootResolvedHigh),
    AGXW_D32(set_root_historical_match, SetRootHistoricalMatch),
    AGXW_D32(set_root_backend_result, SetRootBackendResult),
    AGXW_D32(set_root_platform_status, SetRootPlatformStatus),
    AGXW_D32(set_root_mapper_status, SetRootMapperStatus),
    AGXW_D32(set_root_context_kind, SetRootContextKind),
    AGXW_D32(set_root_device_low, SetRootDeviceLow),
    AGXW_D32(set_root_device_high, SetRootDeviceHigh),
    AGXW_D32(set_root_device_flags, SetRootDeviceFlags),
    AGXW_D32(cdd_source_resolve_allocation_pages, CddSourceResolveAllocationPages),
    AGXW_D32(cdd_source_resolve_mapping_matches, CddSourceResolveMappingMatches),
    AGXW_D32(cdd_source_resolve_mapped_pages, CddSourceResolveMappedPages),
    AGXW_D32(cdd_source_resolve_base_found, CddSourceResolveBaseFound),
    AGXW_D32(cdd_source_resolve_base_offset_pages, CddSourceResolveBaseOffsetPages),
    AGXW_D32(cdd_source_resolve_base_page_count, CddSourceResolveBasePageCount),
    AGXW_D32(cdd_source_resolve_contiguous_pages, CddSourceResolveContiguousPages),
    AGXW_D32(cdd_source_resolve_reject_partial, CddSourceResolveRejectPartial),
    AGXW_D32(cdd_source_resolve_reject_align, CddSourceResolveRejectAlign),
    AGXW_D32(cdd_source_resolve_reject_discontiguous, CddSourceResolveRejectDiscontiguous),
    AGXW_D32(cdd_fallback_fail_page_index, CddFallbackFailPageIndex),
    AGXW_D32(cdd_fallback_fail_predicate, CddFallbackFailPredicate),
    AGXW_D32(cdd_fallback_fail_like_count, CddFallbackFailLikeCount),
    AGXW_D32(cdd_fallback_fail_last_page, CddFallbackFailLastPage),
    AGXW_D32(cdd_fallback_scanned_pages, CddFallbackScannedPages),
    AGXW_D32(cdd_fallback_fail_record_state, CddFallbackFailRecordState),
    AGXW_D32(cdd_patch_call_count, CddPatchCallCount),
    AGXW_D32(cdd_patch_paging_count, CddPatchPagingCount),
    AGXW_D32(cdd_patch_record_null_count, CddPatchRecordNullCount),
    AGXW_D32(cdd_patch_reject_count, CddPatchRejectCount),
    AGXW_D32(cdd_patch_promoted_count, CddPatchPromotedCount),
    AGXW_D32(cdd_patch_last_patch_list_length, CddPatchLastPatchListLength),
    AGXW_D32(flip_present_entry, FlipPresentEntryCount),
    AGXW_D32(flip_present_ready, FlipPresentReadyCount),
    AGXW_D32(flip_present_reject, FlipPresentRejectCount),
    AGXW_D32(flip_present_reject_reason, FlipPresentLastRejectReason),
    AGXW_A32(isr_message_counts, IsrMessageCounts, 8u),
    AGXW_D32(isr_last_message, IsrLastMessage),
    AGXW_D32(isr_unclaimed_entries, IsrUnclaimedEntries),
    AGXW_D32(isr_last_gate_mask, IsrLastGateMask),
    AGXW_D32(isr_gated_entries, IsrGatedEntries),
    AGXW_D32(completion_poison_site, CompletionPoisonSite),
    AGXW_D32(completion_poison_status, CompletionPoisonStatus),
    AGXW_D32(cdd_source_va_low, CddSourceVaLow),
    AGXW_D32(cdd_source_va_high, CddSourceVaHigh),
    AGXW_D32(cdd_destination_va_low, CddDestinationVaLow),
    AGXW_D32(cdd_destination_va_high, CddDestinationVaHigh),
    AGXW_D32(cdd_va_copy_attempts, CddVaCopyAttempts),
    AGXW_D32(cdd_va_copy_successes, CddVaCopySuccesses),
    AGXW_D32(cdd_va_copy_last_status, CddVaCopyLastStatus),
    AGXW_D32(cdd_va_copy_failure_va_low, CddVaCopyFailureVaLow),
    AGXW_D32(cdd_va_copy_failure_va_high, CddVaCopyFailureVaHigh),
    AGXW_D32(cdd_va_copy_byte_or, CddVaCopyByteOr),
    AGXW_D32(cdd_va_copy_nonzero_pages, CddVaCopyNonZeroPages),
    AGXW_D32(cdd_va_copy_pages_copied, CddVaCopyPagesCopied),
    AGXW_D32(cdd_va_copy_first_nonzero_offset, CddVaCopyFirstNonZeroOffset),
    AGXW_D32(cdd_source_pitch, CddSourcePitch),
    AGXW_D32(cdd_destination_pitch, CddDestinationPitch),
    AGXW_D32(isr_entries, IsrEntries),
    AGXW_D32(isr_claims, IsrClaims),
    AGXW_D32(isr_display_claims, IsrDisplayClaims),
    AGXW_D32(isr_mailbox_messages, IsrMailboxMessages),
    AGXW_D32(display_callback_entry_count, DisplayCallbackEntryCount),
    AGXW_D32(display_callback_entry_pending_count, DisplayCallbackEntryPendingCount),
    AGXW_D32(display_callback_entry_no_pending_count, DisplayCallbackEntryNoPendingCount),
    AGXW_D32(display_callback_drop_count, DisplayCallbackDropCount),
    AGXW_D64(display_callback_enqueue_sequence, DisplayCompletionEnqueueSequence),
    AGXW_D64(display_callback_dequeue_sequence, DisplayCompletionDequeueSequence),
    AGXW_D32(display_completion_match_count, DisplayCompletionMatchCount),
    AGXW_D32(display_completion_no_pending_count, DisplayCompletionNoPendingCount),
    AGXW_D32(display_completion_token_mismatch_count, DisplayCompletionTokenMismatchCount),
    AGXW_D32(display_completion_uncorrelated_count, DisplayUncorrelatedCompletions),
    AGXW_D32(display_completion_overflow, DisplayCompletionOverflow),
    AGXW_D32(display_completion_first_mismatch_reason, DisplayCompletionFirstMismatchReason),
    AGXW_D32(display_completion_first_expected_token, DisplayCompletionFirstExpectedToken),
    AGXW_D32(display_completion_first_received_token, DisplayCompletionFirstReceivedToken),
    AGXW_D64(display_completion_first_pending_flip_generation, DisplayCompletionFirstPendingFlipGeneration),
    AGXW_D64(display_completion_first_received_completion_generation, DisplayCompletionFirstReceivedCompletionGeneration),
    AGXW_D32(display_worker_last_break_reason, DisplayWorkerLastBreakReason),
    AGXW_A32(display_worker_break_count, DisplayWorkerBreakCount, AGXW_DISPLAY_WORKER_BREAK_REASON_COUNT),
    AGXW_D32(display_set_address_calls, SetAddressTrace.SetAddressCalls),
    AGXW_D32(display_set_address_last_context_count, SetAddressTrace.SetAddressContextCount),
    AGXW_D32(display_set_address_last_flags, SetAddressTrace.SetAddressFlags),
    AGXW_D32(display_set_address_accepted_count, DisplaySetAddressAcceptedCount),
    AGXW_D32(display_set_address_rejected_count, DisplaySetAddressRejectedCount),
    AGXW_D32(display_set_address_last_reject_reason, SetAddressTrace.SetAddressRejectReason),
    AGXW_D32(display_set_address_last_status, SetAddressTrace.SetAddressStatus),
    AGXW_D64(display_set_address_last_accepted_generation, DisplaySetAddressAcceptedGeneration),
    AGXW_D32(vidpn_visibility_transition_count, VidPnVisibilityTransitionCount),
    AGXW_D32(vidpn_visibility_duplicate_count, VidPnVisibilityDuplicateCount),
    AGXW_D32(vidpn_visibility_event_count, VidPnVisibilityEventCount),
    AGXW_D32(mailbox_application_ring_high_water, MailboxApplicationRingHighWater),
    AGXW_D32(mailbox_application_drain_count, MailboxApplicationDrainCount),
    AGXW_D32(mailbox_application_drain_success_count, MailboxApplicationDrainSuccessCount),
    AGXW_D32(mailbox_application_drain_retry_count, MailboxApplicationDrainRetryCount),
    AGXW_D32(mailbox_application_drain_failure_count, MailboxApplicationDrainFailureCount),
    AGXW_D32(mailbox_worker_rerun_request_count, MailboxWorkerRerunRequestCount),
    AGXW_D32(mailbox_worker_retry_park_count, MailboxWorkerRetryParkCount),
    AGXW_D32(mailbox_worker_retry_arm_failure_count, MailboxWorkerRetryArmFailureCount),
    AGXW_D64(submit_read_set_reuse_samples, SubmitReadSetReuseSamples),
    AGXW_D64(submit_read_set_reuse_primed, SubmitReadSetReusePrimed),
    AGXW_D64(submit_read_set_logical_matches, SubmitReadSetLogicalMatches),
    AGXW_D64(submit_read_set_logical_changes, SubmitReadSetLogicalChanges),
    AGXW_D64(submit_read_set_backing_matches, SubmitReadSetBackingMatches),
    AGXW_D64(submit_read_set_backing_changes, SubmitReadSetBackingChanges),
    AGXW_D64(submit_read_set_repeated_ranges, SubmitReadSetRepeatedRanges),
    AGXW_D64(submit_read_set_repeated_pages, SubmitReadSetRepeatedPages),
    AGXW_D64(submit_read_set_repeated_direct_pages, SubmitReadSetRepeatedDirectPages),
    AGXW_D64(submit_read_set_repeated_shadow_pages, SubmitReadSetRepeatedShadowPages),
    AGXW_D64(submit_read_set_repeated_bytes, SubmitReadSetRepeatedBytes),
    AGXW_D64(submit_read_set_stable_backing_pages, SubmitReadSetStableBackingPages),
    AGXW_D64(submit_read_set_stable_backing_direct_pages, SubmitReadSetStableBackingDirectPages),
    AGXW_D64(submit_read_set_stable_backing_shadow_pages, SubmitReadSetStableBackingShadowPages),
    AGXW_D64(submit_read_set_max_logical_streak, SubmitReadSetMaxLogicalStreak),
    AGXW_D32(preempt_completion_tail_attempts, PreemptCompletionTailAttempts),
    AGXW_D32(preempt_completion_tail_publish_events, PreemptCompletionTailPublishEvents),
    AGXW_D32(preempt_completion_tail_published_count, PreemptCompletionTailPublishedCount),
    AGXW_D32(preempt_completion_tail_pending_after_publish, PreemptCompletionTailPendingAfterPublish),
    AGXW_D32(preempt_completion_tail_dpc_requests, PreemptCompletionTailDpcRequests),
    AGXW_D32(preempt_completion_tail_publish_before_dpc, PreemptCompletionTailPublishBeforeDpc),
    AGXW_D32(preempt_completion_tail_order_failures, PreemptCompletionTailOrderFailures),
    AGXW_D32(scheduler_worker_dispatches, SchedulerWorkerDispatches),
    AGXW_D32(scheduler_worker_legacy_published, SchedulerWorkerLegacyPublished),
    AGXW_D32(scheduler_worker_legacy_pending, SchedulerWorkerLegacyPending),
    AGXW_D32(scheduler_worker_preempt_published, SchedulerWorkerPreemptPublished),
    AGXW_D32(scheduler_worker_preempt_pending, SchedulerWorkerPreemptPending),
    AGXW_D32(scheduler_worker_dpc_requests, SchedulerWorkerDpcRequests),
    AGXW_D32(scheduler_worker_published_before_dpc, SchedulerWorkerPublishedBeforeDpc),
    AGXW_D32(scheduler_worker_order_failures, SchedulerWorkerOrderFailures),
    AGXW_A64(submit_perf_phase_calls, SubmitPerfPhaseCalls, AGXW_SUBMIT_PERF_PHASE_COUNT),
    AGXW_A64(submit_perf_phase_ticks, SubmitPerfPhaseTicks, AGXW_SUBMIT_PERF_PHASE_COUNT),
    AGXW_D64(submit_perf_device_lock_hold_segments, SubmitPerfDeviceLockHoldSegments),
    AGXW_D64(submit_perf_device_lock_hold_ticks, SubmitPerfDeviceLockHoldTicks),
    AGXW_D64(completion_perf_device_lock_wait_calls, CompletionPerfDeviceLockWaitCalls),
    AGXW_D64(completion_perf_device_lock_wait_ticks, CompletionPerfDeviceLockWaitTicks),
    AGXW_D64(completion_perf_device_lock_hold_calls, CompletionPerfDeviceLockHoldCalls),
    AGXW_D64(completion_perf_device_lock_hold_ticks, CompletionPerfDeviceLockHoldTicks),
    AGXW_D64(read_retention_release_calls, ReadRetentionReleaseCalls),
    AGXW_D64(read_retention_release_refs, ReadRetentionReleaseRefs),
    AGXW_D64(read_retention_release_slots, ReadRetentionReleaseSlots),
    AGXW_D64(read_retention_release_ticks, ReadRetentionReleaseTicks),
    AGXW_D64(materialize_core_calls, MaterializeCoreCalls),
    AGXW_D64(materialize_core_ticks, MaterializeCoreTicks),
    AGXW_D64(materialize_capture_calls, MaterializeCaptureCalls),
    AGXW_D64(materialize_capture_ticks, MaterializeCaptureTicks),
    AGXW_D64(materialize_validate_ticks, MaterializeValidateTicks),
    AGXW_D64(materialize_dry_run_ticks, MaterializeDryRunTicks),
    AGXW_D64(materialize_global_clear_ticks, MaterializeGlobalClearTicks),
    AGXW_D64(materialize_vm_clear_ticks, MaterializeVmClearTicks),
    AGXW_D64(materialize_write_run_ticks, MaterializeWriteRunTicks),
    AGXW_D64(materialize_global_clear_bytes, MaterializeGlobalClearBytes),
    AGXW_D64(materialize_vm_clear_bytes, MaterializeVmClearBytes),
    AGXW_D64(vm_shared_publish_calls, VmSharedPublishCalls),
    AGXW_D64(vm_shared_publish_bytes, VmSharedPublishBytes),
    AGXW_D64(vm_shared_publish_pages, VmSharedPublishPages),
    AGXW_D64(vm_private_clean_calls, VmPrivateCleanCalls),
    AGXW_D64(vm_private_clean_ticks, VmPrivateCleanTicks),
    AGXW_D64(vm_private_clean_bytes, VmPrivateCleanBytes),
    AGXW_D64(vm_private_clean_pages, VmPrivateCleanPages),
    AGXW_D64(vm_private_clean_runs, VmPrivateCleanRuns),
    AGXW_D64(vm_private_clean_fallback_pages, VmPrivateCleanFallbackPages),
    AGXW_A64(submit_backing_stage_calls, SubmitBackingStageCalls, AGXW_SUBMIT_BACKING_PERF_STAGE_COUNT),
    AGXW_A64(submit_backing_stage_ticks, SubmitBackingStageTicks, AGXW_SUBMIT_BACKING_PERF_STAGE_COUNT),
    AGXW_A64(final_sync_source_calls, FinalSyncSourceCalls, AGXW_FINAL_SYNC_PERF_SOURCE_COUNT),
    AGXW_A64(final_sync_source_ticks, FinalSyncSourceTicks, AGXW_FINAL_SYNC_PERF_SOURCE_COUNT),
    AGXW_D64(heap_reserve_calls, HeapReserveCalls),
    AGXW_D64(heap_reserve_node_scans, HeapReserveNodeScans),
    AGXW_D64(heap_reserve_gap_scans, HeapReserveGapScans),
    AGXW_D64(heap_reserve_free_slot_scans, HeapReserveFreeSlotScans),
    AGXW_D64(heap_firmware_flush_calls, HeapFirmwareFlushCalls),
    AGXW_D64(heap_firmware_flush_completions, HeapFirmwareFlushCompletions),
    AGXW_D64(heap_firmware_flush_ticks, HeapFirmwareFlushTicks),
    AGXW_D64(heap_firmware_flush_polls, HeapFirmwareFlushPolls),
    AGXW_D64(heap_firmware_flush_objects, HeapFirmwareFlushObjects),
    AGXW_D64(heap_firmware_flush_bytes, HeapFirmwareFlushBytes),
    AGXW_D64(final_sync_direct_candidate_pages, FinalSyncDirectCandidatePages),
    AGXW_D64(final_sync_direct_unique_pages, FinalSyncDirectUniquePages),
    AGXW_D64(final_sync_direct_duplicate_pages, FinalSyncDirectDuplicatePages),
    AGXW_D64(final_sync_direct_overflow_pages, FinalSyncDirectOverflowPages),
    AGXW_D64(read_retention_cache_lookups, ReadRetentionCacheLookups),
    AGXW_D64(read_retention_cache_hits, ReadRetentionCacheHits),
    AGXW_D64(read_retention_cache_misses, ReadRetentionCacheMisses),
    AGXW_D64(read_retention_cache_builds, ReadRetentionCacheBuilds),
    AGXW_D64(read_retention_cache_publishes, ReadRetentionCachePublishes),
    AGXW_D64(read_retention_cache_build_failures, ReadRetentionCacheBuildFailures),
    AGXW_D64(read_retention_cache_legacy_fallbacks, ReadRetentionCacheLegacyFallbacks),
    AGXW_D64(read_retention_cache_acquire_failures, ReadRetentionCacheAcquireFailures),
    AGXW_D64(read_retention_cache_hit_ranges, ReadRetentionCacheHitRanges),
    AGXW_D64(read_retention_cache_hit_pages, ReadRetentionCacheHitPages),
    AGXW_D64(read_retention_cache_hit_allocations, ReadRetentionCacheHitAllocations),
    AGXW_D64(read_retention_cache_invalidations, ReadRetentionCacheInvalidations),
    AGXW_D64(read_retention_cache_validation_retries, ReadRetentionCacheValidationRetries),
    AGXW_D64(auxiliary_rx_drain_calls, AuxiliaryRxDrainCalls),
    AGXW_D64(auxiliary_rx_empty_calls, AuxiliaryRxEmptyCalls),
    AGXW_D64(auxiliary_rx_fwlog_messages, AuxiliaryRxFwLogMessages),
    AGXW_D64(auxiliary_rx_ktrace_messages, AuxiliaryRxKTraceMessages),
    AGXW_D64(auxiliary_rx_stats_messages, AuxiliaryRxStatsMessages),
    AGXW_D32(auxiliary_rx_last_failure_status, AuxiliaryRxLastFailureStatus),
    AGXW_D32(auxiliary_rx_last_failure_channel, AuxiliaryRxLastFailureChannel),
    AGXW_D32(auxiliary_rx_last_failure_subchannel, AuxiliaryRxLastFailureSubchannel),
    AGXW_D32(auxiliary_rx_last_failure_rptr, AuxiliaryRxLastFailureRptr),
    AGXW_D32(auxiliary_rx_last_failure_wptr, AuxiliaryRxLastFailureWptr),
    AGXW_D32(preempt_timing_last_fence, PreemptTimingLastFence),
    AGXW_D32(preempt_timing_last_epoch, PreemptTimingLastEpoch),
    AGXW_D64(preempt_timing_command_qpc, PreemptTimingCommandQpc),
    AGXW_D64(preempt_timing_notify_qpc, PreemptTimingNotifyQpc),
    AGXW_D64(preempt_timing_dpc_ack_qpc, PreemptTimingDpcAckQpc),
    AGXW_D64(preempt_timing_retire_qpc, PreemptTimingRetireQpc),
    AGXW_D64(preempt_timing_max_notify_ticks, PreemptTimingMaxNotifyTicks),
    AGXW_D64(preempt_timing_max_retire_ticks, PreemptTimingMaxRetireTicks),
    AGXW_D64(tdr_reset_entry_qpc, TdrResetEntryQpc),
    AGXW_D64(last_gpu_completion_qpc, LastGpuCompletionQpc),
    AGXW_D64(direct_binding_registry_publish_pages, DirectBindingRegistryPublishPages),
    AGXW_D64(direct_binding_registry_remove_pages, DirectBindingRegistryRemovePages),
    AGXW_D64(direct_binding_registry_growths, DirectBindingRegistryGrowths),
    AGXW_D64(direct_binding_registry_publish_failures, DirectBindingRegistryPublishFailures),
    AGXW_D64(direct_binding_lookup_pages, DirectBindingLookupPages),
    AGXW_D64(direct_binding_lookup_writeback, DirectBindingLookupWriteback),
    AGXW_D64(direct_binding_lookup_write_combined, DirectBindingLookupWriteCombined),
    AGXW_D64(direct_binding_lookup_missing, DirectBindingLookupMissing),
    AGXW_D64(direct_binding_lookup_stale, DirectBindingLookupStale),
    AGXW_D64(direct_binding_lookup_conflicts, DirectBindingLookupConflicts),
    AGXW_D64(direct_binding_wc_publication_calls, DirectBindingWcPublicationCalls),
    AGXW_D64(direct_binding_wc_ordered_pages, DirectBindingWcOrderedPages),
    AGXW_D64(direct_binding_physical_dedup_pages, DirectBindingPhysicalDedupPages),
    AGXW_D64(allocation_shadow_copy_in_candidate_pages, AllocationShadowCopyInCandidatePages),
    AGXW_D64(allocation_shadow_copy_in_unique_pages, AllocationShadowCopyInUniquePages),
    AGXW_D64(allocation_shadow_copy_in_same_sync_skips, AllocationShadowCopyInSameSyncSkips),
    AGXW_D64(allocation_shadow_copy_in_same_sync_skip_bytes, AllocationShadowCopyInSameSyncSkipBytes),
    AGXW_D64(allocation_shadow_copy_epochs, AllocationShadowCopyEpochs),
    AGXW_D64(submit_uat_walk_cache_hits, SubmitUatWalkCacheHits),
    AGXW_D64(submit_uat_walk_cache_misses, SubmitUatWalkCacheMisses),
    AGXW_D64(submit_resolution_cache_epoch_stale, SubmitResolutionCacheEpochStale),
    AGXW_D64(submit_ownership_cache_hits, SubmitOwnershipCacheHits),
    AGXW_D64(submit_ownership_cache_misses, SubmitOwnershipCacheMisses),
    AGXW_D64(submit_ownership_cache_stale, SubmitOwnershipCacheStale),
    AGXW_D64(submit_ownership_cache_overflows, SubmitOwnershipCacheOverflows),
    AGXW_D64(submit_resolution_cache_bypass_pages, SubmitResolutionCacheBypassPages),
    AGXW_D64(submit_resolution_cache_epoch_restarts, SubmitResolutionCacheEpochRestarts),
    AGXW_D64(direct_binding_wc_local_publications, DirectBindingWcLocalPublications),
    AGXW_D64(direct_binding_wc_broadcast_publications, DirectBindingWcBroadcastPublications),
    AGXW_D64(submit_va_cache_hits, SubmitVaCacheHits),
    AGXW_D64(submit_va_cache_misses, SubmitVaCacheMisses),
    AGXW_D64(submit_va_cache_bypasses, SubmitVaCacheBypasses),
    AGXW_D64(submit_va_cache_publishes, SubmitVaCachePublishes),
    AGXW_D64(submit_va_cache_lookup_probes, SubmitVaCacheLookupProbes),
    AGXW_D64(submit_va_cache_publish_probes, SubmitVaCachePublishProbes),
    AGXW_D64(submit_va_cache_max_probe, SubmitVaCacheMaxProbe),
    AGXW_D64(submit_va_cache_lookup_probe_exhaustions, SubmitVaCacheLookupProbeExhaustions),
    AGXW_D64(submit_va_cache_publish_probe_exhaustions, SubmitVaCachePublishProbeExhaustions),
    AGXW_D64(submit_va_cache_load_rejects, SubmitVaCacheLoadRejects),
    AGXW_D64(submit_va_cache_cached_unmapped_hits, SubmitVaCacheCachedUnmappedHits),
    AGXW_D64(submit_va_cache_exact_walks, SubmitVaCacheExactWalks),
    AGXW_D64(submit_va_cache_direct_class_hits, SubmitVaCacheDirectClassHits),
    AGXW_D64(submit_va_cache_direct_class_misses, SubmitVaCacheDirectClassMisses),
    AGXW_D64(submit_va_cache_direct_class_bypasses, SubmitVaCacheDirectClassBypasses),
    AGXW_D64(submit_va_cache_direct_class_publishes, SubmitVaCacheDirectClassPublishes),
    AGXW_D64(submit_va_cache_direct_class_slot_validations, SubmitVaCacheDirectClassSlotValidations),
    AGXW_D64(submit_va_cache_exact_classifies, SubmitVaCacheExactClassifies),
    AGXW_D64(submit_va_cache_occupancy_high_water, SubmitVaCacheOccupancyHighWater),
    AGXW_D64(submit_va_cache_epoch_starts, SubmitVaCacheEpochStarts),
    AGXW_D64(submit_va_cache_epoch_ends, SubmitVaCacheEpochEnds),
    AGXW_D64(submit_va_cache_lock_restarts, SubmitVaCacheLockRestarts),
    AGXW_D64(wc_binding_certificate_lookups, WcBindingCertificateLookups),
    AGXW_D64(wc_binding_certificate_hits, WcBindingCertificateHits),
    AGXW_D64(wc_binding_certificate_misses, WcBindingCertificateMisses),
    AGXW_D64(wc_binding_certificate_publishes, WcBindingCertificatePublishes),
    AGXW_D64(wc_binding_certificate_publish_failures, WcBindingCertificatePublishFailures),
    AGXW_D64(wc_binding_certificate_invalidations, WcBindingCertificateInvalidations),
    AGXW_D64(wc_binding_certificate_hit_ranges, WcBindingCertificateHitRanges),
    AGXW_D64(wc_binding_certificate_hit_pages, WcBindingCertificateHitPages),
    AGXW_D64(wc_binding_certificate_uat_epoch_misses, WcBindingCertificateUatEpochMisses),
    AGXW_D64(wc_binding_certificate_binding_epoch_misses, WcBindingCertificateBindingEpochMisses),
    AGXW_D64(wc_binding_certificate_range_misses, WcBindingCertificateRangeMisses),
    AGXW_D64(wc_binding_certificate_eligibility_rejects, WcBindingCertificateEligibilityRejects),
    AGXW_D64(read_range_certificate_lookups, ReadRangeCertificateLookups),
    AGXW_D64(read_range_certificate_hits, ReadRangeCertificateHits),
    AGXW_D64(read_range_certificate_hit_pages, ReadRangeCertificateHitPages),
    AGXW_D64(read_range_certificate_misses, ReadRangeCertificateMisses),
    AGXW_D64(read_range_certificate_publishes, ReadRangeCertificatePublishes),
    AGXW_D64(read_range_certificate_publish_failures, ReadRangeCertificatePublishFailures),
    AGXW_D64(read_range_certificate_invalidations, ReadRangeCertificateInvalidations),
    AGXW_D64(read_range_certificate_shadow_epoch_misses, ReadRangeCertificateShadowEpochMisses),
    AGXW_D64(read_range_certificate_submit_hits, ReadRangeCertificateSubmitHits),
    AGXW_D64(read_range_certificate_full_submit_hits, ReadRangeCertificateFullSubmitHits),
    AGXW_D64(read_range_certificate_stale_drops, ReadRangeCertificateStaleDrops),
    AGXW_D64(read_range_certificate_occupancy_high_water, ReadRangeCertificateOccupancyHighWater),
    AGXW_D64(read_retention_range_certificate_lookups, ReadRetentionRangeCertificateLookups),
    AGXW_D64(read_retention_range_certificate_hits, ReadRetentionRangeCertificateHits),
    AGXW_D64(read_retention_range_certificate_hit_pages, ReadRetentionRangeCertificateHitPages),
    AGXW_D64(read_retention_range_certificate_misses, ReadRetentionRangeCertificateMisses),
    AGXW_D64(read_retention_range_certificate_stale_drops, ReadRetentionRangeCertificateStaleDrops),
    AGXW_D64(local_segment_eligible_allocation_count, LocalSegmentEligibleAllocationCount),
    AGXW_D64(local_segment_eligible_allocation_bytes, LocalSegmentEligibleAllocationBytes),
    AGXW_D64(local_segment_native_leaf_pages, LocalSegmentNativeLeafPages),
    AGXW_D64(local_segment_unexpected_shadow_pages, LocalSegmentUnexpectedShadowPages),
    AGXW_D64(local_segment_mixed_native_pages, LocalSegmentMixedNativePages),
    AGXW_D64(local_segment_transfer_out_bytes, LocalSegmentTransferOutBytes),
    AGXW_D64(local_segment_transfer_in_bytes, LocalSegmentTransferInBytes),
    AGXW_D64(local_segment_transfer_map_count, LocalSegmentTransferMapCount),
    AGXW_D64(local_segment_transfer_busy_rejects, LocalSegmentTransferBusyRejects),
    AGXW_D64(local_segment_range_rejects, LocalSegmentRangeRejects),
};

static const struct agxw_diag_global64_desc g_AgxwDiagGlobal64Table[] = {
    AGXW_G64(display_swap_start_failures, AppleDisplaySwapStartFailures),
    AGXW_G64(display_swap_start_ticks, AppleDisplaySwapStartTicks),
    AGXW_G64(display_swap_start_count, AppleDisplaySwapStartCount),
    AGXW_G64(display_swap_start_max_ticks, AppleDisplaySwapStartMax),
    AGXW_G64(display_swap_submit_ticks, AppleDisplaySwapSubmitTicks),
    AGXW_G64(display_swap_submit_count, AppleDisplaySwapSubmitCount),
    AGXW_G64(display_swap_submit_max_ticks, AppleDisplaySwapSubmitMax),
    AGXW_G64(display_present_lock_ticks, AppleDisplayPresentLockTicks),
    AGXW_G64(display_present_lock_count, AppleDisplayPresentLockCount),
    AGXW_G64(display_present_lock_max_ticks, AppleDisplayPresentLockMax),
    AGXW_G64(display_present_drain_ticks, AppleDisplayPresentDrainTicks),
    AGXW_G64(display_present_drain_count, AppleDisplayPresentDrainCount),
    AGXW_G64(display_present_drain_max_ticks, AppleDisplayPresentDrainMax),
    AGXW_G64(display_ring_worker_wake_ticks, AppleDisplayRingWorkerWakeTicks),
    AGXW_G64(display_ring_worker_wake_count, AppleDisplayRingWorkerWakeCount),
    AGXW_G64(display_ring_worker_wake_max_ticks, AppleDisplayRingWorkerWakeMax),
    AGXW_G64(display_ring_worker_wake_present, AppleDisplayRingWorkerWakeSource[APPLE_DISPLAY_RING_WAKE_PRESENT]),
    AGXW_G64(display_ring_worker_wake_dpc, AppleDisplayRingWorkerWakeSource[APPLE_DISPLAY_RING_WAKE_DPC]),
    AGXW_G64(display_ring_worker_wake_watchdog, AppleDisplayRingWorkerWakeSource[APPLE_DISPLAY_RING_WAKE_WATCHDOG]),
    AGXW_G64(display_swap_a407_ack_ticks, AppleDisplaySwapA407AckTicks),
    AGXW_G64(display_swap_a407_ack_count, AppleDisplaySwapA407AckCount),
    AGXW_G64(display_swap_a407_ack_max_ticks, AppleDisplaySwapA407AckMax),
    AGXW_G64(display_swap_a408_ack_ticks, AppleDisplaySwapA408AckTicks),
    AGXW_G64(display_swap_a408_ack_count, AppleDisplaySwapA408AckCount),
    AGXW_G64(display_swap_a408_ack_max_ticks, AppleDisplaySwapA408AckMax),
    AGXW_G64(display_swap_d589_ticks, AppleDisplaySwapD589Ticks),
    AGXW_G64(display_swap_d589_count, AppleDisplaySwapD589Count),
    AGXW_G64(display_swap_d589_max_ticks, AppleDisplaySwapD589Max),
};

static const struct agxw_diag_global32_desc g_AgxwDiagGlobal32Table[] = {
    AGXW_G32(display_swap_start_fail_reason, AppleDisplaySwapStartFailReason),
    AGXW_G32(display_isr_ring_backpressure, AppleDisplayIsrRingBackpressure),
    AGXW_G32(display_isr_gate_reason, AppleDisplayIsrGateReason),
    AGXW_G32(display_isr_gated_entries, AppleDisplayIsrGatedEntries),
    AGXW_G32(display_isr_gate_discards, AppleDisplayIsrGateDiscards),
};

#undef AGXW_G32
#undef AGXW_G64
#undef AGXW_STAGE3
#undef AGXW_MEM
#undef AGXW_A64
#undef AGXW_A32
#undef AGXW_P64
#undef AGXW_P32
#undef AGXW_D64
#undef AGXW_D32
#undef AGXW_DIAG_CHECK

static VOID AgxwCopyDiagnosticsTables(
    _In_ PAGXW_ADAPTER Adapter,
    _Inout_ struct agxw_paging_diagnostics *Diagnostics,
    _In_ SIZE_T OutputSize)
{
    uint8_t *dstBase = (uint8_t *)Diagnostics;
    uint8_t *srcBase = (uint8_t *)Adapter;

    for (size_t i = 0u; i < ARRAYSIZE(g_AgxwDiagFieldTable); i++) {
        const struct agxw_diag_field_desc *d = &g_AgxwDiagFieldTable[i];
        SIZE_T copyBytes = (d->kind == AGXW_DIAG_COPY_ATOMIC64 ||
                            d->kind == AGXW_DIAG_COPY_PLAIN64)
                               ? (SIZE_T)d->count * 8u
                               : ((d->kind == AGXW_DIAG_COPY_ATOMIC32 ||
                                   d->kind == AGXW_DIAG_COPY_PLAIN32)
                                      ? (SIZE_T)d->count * 4u
                                      : (SIZE_T)d->count);
        uint8_t *dst;
        uint8_t *src;

        if ((SIZE_T)d->diag_off > OutputSize ||
            copyBytes > OutputSize - (SIZE_T)d->diag_off) {
            continue;
        }
        dst = dstBase + d->diag_off;
        src = srcBase + d->adapter_off;

        switch (d->kind) {
        case AGXW_DIAG_COPY_ATOMIC32: {
            volatile LONG *s = (volatile LONG *)src;
            uint32_t *out32 = (uint32_t *)dst;
            for (uint32_t j = 0u; j < d->count; j++) {
                out32[j] = (uint32_t)InterlockedCompareExchange(&s[j], 0, 0);
            }
            break;
        }
        case AGXW_DIAG_COPY_ATOMIC64: {
            volatile LONG64 *s = (volatile LONG64 *)src;
            uint64_t *out64 = (uint64_t *)dst;
            for (uint32_t j = 0u; j < d->count; j++) {
                out64[j] = (uint64_t)InterlockedCompareExchange64(&s[j], 0, 0);
            }
            break;
        }
        case AGXW_DIAG_COPY_PLAIN32: {
            const uint32_t *s = (const uint32_t *)src;
            uint32_t *out32 = (uint32_t *)dst;
            for (uint32_t j = 0u; j < d->count; j++) {
                out32[j] = s[j];
            }
            break;
        }
        case AGXW_DIAG_COPY_PLAIN64: {
            const uint64_t *s = (const uint64_t *)src;
            uint64_t *out64 = (uint64_t *)dst;
            for (uint32_t j = 0u; j < d->count; j++) {
                out64[j] = s[j];
            }
            break;
        }
        case AGXW_DIAG_COPY_BYTES:
            RtlCopyMemory(dst, src, d->count);
            break;
        }
    }

    for (size_t i = 0u; i < ARRAYSIZE(g_AgxwDiagGlobal64Table); i++) {
        uint64_t val;

        if ((SIZE_T)g_AgxwDiagGlobal64Table[i].diag_off > OutputSize ||
            sizeof(uint64_t) >
                OutputSize - (SIZE_T)g_AgxwDiagGlobal64Table[i].diag_off) {
            continue;
        }
        val = (uint64_t)InterlockedCompareExchange64(
            g_AgxwDiagGlobal64Table[i].src, 0, 0);
        *(uint64_t *)(dstBase + g_AgxwDiagGlobal64Table[i].diag_off) = val;
    }

    for (size_t i = 0u; i < ARRAYSIZE(g_AgxwDiagGlobal32Table); i++) {
        uint32_t val;

        if ((SIZE_T)g_AgxwDiagGlobal32Table[i].diag_off > OutputSize ||
            sizeof(uint32_t) >
                OutputSize - (SIZE_T)g_AgxwDiagGlobal32Table[i].diag_off) {
            continue;
        }
        val = (uint32_t)InterlockedCompareExchange(
            g_AgxwDiagGlobal32Table[i].src, 0, 0);
        *(uint32_t *)(dstBase + g_AgxwDiagGlobal32Table[i].diag_off) = val;
    }
}

static NTSTATUS AgxwQueryUmdPrivate(PAGXW_ADAPTER Adapter,
                                    const DXGKARG_QUERYADAPTERINFO *Query)
{
    uint32_t outputVersion = 0u;

    if (agxw_diag_output_version_for_size(
            Query->OutputDataSize, &outputVersion)) {
        const SIZE_T outputSize = Query->OutputDataSize;
        struct agxw_paging_diagnostics *diagnosticsOutput =
            (struct agxw_paging_diagnostics *)Query->pOutputData;

        if (Adapter->Started && AgxwUsesAgx3Backend(Adapter) &&
            KeGetCurrentIrql() == PASSIVE_LEVEL) {
            AgxwG17DiagFlushToRegistry(Adapter);
        }

        /* Populate the caller's validated output buffer in place so
         * QueryAdapterInfo never stages a 14 KiB struct on the ARM64 stack.
         * Prior v142 callers receive the exact 14496-byte v142 prefix without
         * touching any byte past OutputDataSize. */
#define diagnostics (*diagnosticsOutput)

        RtlZeroMemory(diagnosticsOutput, outputSize);
        diagnostics.magic = AGXW_PAGING_DIAGNOSTICS_MAGIC;
        diagnostics.version = outputVersion;
        diagnostics.struct_size = (uint32_t)outputSize;
        diagnostics.diagnostics_level = AgxwDiagnosticsLevel(Adapter);

        AgxwCopyDiagnosticsTables(Adapter, diagnosticsOutput, outputSize);

        /* Non-trivial computed, split-64, and seqlock-guarded fields. */
        diagnostics.allocation_shadow_lookup_generation_low =
            (uint32_t)Adapter->AllocationShadowLookupGeneration;
        diagnostics.allocation_shadow_lookup_generation_high =
            (uint32_t)(Adapter->AllocationShadowLookupGeneration >> 32);
        {
            uint64_t callbackCount = (uint64_t)InterlockedCompareExchange64(
                &Adapter->DisplayVsyncCallbackCount, 0, 0);
            uint64_t notifyCount = (uint64_t)InterlockedCompareExchange64(
                &Adapter->DisplayVsyncNotifyCount, 0, 0);
            diagnostics.display_vsync_callback_count_low =
                (uint32_t)callbackCount;
            diagnostics.display_vsync_callback_count_high =
                (uint32_t)(callbackCount >> 32);
            diagnostics.display_vsync_notify_count_low = (uint32_t)notifyCount;
            diagnostics.display_vsync_notify_count_high =
                (uint32_t)(notifyCount >> 32);
        }
        diagnostics.display_fixed_120_enabled =
            Adapter->Display.ActiveFixed120Enabled ? 1u : 0u;
        diagnostics.display_dcp_client_mode =
            (uint32_t)Adapter->Display.DcpPlatform.Rtkit.DcpClientMode;
        diagnostics.display_iomfb_client_open =
            Adapter->Display.DcpPlatform.Rtkit.IomfbClientOpen ? 1u : 0u;
        {
            LARGE_INTEGER frequency;
            (void)KeQueryPerformanceCounter(&frequency);
            diagnostics.submit_perf_qpc_frequency =
                (uint64_t)frequency.QuadPart;
        }
        diagnostics.backing_pool_donor_reserve_pages =
            (uint32_t)AGXW_BACKING_POOL_DONOR_RESERVE_PAGES;
        {
            LONG64 reportedPa = InterlockedCompareExchange64(
                &Adapter->DisplayFlipReportedScanoutPa, 0, 0);
            diagnostics.flip_reported_pa_low = (uint32_t)(uint64_t)reportedPa;
            diagnostics.flip_reported_pa_high =
                (uint32_t)((uint64_t)reportedPa >> 32);
        }
        diagnostics.firmware_status_physical_reason =
            (Adapter->FirmwareStatusPhysicalLatched != 0ull) ? 0u : 9u;
        diagnostics.uat_handoff_flush_first_index = 0xffffffffu;
        if (Adapter->UatHandoff != NULL &&
            Adapter->UatHandoffLength >= sizeof(struct ntasi_agx_uat_handoff)) {
            volatile struct ntasi_agx_uat_handoff *handoff =
                Adapter->UatHandoff;
            uint32_t slot;
            diagnostics.uat_handoff_magic_fw_ok =
                handoff->magic_fw == NTASI_AGX_UAT_PPL_MAGIC ? 1u : 0u;
            diagnostics.uat_handoff_cur_slot = handoff->cur_slot;
            for (slot = 0u; slot <= NTASI_AGX_UAT_NUM_CONTEXTS; slot++) {
                uint64_t state = handoff->flush[slot].state;
                if (state == 0u)
                    continue;
                diagnostics.uat_handoff_flush_pending_count++;
                if (diagnostics.uat_handoff_flush_first_index == 0xffffffffu) {
                    diagnostics.uat_handoff_flush_first_index = slot;
                    diagnostics.uat_handoff_flush_first_state =
                        (uint32_t)state;
                }
            }
        }
        {
            uint64_t generation = (uint64_t)InterlockedCompareExchange64(
                &Adapter->DisplayFlipGeneration, 0, 0);
            uint64_t dequeuedGeneration = (uint64_t)InterlockedCompareExchange64(
                &Adapter->DisplayFlipDequeuedGeneration, 0, 0);
            uint64_t completedGeneration = (uint64_t)InterlockedCompareExchange64(
                &Adapter->DisplayFlipCompletedGeneration, 0, 0);
            diagnostics.display_flip_generation_low = (uint32_t)generation;
            diagnostics.display_flip_generation_high =
                (uint32_t)(generation >> 32);
            diagnostics.display_flip_dequeued_generation_low =
                (uint32_t)dequeuedGeneration;
            diagnostics.display_flip_dequeued_generation_high =
                (uint32_t)(dequeuedGeneration >> 32);
            diagnostics.display_flip_completed_generation_low =
                (uint32_t)completedGeneration;
            diagnostics.display_flip_completed_generation_high =
                (uint32_t)(completedGeneration >> 32);
        }
        diagnostics.display_completion_mismatch_count =
            diagnostics.display_completion_no_pending_count +
            diagnostics.display_completion_token_mismatch_count;
        {
            LONG pending = InterlockedCompareExchange(
                &Adapter->DisplayPendingPresent.InUse, 0, 0);
            diagnostics.display_pending_present_in_use =
                pending != 0 ? 1u : 0u;
            if (pending != 0) {
                LONG64 generation = InterlockedCompareExchange64(
                    &Adapter->DisplayPendingDiagGeneration, 0, 0);
                LONG64 start = InterlockedCompareExchange64(
                    &Adapter->DisplayPendingDiagStartQpc, 0, 0);
                LONG64 now = KeQueryPerformanceCounter(NULL).QuadPart;
                diagnostics.display_pending_present_token =
                    AgxwDiagRead32(&Adapter->DisplayPendingDiagToken);
                diagnostics.display_pending_present_generation =
                    (uint64_t)generation;
                if (start > 0 && now > start) {
                    diagnostics.display_pending_present_age_ticks =
                        (uint64_t)(now - start);
                }
            }
        }
        {
            ULONG index;
            for (index = 0u; index < AGXW_DISPLAY_FLIP_SLOT_COUNT; index++) {
                PAGXW_DISPLAY_FLIP_SLOT slot = &Adapter->DisplayFlipSlots[index];
                LONG busy = InterlockedCompareExchange(&slot->Busy, 0, 0);
                LONG ready = InterlockedCompareExchange(&slot->Ready, 0, 0);
                if (busy != 0) {
                    diagnostics.display_flip_slot_busy_bitmap |=
                        UINT32_C(1) << index;
                    diagnostics.display_flip_slot_generation[index] =
                        (uint64_t)InterlockedCompareExchange64(
                            (volatile LONG64 *)&slot->Generation, 0, 0);
                    if (ready == AGXW_DISPLAY_FLIP_READY) {
                        diagnostics.display_flip_slot_ready_bitmap |=
                            UINT32_C(1) << index;
                    } else if (ready == AGXW_DISPLAY_FLIP_DEFERRED_OCCLUDED) {
                        diagnostics.display_flip_slot_deferred_bitmap |=
                            UINT32_C(1) << index;
                    }
                }
            }
        }
        {
            ULONG index;
            for (index = 0u; index < AGXW_VISIBILITY_EVENT_RING_COUNT;
                 index++) {
                struct agxw_visibility_event *source =
                    &Adapter->VidPnVisibilityEvents[index];
                struct agxw_visibility_event *destination =
                    &diagnostics.vidpn_visibility_events[index];
                LONG serialBefore = InterlockedCompareExchange(
                    (volatile LONG *)&source->serial, 0, 0);
                LONG serialAfter;
                if (serialBefore <= 0)
                    continue;
                KeMemoryBarrier();
                RtlCopyMemory(destination, source, sizeof(*destination));
                KeMemoryBarrier();
                serialAfter = InterlockedCompareExchange(
                    (volatile LONG *)&source->serial, 0, 0);
                if (serialAfter != serialBefore ||
                    destination->serial != (uint32_t)serialBefore) {
                    RtlZeroMemory(destination, sizeof(*destination));
                }
            }
        }
        _Static_assert(
            sizeof(struct apple_display_direct_v3_diagnostics_v1) ==
                AGXW_DISPLAY_DIRECT_V3_DIAGNOSTICS_BYTES,
            "AppleDisplay DV3D snapshot size drift");
        _Static_assert(
            FIELD_OFFSET(struct agxw_paging_diagnostics,
                         display_direct_v3_diagnostics) %
                __alignof(struct apple_display_direct_v3_diagnostics_v1) == 0u,
            "AppleDisplay DV3D snapshot alignment drift");
        {
            struct apple_display_direct_v3_diagnostics_v1 displayDiagnostics;
            AppleDisplayDirectV3Snapshot(&displayDiagnostics);
            RtlCopyMemory(diagnostics.display_direct_v3_diagnostics,
                          &displayDiagnostics, sizeof(displayDiagnostics));
        }
        diagnostics.preempt_completion_tail_reserved =
            agxw_preempt_diagnostic_state(
                AgxwDiagRead32(&Adapter->PreemptTransactionState),
                (uint64_t)InterlockedCompareExchange64(
                    &Adapter->PreemptAdmissionRundown, 0, 0),
                AgxwDiagRead32(&Adapter->PreemptTransactionBoundaryReady) !=
                    0u);
        AgxwFillMemoryDiagnostics(Adapter, diagnosticsOutput, outputSize);
#if AGXW_ENABLE_SCANOUT_ADOPTION
        AgxwFillAdoptionDiagnostics(Adapter, diagnosticsOutput);
#endif
#undef diagnostics
        return STATUS_SUCCESS;
    }
    if (Query->OutputDataSize < sizeof(struct agxw_adapter_identity)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    {
        struct agxw_adapter_identity identity = Adapter->Identity;

        if (identity.gpu_generation != 0u) {
            if (AgxwSkipDirectFlush(Adapter))
                identity.features |= AGXW_IDENTITY_FEAT_DIRECT_WB_COHERENT;
            else
                identity.features &= ~AGXW_IDENTITY_FEAT_DIRECT_WB_COHERENT;
            if (AgxwVideoPlaneOffered(Adapter))
                identity.features |= AGXW_IDENTITY_FEAT_VIDEO_PLANE;
        }
        RtlCopyMemory(Query->pOutputData, &identity, sizeof(identity));
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID AgxwCapturePagingDiagnostics(
    PAGXW_ADAPTER Adapter,
    struct agxw_paging_diagnostics *Diagnostics)
{
    DXGKARG_QUERYADAPTERINFO query;

    if (Adapter == NULL || Diagnostics == NULL) {
        return;
    }
    RtlZeroMemory(&query, sizeof(query));
    RtlZeroMemory(Diagnostics, sizeof(*Diagnostics));
    query.Type = DXGKQAITYPE_UMDRIVERPRIVATE;
    query.pOutputData = Diagnostics;
    query.OutputDataSize = (UINT)sizeof(*Diagnostics);
    (VOID)AgxwQueryUmdPrivate(Adapter, &query);
}

/* ------------------------------------------------------------------------- */

#define AGXW_POFX_COMPONENT_ENGINE 0u
#define AGXW_POFX_COMPONENT_MONITOR 1u
#define AGXW_POFX_COMPONENT_MONITOR_REFRESH 2u
#define AGXW_POFX_COMPONENT_D3_TRANSITION 3u
#define AGXW_POFX_COMPONENT_COUNT 4u

static NTSTATUS AgxwQueryNumPowerComponents(
    PAGXW_ADAPTER Adapter,
    const DXGKARG_QUERYADAPTERINFO *Query)
{
    if (Query->OutputDataSize < sizeof(UINT)) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    *(UINT *)Query->pOutputData =
        (Adapter != NULL && Adapter->RuntimePmEnabled &&
         AgxwUsesAgx3Backend(Adapter))
            ? AGXW_POFX_COMPONENT_COUNT
            : 0u;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQueryPowerComponentInfo(
    PAGXW_ADAPTER Adapter,
    const DXGKARG_QUERYADAPTERINFO *Query)
{
    UINT componentIndex;
    DXGK_POWER_RUNTIME_COMPONENT *comp;

    if (Adapter == NULL || !Adapter->RuntimePmEnabled ||
        !AgxwUsesAgx3Backend(Adapter)) {
        return STATUS_NOT_SUPPORTED;
    }
    if (Query->pInputData == NULL || Query->InputDataSize < sizeof(UINT)) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Query->OutputDataSize < sizeof(DXGK_POWER_RUNTIME_COMPONENT)) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    componentIndex = *(const UINT *)Query->pInputData;
    if (componentIndex >= AGXW_POFX_COMPONENT_COUNT) {
        return STATUS_INVALID_PARAMETER;
    }

    comp = (DXGK_POWER_RUNTIME_COMPONENT *)Query->pOutputData;
    RtlZeroMemory(comp, sizeof(*comp));

    switch (componentIndex) {
    case AGXW_POFX_COMPONENT_ENGINE:
        comp->ComponentMapping.ComponentType = DXGK_POWER_COMPONENT_ENGINE;
        comp->ComponentMapping.EngineDesc.NodeIndex = 0u;
        comp->StateCount = 2u;
        /* F0: Active GPU execution. */
        comp->States[0].TransitionLatency = 0ull;
        comp->States[0].ResidencyRequirement = 0ull;
        comp->States[0].NominalPower = 15000000u; /* 15 W nominal active */
        /* F1: Firmware autonomous idle power-gating (1.5 ms idle timeout). */
        comp->States[1].TransitionLatency = 5000ull;       /* 0.5 ms */
        comp->States[1].ResidencyRequirement = 50000ull;   /* 5 ms */
        comp->States[1].NominalPower = 50000u;             /* 50 mW idle */
        comp->Flags.TransitionTo_F0_OnDx = 1u;
        RtlCopyMemory(comp->ComponentName, "AGX_ENGINE0", sizeof("AGX_ENGINE0"));
        break;
    case AGXW_POFX_COMPONENT_MONITOR:
        comp->ComponentMapping.ComponentType = DXGK_POWER_COMPONENT_MONITOR;
        comp->ComponentMapping.MonitorDesc.VidPnTargetID =
            APPLE_DISPLAY_VIDPN_TARGET_ID;
        comp->StateCount = 1u;
        comp->States[0].TransitionLatency = 0ull;
        comp->States[0].ResidencyRequirement = 0ull;
        comp->States[0].NominalPower = 3000000u;
        comp->Flags.ActiveInD3 = 0u;
        RtlCopyMemory(comp->ComponentName, "DCP_MONITOR", sizeof("DCP_MONITOR"));
        break;
    case AGXW_POFX_COMPONENT_MONITOR_REFRESH:
        comp->ComponentMapping.ComponentType = DXGK_POWER_COMPONENT_MONITOR_REFRESH;
        comp->ComponentMapping.MonitorRefreshDesc.VidPnSourceID =
            APPLE_DISPLAY_VIDPN_SOURCE_ID;
        comp->StateCount = 1u;
        comp->States[0].TransitionLatency = 0ull;
        comp->States[0].ResidencyRequirement = 0ull;
        comp->States[0].NominalPower = 500000u;
        comp->Flags.ActiveInD3 = 0u;
        RtlCopyMemory(comp->ComponentName, "DCP_REFRESH", sizeof("DCP_REFRESH"));
        break;
    case AGXW_POFX_COMPONENT_D3_TRANSITION:
        comp->ComponentMapping.ComponentType = DXGK_POWER_COMPONENT_D3_TRANSITION;
        comp->StateCount = 1u;
        comp->States[0].TransitionLatency = 0ull;
        comp->States[0].ResidencyRequirement = 0ull;
        comp->States[0].NominalPower = 100000u;
        RtlCopyMemory(comp->ComponentName, "AGX_D3", sizeof("AGX_D3"));
        break;
    default:
        return STATUS_INVALID_PARAMETER;
    }

    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQueryHistoryBufferPrecision(
    const DXGKARG_QUERYADAPTERINFO *Query)
{
    DXGKARG_HISTORYBUFFERPRECISION *precision;
    UINT count;
    UINT index;

    if (Query->OutputDataSize <
        AGXW_NODE_COUNT * sizeof(DXGKARG_HISTORYBUFFERPRECISION)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    if ((Query->OutputDataSize %
         sizeof(DXGKARG_HISTORYBUFFERPRECISION)) != 0u) {
        return STATUS_INVALID_PARAMETER;
    }

    precision =
        (DXGKARG_HISTORYBUFFERPRECISION *)Query->pOutputData;
    count = Query->OutputDataSize /
        (UINT)sizeof(DXGKARG_HISTORYBUFFERPRECISION);
    for (index = 0u; index < count; index++) {
        precision[index].PrecisionBits = 64u;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQueryPhysicalAdapterCaps(
    PAGXW_ADAPTER Adapter,
    const DXGKARG_QUERYADAPTERINFO *Query)
{
    const DXGK_QUERYPHYSICALADAPTERCAPSIN *in;
    DXGK_PHYSICALADAPTERCAPS *caps;

    if (Query->pInputData == NULL || Query->pOutputData == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Query->InputDataSize < sizeof(DXGK_QUERYPHYSICALADAPTERCAPSIN) ||
        Query->OutputDataSize < AGXW_PHYSICAL_ADAPTER_CAPS_WDDM20_BYTES) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    in = (const DXGK_QUERYPHYSICALADAPTERCAPSIN *)Query->pInputData;
    if (in->PhysicalAdapterIndex != 0u) {
        return STATUS_INVALID_PARAMETER;
    }

    caps = (DXGK_PHYSICALADAPTERCAPS *)Query->pOutputData;
    RtlZeroMemory(caps, Query->OutputDataSize);

    /* One physical adapter exposing 3D/Compute (0, also the paging node),
     * Video Decode (1), Video Encode (2), Copy (3), and Video Processing (4).
     * The physical-adapter handle is the DeviceHandle dxgkrnl supplied through
     * DXGKRNL_INTERFACE at StartDevice; synthesising any other handle would
     * break VidMm's physical-adapter identity. */
    caps->NumExecutionNodes = (WORD)AGXW_NODE_COUNT;
    caps->PagingNodeIndex = (WORD)AGXW_NODE_3D;
    caps->DxgkPhysicalAdapterHandle = Adapter->DxgkInterface.DeviceHandle;
    caps->Flags.GpuMmuSupported = 1;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQuery64BitOnlyCaps(
    PAGXW_ADAPTER Adapter,
    const DXGKARG_QUERYADAPTERINFO *Query)
{
    DXGK_64_BIT_ONLY_CAPS *caps;
    ULONG enableWow64 = 0u;

    if (Query->OutputDataSize < sizeof(DXGK_64_BIT_ONLY_CAPS)) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    caps = (DXGK_64_BIT_ONLY_CAPS *)Query->pOutputData;
    RtlZeroMemory(caps, Query->OutputDataSize);

    /* Default to native 64-bit-only for upstream multi-Mac kits that do not
     * stage a 32-bit x86 WoW64 UMD; enable 32-bit WoW64 only when the driver
     * package explicitly opts in via AgxwEnableWow64=1. */
    if (Adapter != NULL && Adapter->PhysicalDeviceObject != NULL &&
        AgxwReadDriverKeyDword(Adapter->PhysicalDeviceObject,
                               L"AgxwEnableWow64", &enableWow64) &&
        enableWow64 != 0u) {
        caps->SupportsOnly64Bit = 0;
    } else {
        caps->SupportsOnly64Bit = 1;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQueryDisplayDriverCapsExtension(
    const DXGKARG_QUERYADAPTERINFO *Query)
{
    DXGK_DISPLAY_DRIVERCAPS_EXTENSION *caps;

    if (Query->OutputDataSize <
        sizeof(DXGK_DISPLAY_DRIVERCAPS_EXTENSION)) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    caps = (DXGK_DISPLAY_DRIVERCAPS_EXTENSION *)Query->pOutputData;
    RtlZeroMemory(caps, Query->OutputDataSize);

    /* This is a mandatory WDDM 2.0 query once StartDevice publishes a
     * display source.  Zero is a complete, truthful capability set: the
     * driver supports neither secure display nor virtual modes, and the
     * forbidden NonSpecificPrimarySupport bit remains clear.  Refusing the
     * query made dxgkrnl collapse an otherwise successful StartDevice into
     * STATUS_DEVICE_CONFIGURATION_ERROR after its system context was
     * created. */
#if ASI_J416S_PANEL == 2
    /* DCP scans out PQ from 10-bit surfaces, not from FP16. */
    caps->HdrARGB10ScanoutSupport = AppleDisplayJ416sHdr() ? 1u : 0u;
#endif
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQueryNodePerfData(
    PAGXW_ADAPTER Adapter,
    const DXGKARG_QUERYADAPTERINFO *Query)
{
    struct agxw_node_perfdata_wire *data;
    struct agxw_g17_perf_snapshot perf;
    UINT32 nodeOrdinal = AGXW_NODE_3D;

    if (Query->pInputData != NULL) {
        if (Query->InputDataSize < sizeof(UINT32)) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        RtlCopyMemory(&nodeOrdinal, Query->pInputData, sizeof(nodeOrdinal));
        nodeOrdinal &= 0xFFFFu;
        if (nodeOrdinal >= AGXW_NODE_COUNT) {
            return STATUS_INVALID_PARAMETER;
        }
    }
    if (Query->OutputDataSize < sizeof(*data)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    data = (struct agxw_node_perfdata_wire *)Query->pOutputData;
    RtlZeroMemory(data, Query->OutputDataSize);
    if (nodeOrdinal != AGXW_NODE_3D) {
        return STATUS_SUCCESS;
    }
    if (AgxwUsesAgx3Backend(Adapter) && AgxwG17SessionReadPerf(Adapter, &perf)) {
        data->Frequency = (ULONGLONG)perf.freq_mhz * 1000000ULL;
        data->MaxFrequency = (ULONGLONG)(perf.max_freq_mhz ? perf.max_freq_mhz : 1578u) * 1000000ULL;
        data->MaxFrequencyOC = data->MaxFrequency;
        data->Voltage = perf.voltage_mv;
        data->VoltageMax = perf.max_voltage_mv ? perf.max_voltage_mv : 1010u;
        data->VoltageMaxOC = data->VoltageMax;
    } else if (!AgxwUsesAgx3Backend(Adapter) && Adapter->InitdataPublished &&
               Adapter->InitdataAllocationCount > NTASI_AGX_INITDATA_ALLOC_HWDATA_A) {
        const PAGXW_INITDATA_ALLOCATION rec =
            &Adapter->InitdataAllocations[NTASI_AGX_INITDATA_ALLOC_HWDATA_A];
        if (rec->Backing.CpuAddress != NULL && rec->Backing.Size >= 0x1d4u) {
            static const uint32_t kT6000FreqMhz[7] = { 0u, 389u, 486u, 648u, 778u, 972u, 1296u };
            static const uint32_t kT6000VoltMv[7]  = { 400u, 612u, 634u, 662u, 706u, 768u, 875u };
            const uint8_t *base = (const uint8_t *)rec->Backing.CpuAddress;
            uint32_t act_ps = 0u;
            uint32_t freq_mhz = 389u;
            uint32_t volt_mv = 612u;
            KeMemoryBarrier();
            RtlCopyMemory(&act_ps, base + 0x2cu, sizeof(act_ps));
            if (act_ps < ARRAYSIZE(kT6000FreqMhz)) {
                freq_mhz = kT6000FreqMhz[act_ps];
                volt_mv = kT6000VoltMv[act_ps];
            }
            data->Frequency = (ULONGLONG)freq_mhz * 1000000ULL;
            data->MaxFrequency = (ULONGLONG)(Adapter->MeasuredParams.max_frequency_khz
                                             ? Adapter->MeasuredParams.max_frequency_khz
                                             : 1296000u) * 1000ULL;
            data->MaxFrequencyOC = data->MaxFrequency;
            data->Voltage = volt_mv;
            data->VoltageMax = 875u;
            data->VoltageMaxOC = 875u;
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQueryAdapterPerfData(
    PAGXW_ADAPTER Adapter,
    const DXGKARG_QUERYADAPTERINFO *Query)
{
    struct agxw_adapter_perfdata_wire *data;
    struct agxw_g17_perf_snapshot perf;
    LONG tempDeciC;

    /* dxgkrnl offers 53 bytes (boot 162): the wire prefix through
     * PowerStateOverride, without the struct's tail padding (0.20.3.0 U2a).
     * Only OutputDataSize bytes are zeroed, and the stores below lie
     * inside them. */
    if (Query->OutputDataSize <
        FIELD_OFFSET(struct agxw_adapter_perfdata_wire, PowerStateOverride) +
            sizeof(data->PowerStateOverride)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    data = (struct agxw_adapter_perfdata_wire *)Query->pOutputData;
    RtlZeroMemory(data, Query->OutputDataSize);
    if (AgxwUsesAgx3Backend(Adapter)) {
        if (AgxwG17SessionReadPerf(Adapter, &perf) && perf.gpu_power_mw > 0u) {
            /* DXGK_ADAPTER_PERFDATA.Power is in tenths of a Watt (0.1 W). */
            data->Power = (perf.gpu_power_mw + 50u) / 100u;
        } else {
            data->Power = AgxwG17RenderSmcPowerDeciW(Adapter);
        }
        data->FanRPM = AgxwG17RenderSmcFanRpm(Adapter);
        tempDeciC = AgxwG17RenderGpuTempDeciC(Adapter);
        if (tempDeciC > 0) {
            /* DXGK_ADAPTER_PERFDATA.Temperature is in tenths of a degree C. */
            data->Temperature = (ULONG)tempDeciC;
        }
    }
    data->PowerStateOverride = 1u;
    return STATUS_SUCCESS;
}

static NTSTATUS AgxwQueryAdapterPerfDataCaps(
    PAGXW_ADAPTER Adapter,
    const DXGKARG_QUERYADAPTERINFO *Query)
{
    struct agxw_adapter_perfdata_caps_wire *caps;

    /* dxgkrnl passes sizeof(DXGK_ADAPTER_PERFDATACAPS) == 28 bytes (packed by
     * pshpack1.h in d3dkmdt.h), without the 4-byte trailing padding of our
     * naturally aligned wire struct (32 bytes). Validate the exact wire prefix
     * through TemperatureWarning, matching AgxwQueryAdapterPerfData above. */
    if (Query->OutputDataSize <
        FIELD_OFFSET(struct agxw_adapter_perfdata_caps_wire, TemperatureWarning) +
            sizeof(caps->TemperatureWarning)) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    caps = (struct agxw_adapter_perfdata_caps_wire *)Query->pOutputData;
    RtlZeroMemory(caps, Query->OutputDataSize);
    if (AgxwUsesAgx3Backend(Adapter)) {
        caps->MaxFanRPM = AgxwG17RenderSmcMaxFanRpm(Adapter);
        caps->TemperatureMax = 1100u;     /* 110.0 C */
        caps->TemperatureWarning = 930u;  /* 93.0 C */
    }
    return STATUS_SUCCESS;
}


/* ------------------------------------------------------------------------- */

NTSTATUS AgxwQueryAdapterInfo(PAGXW_ADAPTER Adapter,
                              const DXGKARG_QUERYADAPTERINFO *Query)
{
    NTSTATUS status;
    BOOLEAN firstPair = TRUE; /* 0.20.3.0 U2b: this (type, status) is new */
    uint32_t requested;       /* 0.20.3.0 U2c: the latch's "before" */

    if (Query->pOutputData == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    requested = Adapter->Probe.qai_types_requested;

    switch (Query->Type) {
    case DXGKQAITYPE_UMDRIVERPRIVATE:
        agxw_probe_note_query(&Adapter->Probe, AGXW_PROBE_QAI_UMDRIVERPRIVATE);
        status = AgxwQueryUmdPrivate(Adapter, Query);
        break;
    case DXGKQAITYPE_DRIVERCAPS:
        agxw_probe_note_query(&Adapter->Probe, AGXW_PROBE_QAI_DRIVERCAPS);
        status = AgxwQueryDriverCaps(Adapter, Query);
        break;
    case DXGKQAITYPE_QUERYSEGMENT4:
        agxw_probe_note_query(&Adapter->Probe, AGXW_PROBE_QAI_QUERYSEGMENT4);
        status = AgxwQuerySegment4(Adapter, Query);
        break;
    case DXGKQAITYPE_GPUMMUCAPS:
        agxw_probe_note_query(&Adapter->Probe, AGXW_PROBE_QAI_GPUMMUCAPS);
        status = AgxwQueryGpuMmuCaps(Adapter, Query);
        break;
    case DXGKQAITYPE_PAGETABLELEVELDESC:
        agxw_probe_note_query(&Adapter->Probe, AGXW_PROBE_QAI_PAGETABLELEVELDESC);
        status = AgxwQueryPageTableLevelDesc(Adapter, Query);
        break;
    case DXGKQAITYPE_NUMPOWERCOMPONENTS:
        status = AgxwQueryNumPowerComponents(Adapter, Query);
        break;
    case DXGKQAITYPE_POWERCOMPONENTINFO:
        status = AgxwQueryPowerComponentInfo(Adapter, Query);
        break;
    case DXGKQAITYPE_HISTORYBUFFERPRECISION:
        status = AgxwQueryHistoryBufferPrecision(Query);
        break;
    case DXGKQAITYPE_PHYSICALADAPTERCAPS:
        agxw_probe_note_query(
            &Adapter->Probe, AGXW_PROBE_QAI_PHYSICALADAPTERCAPS);
        status = AgxwQueryPhysicalAdapterCaps(Adapter, Query);
        break;
    case DXGKQAITYPE_64BITONLYCAPS:
        agxw_probe_note_query(
            &Adapter->Probe, AGXW_PROBE_QAI_64BITONLYCAPS);
        status = AgxwQuery64BitOnlyCaps(Adapter, Query);
        break;
    case DXGKQAITYPE_DISPLAY_DRIVERCAPS_EXTENSION:
        agxw_probe_note_query(
            &Adapter->Probe,
            AGXW_PROBE_QAI_DISPLAY_DRIVERCAPS_EXTENSION);
        status = AgxwQueryDisplayDriverCapsExtension(Query);
        break;
    case AGXW_QAI_NODEPERFDATA:
        agxw_probe_note_query(
            &Adapter->Probe, AGXW_PROBE_QAI_NODEPERFDATA);
        status = AgxwQueryNodePerfData(Adapter, Query);
        break;
    case AGXW_QAI_ADAPTERPERFDATA:
        agxw_probe_note_query(
            &Adapter->Probe, AGXW_PROBE_QAI_ADAPTERPERFDATA);
        status = AgxwQueryAdapterPerfData(Adapter, Query);
        break;
    case AGXW_QAI_ADAPTERPERFDATA_CAPS:
        agxw_probe_note_query(
            &Adapter->Probe, AGXW_PROBE_QAI_ADAPTERPERFDATA_CAPS);
        status = AgxwQueryAdapterPerfDataCaps(Adapter, Query);
        break;
    case AGXW_QAI_GPUVERSION:
        agxw_probe_note_query(
            &Adapter->Probe, AGXW_PROBE_QAI_GPUVERSION);
        status = AgxwQueryGpuVersion(Adapter, Query);
        break;
    default:
        /* Refuse rather than zero-fill: a zero-filled cap block reads as a
         * definite "no" for capabilities we have not considered. */
        agxw_probe_note_query(&Adapter->Probe, AGXW_PROBE_QAI_OTHER);
        agxw_probe_note_unsupported_query(
            &Adapter->Probe, (uint32_t)Query->Type);
        status = STATUS_NOT_SUPPORTED;
        break;
    }

    if (status == STATUS_BUFFER_TOO_SMALL) {
        /* dxgkrnl offered a smaller struct than our pinned WDK declares: the
         * running OS and our headers disagree, which is worth knowing exactly
         * once rather than inferring from a start failure. */
        Adapter->Probe.undersized_output_buffers++;
    }

    agxw_probe_note_query_call(&Adapter->Probe, (uint32_t)Query->Type,
                               Query->InputDataSize, Query->OutputDataSize,
                               (int32_t)status);

    /* G17 render: each adapter-info query's (type, status) pair is journaled
     * and flushed the first time it is seen, so a start that dxgkrnl
     * abandons still shows how far its queries got. A repeated pair is only
     * counted (query_call_count above): dxgkrnl repeats its interval queries
     * many times a second (0.20.3.0 U2b). */
    if (AgxwUsesAgx3Backend(Adapter)) {
        firstPair = AgxwG17RenderJournalQueryFirst(
            Adapter, (ULONG)Query->Type, (LONG)status);
        if (firstPair) {
            AgxwG17RenderJournal(Adapter, AGXW_G17_DDI_QUERY_ADAPTER_INFO,
                                 NT_SUCCESS(status) ? AGXW_G17_REASON_OK
                                                    : AGXW_G17_REASON_NOT_READY,
                                 (LONG)status, 0u,
                                 (ULONGLONG)(ULONG)Query->Type |
                                     ((ULONGLONG)Query->OutputDataSize << 32));
            /* Unthrottled: the start-time queries land within a millisecond
             * of START, inside the once-a-second flush window (boot 86 lost
             * them). */
            AgxwG17RenderJournalUrgent(Adapter);
        }
        /* Kept for every query (design B3): non-urgent, it writes a dirty
         * journal header at most once a second and does no key flush. */
        AgxwG17RenderFlushJournal(Adapter);
    }

    /* 0.20.3.0 U2c, the latch: a query type seen for the first time is
     * written at once at every diagnostics level (LIFECYCLE), so bit 0
     * (UMDRIVERPRIVATE, the hard-stop sign) reaches the registry by itself
     * when a user-mode driver first opens the adapter. At most one write per
     * type bit per adapter life; it is this query's only write. */
    if (Adapter->Probe.qai_types_requested != requested) {
        AgxwWriteProbeResult(Adapter, &Adapter->Probe,
                             AGXW_DIAG_PERSIST_LIFECYCLE);
        if (!NT_SUCCESS(status) && status != STATUS_NOT_SUPPORTED) {
            (VOID)AgxwG17RenderQueryFailureWriteDue(Adapter, TRUE);
        }
        return status;
    }

    /* Normal query state remains in the adapter and is persisted only during
     * an explicit FULL forensic run. A failing query remains exceptional and
     * is written even when ordinary persistence is disabled: on its first
     * (type, status), then at most once a second (0.20.3.0 U2c), so a
     * repeating failure does not storm the registry. */
    if (NT_SUCCESS(status) || status == STATUS_NOT_SUPPORTED) {
        AgxwWriteProbeResult(Adapter, &Adapter->Probe,
                             AGXW_DIAG_PERSIST_SUCCESS);
    } else if (AgxwG17RenderQueryFailureWriteDue(Adapter, firstPair)) {
        AgxwWriteProbeResult(Adapter, &Adapter->Probe,
                             AGXW_DIAG_PERSIST_FAILURE);
    }
    return status;
}
