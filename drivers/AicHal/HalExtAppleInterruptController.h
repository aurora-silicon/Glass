/* SPDX-License-Identifier: BSD-2-Clause-Patent OR MIT */
#ifndef NTASI_HAL_EXT_APPLE_INTERRUPT_CONTROLLER_H
#define NTASI_HAL_EXT_APPLE_INTERRUPT_CONTROLLER_H

#include <nthalext.h>

#include "../AppleAic/aic2_ipi.h"
#include "../AppleAic/aic2_platform.h"
#include "../AppleAic/aic_native.h"
#include "../AppleAic/aic_target.h"
#include "../AppleAic/nt_kernel_resolve.h"

#define NTASI_AIC_MAX_CPUS 64u
#define NTASI_AIC_MAX_HARDWARE_LINE_RANGES (NTASI_AIC2_T6020_LINE_RANGE_COUNT + 7u)
#define NTASI_AIC_MAX_ACTIVE_DEPTH 16u
/*
 * Bounded per-CPU depth for hardware lines forwarded from a processor that
 * cannot service them.  A forwarded entry is retired as soon as the target
 * dispatches it, so this only has to absorb simultaneous distinct lines.
 */
#define NTASI_AIC_FORWARD_DEPTH 16u
#define NTASI_AIC_UNIT_ID 0u
#define NTASI_AIC_REGISTRATION_UNIT_ID 1u
#define NTASI_AIC_MAX_FLAT_IRQS (8u * 4096u)
#define NTASI_AIC_BITMAP_WORDS (NTASI_AIC_MAX_FLAT_IRQS / 32u)
#define NTASI_AIC_FIRST_STANDARD_LINE 4u
#define NTASI_AIC_IPI_LINE_COUNT 8u
#define NTASI_AIC_CSRT_PAYLOAD_SIZE 144u
#define NTASI_LINE_STATE_ENABLED 0x00000001u
/*
 * Bit 0 is INTERRUPT_CONTROLLER_HAS_LOCAL_UNIT (nthalext's ntsoc.h): "this
 * controller has per-processor state that every processor must initialize".
 *
 * It is the gate on the ONLY path an application processor has into
 * InitializeLocalUnit.  HalpInterruptInitializeLocalUnitForProcessor
 * (RVA 0x480a60 on the pinned 26200.8037 kernel) does
 *
 *     ldr  x19, [HalpInterruptController]
 *     ldr  w8,  [x19, #0xf4]        ; live record Capabilities
 *     tbz  w8,  #0, skip            ; no local unit -> nothing to do
 *     bl   HalpInterruptInitializeLocalUnit
 *
 * and HalpInterruptInitializeLocalUnit (0x48a0b8) is what calls
 * HalpMarkProcessorStarted (0x47f360), which sets the "started" byte at +0xf
 * of that processor's HAL start block.  HalpStartProcessor polls exactly that
 * byte 10000 times at 1 ms (0x47f930), so with this bit clear every AP start
 * burns ten seconds and then fails: KeStartAllProcessors declares a healthy,
 * barrier-parked AP dead, frees its KPCR, and stops starting processors.
 *
 * The boot processor does not need it -- it reaches AppleAicInitializeLocalUnit
 * through the GIC carrier's own local-unit hook, which is retired at handoff --
 * which is why a single-processor boot never showed this.
 */
#define NTASI_INTERRUPT_CAP_HAS_LOCAL_UNIT 0x00000001u
/*
 * Windows 26200 copies bit 1 from the selected controller's capability word
 * into the guard consumed by HalBeginSystemInterrupt and the generic dispatch
 * path.  Both the inbox BCM and GIC registrations set it; omitting it makes
 * every accepted hardware interrupt fail with bugcheck 0x5c/0x203.
 *
 * This name documents the observed ABI role rather than claiming a public SDK
 * definition for this private capability bit.
 */
