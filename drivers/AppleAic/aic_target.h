/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AIC_TARGET_H
#define NTASI_AIC_TARGET_H

#include <stdint.h>

/* Numeric values match the private Windows INTERRUPT_TARGET_TYPE ABI. */
enum ntasi_aic_target_type {
    NTASI_AIC_TARGET_INVALID = 0,
    NTASI_AIC_TARGET_ALL_INCLUDING_SELF = 1,
    NTASI_AIC_TARGET_ALL_EXCLUDING_SELF = 2,
    NTASI_AIC_TARGET_SELF_ONLY = 3,
    NTASI_AIC_TARGET_PHYSICAL = 4,
    NTASI_AIC_TARGET_LOGICAL_FLAT = 5,
    NTASI_AIC_TARGET_LOGICAL_CLUSTERED = 6,
    NTASI_AIC_TARGET_REMAP_INDEX = 7,
    NTASI_AIC_TARGET_HYPERVISOR = 8,
};

enum ntasi_aic_target_result {
    NTASI_AIC_TARGET_OK = 0,
    NTASI_AIC_TARGET_ERR_ARGUMENT = -1,
    NTASI_AIC_TARGET_ERR_UNSUPPORTED = -2,
    NTASI_AIC_TARGET_ERR_EMPTY = -3,
};

/*
 * Resolve a Windows interrupt target to the one CPU accepted by AIC1's
 * TARGET_CPU register. For logical-cluster targets, value0 is ClusterId and
 * value1 is ClusterMask; all other target forms use value0 only.
 */
int ntasi_aic_target_resolve_single(uint32_t type,
                                    uint32_t value0,
                                    uint32_t value1,
                                    uint64_t present_mask,
                                    uint32_t current_cpu,
                                    uint32_t processor_count,
                                    uint32_t *target_cpu);

/* Match Windows' ARM interrupt-controller local-unit identifier encoding. */
uint32_t ntasi_aic_compact_mpidr(uint64_t mpidr);

/*
 * Resolve a Windows interrupt target to the complete set of processors the
 * line may legitimately be dispatched on, rather than the single CPU AIC1's
 * TARGET_CPU register accepts.
 *
 * AIC2/AIC3 have no OS-programmable per-IRQ target register, so hardware may
 * accept a peripheral IRQ on any online core.  Windows, however, installs the
 * vector's ISR only on the processors in the connection's affinity mask, and
 * hands that mask to the controller as the SetLineState ProcessorTarget.  On
 * the captured 26200 kernel, exact PE disassembly with public-name
 * corroboration shows KeConnectInterrupt iterating the caller-built
 * KINTERRUPT array and installing one object on each selected processor before
 * HalpInterruptSetLineState invokes the controller callback.  Controller
 * registration and SetLineState therefore cannot broaden the ISR connection.
 * A delivery outside the mask therefore finds a NULL per-CPU ISR slot and
 * bugchecks TRAP_CAUSE_UNKNOWN 0x12.  Recording the whole admissible set is
 * what lets the accept path forward such a delivery to a CPU that can service
 * it instead of dispatching it where no ISR exists.
 *
 * mpidrs/processor_count describe the live compact-MPIDR table so the
 * topology-aware physical and logical-cluster forms resolve exactly as
 * AppleAicRequestInterrupt already resolves them.
 */
int ntasi_aic_target_resolve_mask(uint32_t type,
                                  uint32_t value0,
                                  uint32_t value1,
                                  const uint64_t *mpidrs,
                                  uint64_t present_mask,
                                  uint32_t current_cpu,
                                  uint32_t processor_count,
                                  uint64_t *allowed_mask);

enum ntasi_aic_forward_decision {
    NTASI_AIC_FORWARD_LOCAL = 0,
    NTASI_AIC_FORWARD_REMOTE = 1,
};

/*
 * Decide whether an accepted hardware line may be dispatched on the accepting
 * processor, or must be forwarded to one that carries the ISR.
 *
 * Deliberately fail-open to local dispatch: an unknown (zero) admissible set
 * or an admissible set with no present processor preserves the historical
 * behaviour instead of stranding a real device interrupt.  Only a known set
 * that positively excludes the current CPU produces a forward.
 */
int ntasi_aic_forward_select(uint64_t allowed_mask,
                             uint64_t present_mask,
                             uint32_t current_cpu,
                             uint32_t *target_cpu);

/* Resolve the topology-aware target forms used once Windows forms clusters. */
int ntasi_aic_target_resolve_physical_mpidr(const uint64_t *mpidrs,
                                            uint64_t present_mask,
                                            uint32_t processor_count,
                                            uint32_t physical_target,
                                            uint32_t *target_cpu);
int ntasi_aic_target_resolve_cluster_mpidr(const uint64_t *mpidrs,
                                           uint64_t present_mask,
                                           uint32_t processor_count,
                                           uint32_t cluster_id,
                                           uint32_t cluster_mask,
                                           uint64_t *flat_mask);

/* Numeric values match the Windows KINTERRUPT_MODE / KINTERRUPT_POLARITY ABI. */
enum ntasi_aic_trigger_mode {
    NTASI_AIC_TRIGGER_LEVEL_SENSITIVE = 0,
    NTASI_AIC_TRIGGER_LATCHED = 1,
};

enum ntasi_aic_polarity {
    NTASI_AIC_POLARITY_UNKNOWN = 0,
    NTASI_AIC_POLARITY_ACTIVE_HIGH = 1,
    NTASI_AIC_POLARITY_ACTIVE_LOW = 2,
    NTASI_AIC_POLARITY_ACTIVE_BOTH = 3,
};

/*
 * Can this controller express the line state Windows is asking for?
 *
 * The answer decides whether AppleAicSetLineState returns STATUS_NOT_SUPPORTED,
 * and a negative NTSTATUS from that call is UNRECOVERABLE when the caller is
 * KiIntSteerSetDestination: it bugchecks 0xA0 INTERNAL_POWER_ERROR with
 * Arg2 0x102 and Arg4 0xC00000BB.  So the rule is deliberately the widest one
 * that is still honest, and it lives here rather than inline in the HAL
 * extension so it can be pinned by host tests.
 *
 * AICv2/v3 have no trigger-mode and no polarity register at all -- every line
 * is level-sensitive and active-high by construction -- so the only states we
 * genuinely cannot serve are the ones that ask for a DIFFERENT electrical
 * behaviour on a line we are being asked to enable.
 *
 * Returns 1 when the state is expressible, 0 otherwise.
 */
int ntasi_aic_line_state_is_expressible(uint32_t trigger_mode,
                                        uint32_t polarity,
                                        int emulate_active_both,
                                        int enabled);

#endif