#define NTASI_INTERRUPT_CAP_LINE_DISPATCH 0x00000002u
#define NTASI_INTERRUPT_CAP_IPI_ALL_INCLUDING_SELF 0x00000010u
#define NTASI_INTERRUPT_CAP_IPI_ALL_EXCLUDING_SELF 0x00000020u
#define NTASI_INTERRUPT_CAP_IPI_SELF 0x00000040u
/*
 * Bit 8 is INTERRUPT_CONTROLLER_REQUIRES_INTERRUPT_REMAPPING (nthalext's
 * ntsoc.h), NOT a "generate message" opt-in -- the older name below described
 * only the side effect that HalpInterruptGenerateMessage (RVA 0x47da60) calls
 * FunctionTable.GenerateMessage when it is set.  Setting it switches on the
 * whole interrupt-remapping branch, and HalpInterruptRegisterController
 * (0x499184..0x4991ac) clears it again under partition-manager conditions.
 * We must never set it: the default non-remapping path already produces the
 * address/data pair this platform needs.  The name is retained because the
 * registration code asserts on it by that name.
 */
#define NTASI_INTERRUPT_CAP_GENERATE_MESSAGE 0x00000100u
#define NTASI_AIC_IPI_PENDING 0x00000001u
#define NTASI_INTERRUPT_CAP_IPI_MASK                                      \
    (NTASI_INTERRUPT_CAP_IPI_ALL_INCLUDING_SELF |                         \
     NTASI_INTERRUPT_CAP_IPI_ALL_EXCLUDING_SELF |                         \
     NTASI_INTERRUPT_CAP_IPI_SELF)

typedef enum _INTERRUPT_TARGET_TYPE {
    InterruptTargetInvalid,
    InterruptTargetAllIncludingSelf,
    InterruptTargetAllExcludingSelf,
    InterruptTargetSelfOnly,
    InterruptTargetPhysical,
    InterruptTargetLogicalFlat,
    InterruptTargetLogicalClustered,
    InterruptTargetRemapIndex,
    InterruptTargetHypervisor,
} INTERRUPT_TARGET_TYPE;

typedef struct _INTERRUPT_TARGET {
    INTERRUPT_TARGET_TYPE Target;
    ULONG Reserved;
    union {
        ULONG PhysicalTarget;
        ULONG LogicalFlatTarget;
        ULONG RemapIndex;
        struct { ULONG ClusterId; ULONG ClusterMask; } LogicalCluster;
        struct {
            ULONG Low32;
            ULONG High32;
            ULONGLONG InterruptData;
        } HypervisorTarget;
    } u;
} INTERRUPT_TARGET;

typedef enum _INTERRUPT_RESULT {
    InterruptBeginFatalError,
    InterruptBeginLine,
    InterruptBeginSpurious,
    InterruptBeginVector,
    InterruptBeginNone,
} INTERRUPT_RESULT;

typedef struct _INTERRUPT_LINE {
    ULONG UnitId;
    LONG Line;
} INTERRUPT_LINE;

typedef struct _INTERRUPT_LINE_STATE {
    KINTERRUPT_POLARITY Polarity;
    UCHAR EmulateActiveBoth;
    UCHAR Reserved[3];
    KINTERRUPT_MODE TriggerMode;
    ULONG Flags;
    INTERRUPT_LINE Routing;
    INTERRUPT_TARGET ProcessorTarget;
    ULONG Vector;
    ULONG Priority;
} INTERRUPT_LINE_STATE;

typedef enum _KNOWN_CONTROLLER_TYPE {
    InterruptControllerInvalid,
    InterruptControllerPic,
    InterruptControllerApic,
    InterruptControllerGic,
    InterruptControllerGicV3,
    InterruptControllerGicV4,
    InterruptControllerBcm,
    InterruptControllerUnknown = 0x1000,
} KNOWN_CONTROLLER_TYPE;

typedef struct _INTERRUPT_FUNCTION_TABLE {
    NTSTATUS (*InitializeLocalUnit)(PVOID, ULONG, ULONG, ULONG, ULONG, PULONG);
    NTSTATUS (*InitializeIoUnit)(PVOID);
    VOID (*SetPriority)(PVOID, ULONG);
    NTSTATUS (*GetLocalUnitError)(PVOID);
    VOID (*ClearLocalUnitError)(PVOID);
    NTSTATUS (*GetLogicalId)(PVOID, INTERRUPT_TARGET *);
    NTSTATUS (*SetLogicalId)(PVOID, INTERRUPT_TARGET *);
    INTERRUPT_RESULT (*AcceptAndGetSource)(PVOID, PLONG, PULONG);
    VOID (*EndOfInterrupt)(PVOID, ULONG);
    VOID (*FastEndOfInterrupt)(VOID);
    NTSTATUS (*SetLineState)(PVOID, INTERRUPT_LINE *, INTERRUPT_LINE_STATE *);
    NTSTATUS (*RequestInterrupt)(PVOID, INTERRUPT_LINE *, INTERRUPT_TARGET *,
                                 ULONG, INTERRUPT_LINE *);
    NTSTATUS (*StartProcessor)(PVOID, ULONG, PVOID, ULONG);
    NTSTATUS (*GenerateMessage)(PVOID, INTERRUPT_LINE_STATE *, PULONGLONG,
                                PULONGLONG);
    NTSTATUS (*ConvertId)(PVOID, PULONG, INTERRUPT_TARGET *, UCHAR);
    NTSTATUS (*SaveLocalInterrupts)(PVOID, PVOID);
    NTSTATUS (*ReplayLocalInterrupts)(PVOID, PVOID);
    NTSTATUS (*DeinitializeLocalUnit)(PVOID);
    NTSTATUS (*DeinitializeIoUnit)(PVOID);
    INTERRUPT_RESULT (*QueryAndGetSource)(PVOID, PLONG, PULONG, PUCHAR);
    VOID (*DeactivateInterrupt)(PVOID, ULONG);
    VOID (*DirectedEndOfInterrupt)(PVOID, ULONG, ULONG);
    NTSTATUS (*QueryLocalUnitInfo)(PVOID, ULONG, PULONG, PULONG,
                                   KINTERRUPT_MODE *, KINTERRUPT_MODE *);
    NTSTATUS (*QueryPendingState)(PVOID, INTERRUPT_LINE *, PUCHAR, PUCHAR);
    VOID (*CaptureGlobalCrashdumpState)(PVOID);
    VOID (*CaptureProcessorCrashdumpState)(PVOID, ULONG);
} INTERRUPT_FUNCTION_TABLE;

typedef struct _INTERRUPT_INITIALIZATION_BLOCK {
    SOC_INITIALIZATION_HEADER Header;
    INTERRUPT_FUNCTION_TABLE FunctionTable;
    PVOID InternalData;
    ULONG InternalDataSize;
    KNOWN_CONTROLLER_TYPE KnownType;
    ULONG UnitId;
    ULONG Capabilities;
    ULONG MaxPriority;
    ULONG MaxClusterSize;
    ULONG MaxClusters;
    ULONG InterruptReplayDataSize;
} INTERRUPT_INITIALIZATION_BLOCK, *PINTERRUPT_INITIALIZATION_BLOCK;

typedef enum _INTERRUPT_LINE_TYPE {
    InterruptLineInvalidType,
    InterruptLineUnusable,
    InterruptLineStandardPin,
    InterruptLineProcessorLocal,
    InterruptLineSoftwareOnly,
    InterruptLineSoftwareOnlyProcessorLocal,
    InterruptLineOutputPin,
    InterruptLineMsi,
} INTERRUPT_LINE_TYPE;

typedef enum _INTERRUPT_LINE_SUBTYPE {
    InterruptLineSubTypeNone,
    InterruptLineSubTypeV2m,
    InterruptLineSubTypeLpi,
} INTERRUPT_LINE_SUBTYPE;

typedef struct _INTERRUPT_LINE_INITIALIZATION_BLOCK {
    ULONG ControllerId;
    LONG MinLine;
    LONG MaxLine;
    INTERRUPT_LINE_TYPE Type;
    INTERRUPT_LINE_SUBTYPE SubType;
    ULONG ControllerIdForOutput;
    ULONG GsiBase;
    ULONGLONG MsiAddress;
    ULONG MsiData;
} INTERRUPT_LINE_INITIALIZATION_BLOCK, *PINTERRUPT_LINE_INITIALIZATION_BLOCK;

typedef NTSTATUS (*NTASI_HALP_REGISTER_CONTROLLER)(
    PINTERRUPT_INITIALIZATION_BLOCK, ULONG, PULONGLONG);
typedef NTSTATUS (*NTASI_HALP_REGISTER_LINE)(
    PINTERRUPT_LINE_INITIALIZATION_BLOCK);
typedef PVOID (*NTASI_HALP_LOOKUP_CONTROLLER)(ULONG);

typedef struct _NTASI_AIC_CONTEXT {
    struct ntasi_aic_native_firmware Firmware;
    struct ntasi_aic_native_layout Layout;
    /*
     * Interrupts may nest between AcceptAndGetSource and EOI. AIC EVENT is
     * destructive and auto-masks each accepted hardware source, so every
     * acknowledge token must survive until its matching EOI. Windows does
     * not guarantee LIFO controller-EOI order: it can EOI an outer IPI while
     * a later hardware token remains active. Keep a bounded per-CPU token set;
     * removal compacts the live prefix without changing the other owners.
     */
    struct ntasi_aic_native_active_event
        Active[NTASI_AIC_MAX_CPUS][NTASI_AIC_MAX_ACTIVE_DEPTH];
    volatile LONG ActiveDepth[NTASI_AIC_MAX_CPUS];
    volatile ULONG MaxActiveDepth;
    volatile ULONG LastAcceptFatalReason;
    volatile ULONG LastAcceptFatalCpu;
    volatile ULONG LastAcceptFatalRaw;
    volatile ULONG LastAcceptFatalActiveRaw;
    volatile UCHAR *Registers;
    PHYSICAL_ADDRESS PhysicalBase;
    volatile UCHAR *EventRegisters;
    PHYSICAL_ADDRESS EventPhysicalBase;
    ULONG HalExtHandle;
    ULONG ProcessorCount;
    ULONGLONG Mpidrs[NTASI_AIC_MAX_CPUS];
    volatile LONG64 ProcessorPresent;
    volatile LONG64 InitializedProcessorMask;
    volatile LONG HandoffStarted;
    volatile LONG PsciRegistrationStarted;
    volatile LONG BspHandoffComplete;
    volatile LONG LocalEnabled[NTASI_AIC_MAX_CPUS];
    volatile LONG PendingIpiMask[NTASI_AIC_MAX_CPUS];
    volatile LONG CurrentPriority[NTASI_AIC_MAX_CPUS];
    volatile LONG Enabled[NTASI_AIC_BITMAP_WORDS];
    UCHAR LinePriority[NTASI_AIC_MAX_FLAT_IRQS];
    UCHAR TargetCpu[NTASI_AIC_MAX_FLAT_IRQS];
    NTASI_HALP_REGISTER_CONTROLLER RegisterController;
    NTASI_HALP_REGISTER_LINE RegisterLine;
    NTASI_HALP_LOOKUP_CONTROLLER LookupController;
    volatile LONG *ControllerCount;
    PVOID CarrierInternalData;
    PVOID CarrierInitializeLocalUnit;
    PVOID CarrierSetLineState;
    ULONG GicLocalOriginalInstructions[2];
    ULONG GicLocalHookInstructions[2];
    ULONG GicLineOriginalInstructions[2];
    ULONG GicLineHookInstructions[2];
    ULONG PsciStartOriginalInstruction;
    ULONG PsciStartHookInstruction;
    volatile UCHAR *RegistrationAllowedAlias;
    ULONG RegistrationAllowedAliasOffset;
    PVOID DeferredOurs;
    PVOID DeferredCarrier;
    PVOID DeferredListHead;
    volatile UCHAR *KernelBase;
    BOOLEAN Initialized;
    BOOLEAN LinesRegistered;
    BOOLEAN Registered;
    BOOLEAN CarrierRemoved;
    BOOLEAN DeferredCarrierHandoff;
    BOOLEAN ControllerRegistered;
    BOOLEAN GicLocalHookInstalled;
    BOOLEAN GicLineHookInstalled;
    BOOLEAN PsciStartHookInstalled;
    BOOLEAN CarrierLineStateCaptured;
    /*
     * HalRequestClockInterrupt can request an architected processor-local
     * timer line on another CPU.  AIC2 has no MMIO software-set bit for those
     * FIQ sources, so use a Fast-IPI only as the wake transport and retain the
     * requested Windows line here until AcceptAndGetSource consumes it.
     * Keep this field at the tail so established live-debug offsets remain
     * stable.
     */
    volatile LONG PendingLocalRequestMask[NTASI_AIC_MAX_CPUS];
    /*
     * Deferred-handoff bookkeeping. Appended at the tail so every established
     * live-debug offset above stays where it was.
     *
     * HighLinesGrafted is the one-shot for NtasiGraftHighStandardLines(): the
     * graft moves records off our registration list, so it is not idempotent
     * and now has two possible callers (the PSCI CPU_ON wrapper on a machine
     * that starts APs, and the carrier SetLineState hook on one that does
     * not). HandoffMutated marks the point inside the conversion past which a
     * refusal can no longer be retried or degraded. HandoffAttemptActive keeps
     * the SetLineState-driven attempt from re-entering itself, and the two
     * *Logged fields keep the repeating "not yet" probes from flooding the
     * 32-entry trace ring.
     */
    volatile LONG HighLinesGrafted;
    volatile LONG HandoffAttemptActive;
    volatile LONG HandoffEnterLogged;
    volatile LONG HandoffYoungLogged;
    BOOLEAN HandoffMutated;
} NTASI_AIC_CONTEXT, *PNTASI_AIC_CONTEXT;

C_ASSERT(sizeof(INTERRUPT_TARGET) == 24);
C_ASSERT(sizeof(INTERRUPT_LINE_STATE) == 56);
C_ASSERT(sizeof(INTERRUPT_FUNCTION_TABLE) == 208);
C_ASSERT(sizeof(INTERRUPT_INITIALIZATION_BLOCK) == 256);
C_ASSERT(sizeof(INTERRUPT_LINE_INITIALIZATION_BLOCK) == 48);
/*
 * Field offsets recovered from the pinned 26200.8037 kernel rather than from
 * any SDK header, and asserted here so a struct edit can never silently
 * desynchronise this private ABI.
 *
 * HalpInterruptRegisterController (RVA 0x49904c..0x4992b8) reads:
 *   +0x00 Header.Version   (must be 1)      +0x04 Header.TableSize (must be 0x100)
 *   +0x08 FunctionTable    (26 pointers)    +0xd8 InternalData
 *   +0xe0 InternalDataSize                  +0xe4 KnownType (accepts only 3, 4, 6)
 *   +0xe8 Identifier                        +0xec Capabilities (valid bits 0..11)
 *   +0xf0 MaxPriority      +0xf4 MaxClusterSize      +0xf8 MaxClusters
 * and GenerateMessage is function-table index 13, i.e. block +0x70.
 *
 * HalpInterruptRegisterLine (0x4993a0) reads the line block as:
 *   +0x00 ControllerId  +0x04 MinLine  +0x08 MaxLine (EXCLUSIVE; MinLine >=
 *   MaxLine is rejected)  +0x0c Type  +0x10 SubType  +0x14
 *   ControllerIdForOutput  +0x18 GsiBase  +0x20 MsiAddress  +0x28 MsiData.
 */
C_ASSERT(FIELD_OFFSET(INTERRUPT_INITIALIZATION_BLOCK, FunctionTable) == 0x08);
C_ASSERT(FIELD_OFFSET(INTERRUPT_INITIALIZATION_BLOCK, InternalData) == 0xd8);
C_ASSERT(FIELD_OFFSET(INTERRUPT_INITIALIZATION_BLOCK, KnownType) == 0xe4);
C_ASSERT(FIELD_OFFSET(INTERRUPT_INITIALIZATION_BLOCK, UnitId) == 0xe8);
C_ASSERT(FIELD_OFFSET(INTERRUPT_INITIALIZATION_BLOCK, Capabilities) == 0xec);
C_ASSERT(FIELD_OFFSET(INTERRUPT_INITIALIZATION_BLOCK, MaxClusterSize) == 0xf4);
C_ASSERT(FIELD_OFFSET(INTERRUPT_INITIALIZATION_BLOCK, MaxClusters) == 0xf8);
C_ASSERT(FIELD_OFFSET(INTERRUPT_FUNCTION_TABLE, GenerateMessage) == 0x68);
C_ASSERT(FIELD_OFFSET(INTERRUPT_LINE_INITIALIZATION_BLOCK, Type) == 0x0c);
C_ASSERT(FIELD_OFFSET(INTERRUPT_LINE_INITIALIZATION_BLOCK, SubType) == 0x10);
C_ASSERT(FIELD_OFFSET(INTERRUPT_LINE_INITIALIZATION_BLOCK, GsiBase) == 0x18);
C_ASSERT(FIELD_OFFSET(INTERRUPT_LINE_INITIALIZATION_BLOCK, MsiAddress) == 0x20);
C_ASSERT(FIELD_OFFSET(INTERRUPT_LINE_INITIALIZATION_BLOCK, MsiData) == 0x28);
/* KnownType 4 (GicV3) is one of the three the kernel accepts. */
C_ASSERT(InterruptControllerGicV3 == 4);
/* Bit 0 is the per-processor local-unit gate; APs need it. */
C_ASSERT(NTASI_INTERRUPT_CAP_HAS_LOCAL_UNIT == 0x1);
/* Bit 8 is the remapping opt-in, and must stay clear of our IPI capabilities. */
C_ASSERT(NTASI_INTERRUPT_CAP_GENERATE_MESSAGE == 0x100);
C_ASSERT(InterruptLineStandardPin == NTASI_AIC2_HAL_LINE_STANDARD_PIN);
C_ASSERT(InterruptLineMsi == NTASI_AIC2_HAL_LINE_MSI);
C_ASSERT(InterruptLineSubTypeNone == NTASI_AIC2_HAL_LINE_SUBTYPE_NONE);
C_ASSERT(InterruptLineSubTypeV2m == NTASI_AIC2_HAL_LINE_SUBTYPE_V2M);
C_ASSERT((NTASI_INTERRUPT_CAP_IPI_MASK &
          NTASI_INTERRUPT_CAP_GENERATE_MESSAGE) == 0);
/*
 * The portable line-state admission rule in drivers/AppleAic/aic_target.c is
 * host-tested against its own enum values; pin them to the WDK ones here so a
 * divergence is a build error rather than a 0xA0 on hardware.
 */
C_ASSERT(LevelSensitive == NTASI_AIC_TRIGGER_LEVEL_SENSITIVE);
C_ASSERT(Latched == NTASI_AIC_TRIGGER_LATCHED);
C_ASSERT(InterruptPolarityUnknown == NTASI_AIC_POLARITY_UNKNOWN);
C_ASSERT(InterruptActiveHigh == NTASI_AIC_POLARITY_ACTIVE_HIGH);
C_ASSERT(InterruptActiveLow == NTASI_AIC_POLARITY_ACTIVE_LOW);
C_ASSERT(InterruptActiveBoth == NTASI_AIC_POLARITY_ACTIVE_BOTH);

#endif
