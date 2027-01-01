/* SPDX-License-Identifier: MIT */
#include "AppleNvmeCore.h"

const struct ntasi_ans_hw ntasi_ans_hw_t8015 = {
    .submission_mode = NTASI_ANS_SUBMISSION_CONVENTIONAL,
    .max_queue_depth = 16,
    .admin_queue_depth = 16,
    .io_command_stride = 128,
    .linear_sq_ctrl_present = false,
    .prp_null_check_ctrl_present = false,
    .max_pend_cmds_ctrl_present = false,
    .secure_io_queue_registers = false,
};

const struct ntasi_ans_hw ntasi_ans_hw_t8103 = {
    .submission_mode = NTASI_ANS_SUBMISSION_LINEAR_NVMMU,
    .max_queue_depth = 64,
    .admin_queue_depth = 2,
    .io_command_stride = NTASI_ANS_SQE_SIZE,
    .linear_sq_ctrl_present = true,
    .prp_null_check_ctrl_present = true,
    .max_pend_cmds_ctrl_present = true,
    .secure_io_queue_registers = false,
};

/* M3/T603x ANS2 keeps the single-BAR linear NVMMU layout (LINEAR_SQ_CTRL at
 * +0x24908 and MAX_PEND_CMDS_CTRL at +0x201c), but omits the legacy +0x24008
 * UNKNOWN_CTRL register: accessing +0x24008 raises a synchronous fabric SError
 * (verified on live J516c/T6031). */
const struct ntasi_ans_hw ntasi_ans_hw_t603x = {
    .submission_mode = NTASI_ANS_SUBMISSION_LINEAR_NVMMU,
    .max_queue_depth = 64,
    .admin_queue_depth = 2,
    .io_command_stride = NTASI_ANS_SQE_SIZE,
    .linear_sq_ctrl_present = true,
    .prp_null_check_ctrl_present = false,
    .max_pend_cmds_ctrl_present = true,
    .secure_io_queue_registers = false,
};

/* ASC wrapper v6 with `nvme-secure-bar`.  This is the contract carried by
 * T8142/M5 and by the production T6040/T6041 device trees: standard NVMe
 * registers and queue admission live in the split controller aperture, while
 * BOOT_STATUS and the NVMMU block remain in the ANS aperture. */
const struct ntasi_ans_hw ntasi_ans_hw_secure_bar = {
    .submission_mode = NTASI_ANS_SUBMISSION_LINEAR_NVMMU,
    .max_queue_depth = 64,
    .admin_queue_depth = 2,
    .io_command_stride = NTASI_ANS_SQE_SIZE,
    .linear_sq_ctrl_present = false,
    .prp_null_check_ctrl_present = false,
    .max_pend_cmds_ctrl_present = false,
    .secure_io_queue_registers = true,
    .tcb_opcode_zero = true,
    /* aura/m1n1 and Mu only ever drive this contract one command at a time on
     * tag 0.  Zeroed files were found on a T8142 running 64 tags; whether the
     * depth was a cause is not isolated, so stay at one until a deeper queue
     * is shown to keep data. */
    .default_queue_depth = 1,
    .split_nvme_bar = true,
};

/* T8152/M6 (`nvme-secure-reg-layout` + ASCWrap-v8 + SARTv4): single reg[3]
 * NVMe+NVMMU window where AQA/ASQ/ACQ and secure I/O queue registers shift by
 * +0x4000 and LINEAR_SQ_CTRL moves into the NVMMU block at +0x2813c. */
const struct ntasi_ans_hw ntasi_ans_hw_t8152 = {
    .submission_mode = NTASI_ANS_SUBMISSION_LINEAR_NVMMU,
    .max_queue_depth = 64,
    .admin_queue_depth = 2,
    .io_command_stride = NTASI_ANS_SQE_SIZE,
    .linear_sq_ctrl_present = true,
    .prp_null_check_ctrl_present = false,
    .max_pend_cmds_ctrl_present = false,
    .secure_io_queue_registers = true,
    .split_nvme_bar = false,
    .queue_reg_shift = NTASI_ANS_REG_SECURE_QREG_SHIFT,
    .linear_sq_ctrl_offset = NTASI_ANS_REG_SECURE_LINEAR_SQ_CTRL,
};

uint64_t ntasi_ans_async_tags(const struct ntasi_ans_hw *hw, uint32_t slots,
                              uint32_t limit)
{
    bool shared = hw->submission_mode == NTASI_ANS_SUBMISSION_LINEAR_NVMMU;
    uint32_t tag = shared ? hw->admin_queue_depth : 0;
    uint32_t end = shared && slots != 0 ? slots - 1u : slots;
    uint64_t tags = 0;

    for (; tag < end && tag < 64u && limit != 0; ++tag, --limit)
        tags |= UINT64_C(1) << tag;
    return tags;
}

uint32_t ntasi_ans_queue_depth_limit(const struct ntasi_ans_hw *hw,
                                     uint32_t requested, uint32_t cap)
{
    uint64_t tags = ntasi_ans_async_tags(hw, hw->max_queue_depth, cap);
    uint32_t wanted = requested != 0 ? requested : hw->default_queue_depth;
    uint32_t limit = 0;

    for (; tags != 0; tags &= tags - 1u)
        ++limit;
    if (wanted != 0 && wanted < limit)
        limit = wanted;
    return limit == 0 ? 1u : limit;
}

uint32_t ntasi_ans_pmgr_power_on_value(uint32_t current)
{
    /*
     * Match Asahi Linux e8efe09d4f378992c890d181d65e2ed8d8cb1194
     * drivers/pmdomain/apple/pmgr-pwrstate.c:
     * apple_pmgr_ps_set(..., APPLE_PMGR_PS_ACTIVE, true).  An ACTIVE
     * transition clears both control bits left by a prior power/reset cycle.
     * Merely observing ACTUAL=ACTIVE is insufficient because DEV_DISABLE or
     * PS_RESET may still prevent the subsequent ps_ans2 reset transaction.
     */
    return (current & ~(NTASI_ANS_PMGR_DEV_DISABLE |
                        NTASI_ANS_PMGR_PS_RESET |
                        NTASI_ANS_PMGR_AUTO_ENABLE |
                        NTASI_ANS_PMGR_FLAGS |
                        NTASI_ANS_PMGR_TARGET_MASK)) |
           NTASI_ANS_PMGR_TARGET_ACTIVE;
}

uint32_t ntasi_ans_pmgr_auto_enable_value(uint32_t programmed)
{
    return programmed | NTASI_ANS_PMGR_AUTO_ENABLE;
}

/*
 * True when the domain is already in the steady ACTIVE state we would be
 * programming it into, so no write is required.
 *
 * Measured on live J414s/T6020 (2026-07-30): iBoot leaves ANS2, APCIE_ST,
 * APCIE_ST_SYS and APCIE_ST1_SYS all at ACTUAL=0xf TARGET=0xf before any
 * software touches them, and m1n1's pmgr_init() only ever powers inactive
 * PARENTS up -- it never powers anything down.  So this is the common path
 * on this hardware and it must not thrash state or add latency.
 *
 * ACTUAL==ACTIVE alone is deliberately NOT sufficient: a domain can read
 * ACTUAL=0xf while DEV_DISABLE or PS_RESET is still latched from a previous
 * power/reset cycle, and those bits would block the later ps_ans2 reset
 * transaction.  Such a domain still gets the corrective write.
 */
static bool ntasi_ans_pmgr_is_steady_active(uint32_t value)
{
    return (value & NTASI_ANS_PMGR_ACTUAL_MASK) ==
               NTASI_ANS_PMGR_ACTUAL_ACTIVE &&
           (value & NTASI_ANS_PMGR_TARGET_MASK) ==
               NTASI_ANS_PMGR_TARGET_ACTIVE &&
           (value & (NTASI_ANS_PMGR_DEV_DISABLE |
                     NTASI_ANS_PMGR_PS_RESET)) == 0;
}

int ntasi_ans_pmgr_power_on(const struct ntasi_ans_pmgr_reset_ops *ops,
                            void *opaque, uint32_t poll_limit)
{
    uint32_t programmed;
    uint32_t current;
    uint32_t index;

    if (ops == NULL || ops->read32 == NULL || ops->write32 == NULL ||
        ops->stall_us == NULL || poll_limit == 0)
        return NTASI_ANS_PMGR_POWER_ERR_ARGUMENT;

    current = ops->read32(opaque);
    if (ntasi_ans_pmgr_is_steady_active(current))
        return NTASI_ANS_PMGR_POWER_OK_ALREADY_ACTIVE;

    programmed = ntasi_ans_pmgr_power_on_value(current);
    ops->write32(opaque, programmed);
    for (index = 0; index < poll_limit; ++index) {
        if ((ops->read32(opaque) & NTASI_ANS_PMGR_ACTUAL_MASK) ==
            NTASI_ANS_PMGR_ACTUAL_ACTIVE) {
            ops->write32(opaque,
                         ntasi_ans_pmgr_auto_enable_value(programmed));
            return NTASI_ANS_PMGR_POWER_OK;
        }
        ops->stall_us(opaque, 1);
    }
    return NTASI_ANS_PMGR_POWER_ERR_TIMEOUT;
}

/*
 * The single source of truth for ANS power-domain ordering and for which
 * ACPI _CRS resource carries which domain.  Resource indices are the ABI
 * documented in Mu's AcpiPlatformDxe/AcpiPlatform.c:
 *   3: ANS2   4: APCIE_ST   5: APCIE_ST_SYS   6: APCIE_ST1_SYS
 * Note the emission order (ANS2 first) is deliberately NOT the bring-up
 * order (APCIE_ST first); that is exactly why this mapping is explicit.
 */
const struct ntasi_ans_pmgr_domain_step
    ntasi_ans_pmgr_power_sequence[NTASI_ANS_PMGR_DOMAIN_COUNT] = {
    {NTASI_ANS_PMGR_DOMAIN_APCIE_ST, 4,
     NTASI_ANS_PMGR_OFFSET_APCIE_ST, "APCIE_ST"},
    {NTASI_ANS_PMGR_DOMAIN_ANS2, 3,
     NTASI_ANS_PMGR_OFFSET_ANS2, "ANS2"},
    {NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS, 5,
     NTASI_ANS_PMGR_OFFSET_APCIE_ST_SYS, "APCIE_ST_SYS"},
    {NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS, 6,
     NTASI_ANS_PMGR_OFFSET_APCIE_ST1_SYS, "APCIE_ST1_SYS"},
};

static const struct ntasi_ans_pmgr_soc_layout ntasi_ans_pmgr_soc_layouts[] = {
    {
        "T8103", NTASI_ANS_T8103_ASC_BASE, NTASI_ANS_PMGR_T8103_BASE,
        {
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST] =
                NTASI_ANS_PMGR_T8103_OFFSET_APCIE_ST,
            [NTASI_ANS_PMGR_DOMAIN_ANS2] =
                NTASI_ANS_PMGR_T8103_OFFSET_ANS2,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] = 0,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] = 0,
        },
        {
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST] = NTASI_ANS_PMGR_POLICY_REQUIRED,
            [NTASI_ANS_PMGR_DOMAIN_ANS2] = NTASI_ANS_PMGR_POLICY_REQUIRED,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] = NTASI_ANS_PMGR_POLICY_ABSENT,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] = NTASI_ANS_PMGR_POLICY_ABSENT,
        },
        {"APCIE_ST", "ANS2", "(absent)", "(absent)"},
        {0},
        0x8103u, 0u,
    },
    {
        "T8112", NTASI_ANS_T8112_ASC_BASE, NTASI_ANS_PMGR_T8112_BASE,
        {
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST] =
                NTASI_ANS_PMGR_T8112_OFFSET_APCIE_ST,
            [NTASI_ANS_PMGR_DOMAIN_ANS2] =
                NTASI_ANS_PMGR_T8112_OFFSET_ANS,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] = 0,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] = 0,
        },
        {
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST] = NTASI_ANS_PMGR_POLICY_REQUIRED,
            [NTASI_ANS_PMGR_DOMAIN_ANS2] = NTASI_ANS_PMGR_POLICY_REQUIRED,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] = NTASI_ANS_PMGR_POLICY_ABSENT,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] = NTASI_ANS_PMGR_POLICY_ABSENT,
        },
        {"APCIE_ST", "ANS", "(absent)", "(absent)"},
        {0},
        0x8112u, 0u,
    },
    {
        "T6000/T6001", NTASI_ANS_T600X_ASC_BASE, NTASI_ANS_PMGR_T600X_BASE,
        {
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST] =
                NTASI_ANS_PMGR_T600X_OFFSET_APCIE_ST,
            [NTASI_ANS_PMGR_DOMAIN_ANS2] =
                NTASI_ANS_PMGR_T600X_OFFSET_ANS2,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] =
                NTASI_ANS_PMGR_T600X_OFFSET_APCIE_ST_SYS,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] =
                NTASI_ANS_PMGR_T600X_OFFSET_APCIE_ST1_SYS,
        },
        {
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST] = NTASI_ANS_PMGR_POLICY_REQUIRED,
            [NTASI_ANS_PMGR_DOMAIN_ANS2] = NTASI_ANS_PMGR_POLICY_REQUIRED,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] = NTASI_ANS_PMGR_POLICY_REQUIRED,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] = NTASI_ANS_PMGR_POLICY_REQUIRED,
        },
        {"APCIE_ST", "ANS2", "APCIE_ST_SYS", "APCIE_ST1_SYS"},
        {[NTASI_ANS_PMGR_DOMAIN_ANS2] = NTASI_ANS_PMGR_T600X_EAST_BASE},
        0x6000u, 0x6001u,
    },
    {
        "T602x", NTASI_ANS_T602X_ASC_BASE, NTASI_ANS_PMGR_T602X_EAST_BASE,
        {
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST] = NTASI_ANS_PMGR_OFFSET_APCIE_ST,
            [NTASI_ANS_PMGR_DOMAIN_ANS2] = NTASI_ANS_PMGR_OFFSET_ANS2,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] =
                NTASI_ANS_PMGR_OFFSET_APCIE_ST_SYS,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] =
                NTASI_ANS_PMGR_OFFSET_APCIE_ST1_SYS,
        },
        {
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST] = NTASI_ANS_PMGR_POLICY_REQUIRED,
            [NTASI_ANS_PMGR_DOMAIN_ANS2] = NTASI_ANS_PMGR_POLICY_REQUIRED,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] = NTASI_ANS_PMGR_POLICY_REQUIRED,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] = NTASI_ANS_PMGR_POLICY_REQUIRED,
        },
        {"APCIE_ST", "ANS2", "APCIE_ST_SYS", "APCIE_ST1_SYS"},
        {0},
        0x6020u, 0x6021u,
    },
    {
        "T6030", NTASI_ANS_T6030_ASC_BASE, NTASI_ANS_PMGR_T6030_BASE,
        {
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST] =
                NTASI_ANS_PMGR_T6030_OFFSET_APCIE_ST,
            [NTASI_ANS_PMGR_DOMAIN_ANS2] =
                NTASI_ANS_PMGR_T6030_OFFSET_ANS,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] =
                NTASI_ANS_PMGR_T6030_OFFSET_APCIE_ST_SYS,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] = 0,
        },
        {
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST] = NTASI_ANS_PMGR_POLICY_REQUIRED,
            [NTASI_ANS_PMGR_DOMAIN_ANS2] = NTASI_ANS_PMGR_POLICY_REQUIRED,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] = NTASI_ANS_PMGR_POLICY_REQUIRED,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] = NTASI_ANS_PMGR_POLICY_ABSENT,
        },
        {"APCIE_ST", "ANS", "APCIE_SYS_ST", "(absent)"},
        {0},
        0x6030u, 0u,
    },
    {
        "T8122", NTASI_ANS_T8122_ASC_BASE, NTASI_ANS_PMGR_T8122_BASE,
        {
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST] =
                NTASI_ANS_PMGR_T8122_OFFSET_APCIE_ST,
            [NTASI_ANS_PMGR_DOMAIN_ANS2] =
                NTASI_ANS_PMGR_T8122_OFFSET_ANS,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] = 0,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] = 0,
        },
        {
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST] = NTASI_ANS_PMGR_POLICY_REQUIRED,
            [NTASI_ANS_PMGR_DOMAIN_ANS2] = NTASI_ANS_PMGR_POLICY_REQUIRED,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] = NTASI_ANS_PMGR_POLICY_ABSENT,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] = NTASI_ANS_PMGR_POLICY_ABSENT,
        },
        {"APCIE_ST", "ANS", "(absent)", "(absent)"},
        {0},
        0x8122u, 0u,
    },
    {
        "T6031/T6034", NTASI_ANS_T6031_ASC_BASE, NTASI_ANS_PMGR_T6031_BASE,
        {
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST] =
                NTASI_ANS_PMGR_T6031_OFFSET_APCIE_ST,
            [NTASI_ANS_PMGR_DOMAIN_ANS2] =
                NTASI_ANS_PMGR_T6031_OFFSET_ANS,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] =
                NTASI_ANS_PMGR_T6031_OFFSET_APCIE_ST_SYS,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] =
                NTASI_ANS_PMGR_T6031_OFFSET_APCIE_ST1_SYS,
        },
        {
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST] = NTASI_ANS_PMGR_POLICY_REQUIRED,
            [NTASI_ANS_PMGR_DOMAIN_ANS2] = NTASI_ANS_PMGR_POLICY_REQUIRED,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] = NTASI_ANS_PMGR_POLICY_REQUIRED,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] = NTASI_ANS_PMGR_POLICY_REQUIRED,
        },
        {"APCIE_ST", "ANS", "APCIE_SYS_ST", "APCIE_SYS_ST1"},
        {0},
        0x6031u, 0x6034u,
    },
    {
        "T6040/T6041", NTASI_ANS_T604X_ASC_BASE, NTASI_ANS_PMGR_T604X_BASE,
        {
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST] =
                NTASI_ANS_PMGR_T604X_OFFSET_APCIE_ST,
            [NTASI_ANS_PMGR_DOMAIN_ANS2] =
                NTASI_ANS_PMGR_T604X_OFFSET_ANS,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] =
                NTASI_ANS_PMGR_T604X_OFFSET_APCIE_ST_SYS,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] =
                NTASI_ANS_PMGR_T604X_OFFSET_APCIE_ST1_SYS,
        },
        {
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST] = NTASI_ANS_PMGR_POLICY_REQUIRED,
            [NTASI_ANS_PMGR_DOMAIN_ANS2] = NTASI_ANS_PMGR_POLICY_REQUIRED,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] = NTASI_ANS_PMGR_POLICY_REQUIRED,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] = NTASI_ANS_PMGR_POLICY_REQUIRED,
        },
        {"APCIE_ST0", "ANS", "APCIE_SYS_ST0", "APCIE_SYS_ST1"},
        {0},
        0x6040u, 0x6041u,
    },
    {
        "T6050/T6051", NTASI_ANS_T6050_ASC_BASE, NTASI_ANS_PMGR_T6050_BASE,
        {
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST] =
                NTASI_ANS_PMGR_T6050_OFFSET_APCIE_ST0,
            [NTASI_ANS_PMGR_DOMAIN_ANS2] = NTASI_ANS_PMGR_T6050_OFFSET_ANS,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] =
                NTASI_ANS_PMGR_T6050_OFFSET_APCIE_SYS_ST0,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] = 0,
        },
        {
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST] = NTASI_ANS_PMGR_POLICY_REQUIRED,
            [NTASI_ANS_PMGR_DOMAIN_ANS2] = NTASI_ANS_PMGR_POLICY_REQUIRED,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] = NTASI_ANS_PMGR_POLICY_ADVISORY,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] = NTASI_ANS_PMGR_POLICY_ABSENT,
        },
        {"APCIE_ST0", "ANS", "APCIE_SYS_ST0", "(absent)"},
        {0},
        0x6050u, 0x6051u,
    },
    {
        "T8142", NTASI_ANS_T8142_ASC_BASE, NTASI_ANS_PMGR_T8142_BASE,
        {
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST] =
                NTASI_ANS_PMGR_T8142_OFFSET_APCIE_ST,
            [NTASI_ANS_PMGR_DOMAIN_ANS2] = NTASI_ANS_PMGR_T8142_OFFSET_ANS,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] =
                NTASI_ANS_PMGR_T8142_OFFSET_APCIE_ST_SYS,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] = 0,
        },
        {
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST] = NTASI_ANS_PMGR_POLICY_REQUIRED,
            [NTASI_ANS_PMGR_DOMAIN_ANS2] = NTASI_ANS_PMGR_POLICY_REQUIRED,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] = NTASI_ANS_PMGR_POLICY_ADVISORY,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] = NTASI_ANS_PMGR_POLICY_ABSENT,
        },
        {"APCIE_ST", "ANS", "APCIE_SYS_ST", "(absent)"},
        {0},
        0x8142u, 0u,
    },
    {
        "T8132", NTASI_ANS_T8132_ASC_BASE, NTASI_ANS_PMGR_T8132_BASE,
        {
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST] =
                NTASI_ANS_PMGR_T8132_OFFSET_APCIE_ST,
            [NTASI_ANS_PMGR_DOMAIN_ANS2] = NTASI_ANS_PMGR_T8132_OFFSET_ANS,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] =
                NTASI_ANS_PMGR_T8132_OFFSET_APCIE_ST_SYS,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] = 0,
        },
        {
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST] = NTASI_ANS_PMGR_POLICY_REQUIRED,
            [NTASI_ANS_PMGR_DOMAIN_ANS2] = NTASI_ANS_PMGR_POLICY_REQUIRED,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] = NTASI_ANS_PMGR_POLICY_REQUIRED,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] = NTASI_ANS_PMGR_POLICY_ABSENT,
        },
        {"APCIE_ST", "ANS", "APCIE_SYS_ST", "(absent)"},
        {0},
        0x8132u, 0u,
    },
    {
        "T8152", NTASI_ANS_T8152_ASC_BASE, NTASI_ANS_PMGR_T8152_BASE,
        {
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST] =
                NTASI_ANS_PMGR_T8152_OFFSET_APCIE_ST0,
            [NTASI_ANS_PMGR_DOMAIN_ANS2] = NTASI_ANS_PMGR_T8152_OFFSET_ANS,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] =
                NTASI_ANS_PMGR_T8152_OFFSET_APCIE_SYS_ST0,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] = 0,
        },
        {
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST] = NTASI_ANS_PMGR_POLICY_REQUIRED,
            [NTASI_ANS_PMGR_DOMAIN_ANS2] = NTASI_ANS_PMGR_POLICY_REQUIRED,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] = NTASI_ANS_PMGR_POLICY_ADVISORY,
            [NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] = NTASI_ANS_PMGR_POLICY_ABSENT,
        },
        {"APCIE_ST0", "ANS", "APCIE_SYS_ST0", "(absent)"},
        {[NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] =
             NTASI_ANS_PMGR_T8152_SYS_ST0_PAGE},
        0x8152u, 0u,
    },
};

const struct ntasi_ans_pmgr_soc_layout *
ntasi_ans_pmgr_soc_for_asc_base(uint64_t asc_base)
{
    unsigned int index;

    for (index = 0;
         index < sizeof(ntasi_ans_pmgr_soc_layouts) /
                 sizeof(ntasi_ans_pmgr_soc_layouts[0]);
         ++index)
        if (ntasi_ans_pmgr_soc_layouts[index].asc_base == asc_base)
            return &ntasi_ans_pmgr_soc_layouts[index];
    return NULL;
}

bool
ntasi_ans_pmgr_asc_base_is_shared(uint64_t asc_base)
{
    unsigned int index;
    unsigned int matches = 0;

    for (index = 0;
         index < sizeof(ntasi_ans_pmgr_soc_layouts) /
                 sizeof(ntasi_ans_pmgr_soc_layouts[0]);
         ++index) {
        if (ntasi_ans_pmgr_soc_layouts[index].asc_base == asc_base) {
            if (++matches >= 2u)
                return true;
        }
    }
    return false;
}

const struct ntasi_ans_pmgr_soc_layout *
ntasi_ans_pmgr_soc_for_asc_and_chip(uint64_t asc_base, uint32_t chip_id)
{
    unsigned int index;

    if (chip_id != 0u) {
        for (index = 0;
             index < sizeof(ntasi_ans_pmgr_soc_layouts) /
                     sizeof(ntasi_ans_pmgr_soc_layouts[0]);
             ++index) {
            const struct ntasi_ans_pmgr_soc_layout *soc =
                &ntasi_ans_pmgr_soc_layouts[index];

            if (soc->asc_base == asc_base &&
                (soc->chip_id == chip_id || soc->chip_id_alt == chip_id))
                return soc;
        }
    }
    return ntasi_ans_pmgr_soc_for_asc_base(asc_base);
}

const struct ntasi_ans_pmgr_soc_layout *
ntasi_ans_pmgr_soc_for_crs(uint64_t asc_base,
                           const uint64_t *addresses,
                           unsigned int count)
{
    unsigned int index;

    if (addresses != NULL && count == NTASI_ANS_PMGR_DOMAIN_COUNT) {
        for (index = 0;
             index < sizeof(ntasi_ans_pmgr_soc_layouts) /
                     sizeof(ntasi_ans_pmgr_soc_layouts[0]);
             ++index) {
            const struct ntasi_ans_pmgr_soc_layout *soc =
                &ntasi_ans_pmgr_soc_layouts[index];

            if (soc->asc_base == asc_base &&
                ntasi_ans_pmgr_validate_layout(addresses, count, soc, NULL) ==
                    NTASI_ANS_PMGR_LAYOUT_OK)
                return soc;
        }
    }
    return ntasi_ans_pmgr_soc_for_asc_base(asc_base);
}

static uint32_t
pmgr_rd32_le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static bool
pmgr_adt_name_equals(const uint8_t *entry, const char *name)
{
    unsigned int i;

    for (i = 0; i < 16u; ++i) {
        uint8_t want = (uint8_t)name[i];
        if (entry[32u + i] != want)
            return false;
        if (want == 0u)
            return true;
    }
    return false;
}

static bool
pmgr_adt_decode_entry(const uint8_t *entry,
                      const uint64_t *reg_bases,
                      const uint64_t *reg_sizes,
                      uint32_t reg_count,
                      const uint8_t *ps_regs,
                      uint32_t ps_regs_count,
                      const uint8_t *ps_groups,
                      uint32_t ps_groups_count,
                      uint64_t *out_addr)
{
    uint32_t reg_idx = 0;
    uint32_t reg_off = 0;
    uint64_t total_off = 0;
    uint64_t base;
    uint64_t size;
    uint64_t resolved;

    if (ps_regs != NULL && ps_regs_count >= 3u) {
        uint8_t addr_off = entry[10];
        uint8_t psreg_idx = entry[11];
        uint32_t word_off = (uint32_t)psreg_idx * 3u;

        if (word_off + 3u > ps_regs_count)
            return false;
        reg_idx = pmgr_rd32_le(ps_regs + (size_t)word_off * 4u);
        reg_off = pmgr_rd32_le(ps_regs + (size_t)(word_off + 1u) * 4u);
        total_off = (uint64_t)reg_off + ((uint64_t)addr_off << 3);
    } else if (ps_groups != NULL && ps_groups_count >= 3u) {
        uint32_t gw = pmgr_rd32_le(entry + 16u);
        uint32_t grp = gw >> 24;
        uint32_t off = gw & 0xFFFFFFu;
        uint32_t word_off = grp * 3u;

        if (word_off + 3u > ps_groups_count)
            return false;
        reg_idx = pmgr_rd32_le(ps_groups + (size_t)word_off * 4u);
        reg_off = pmgr_rd32_le(ps_groups + (size_t)(word_off + 1u) * 4u);
        total_off = (uint64_t)reg_off + (uint64_t)off;
    } else {
        return false;
    }

    if (reg_idx >= reg_count)
        return false;
    base = reg_bases[reg_idx];
    size = reg_sizes[reg_idx];
    if (base < UINT64_C(0x100000000) || size < NTASI_ANS_PMGR_WORD_SIZE)
        return false;
    if (total_off > size - NTASI_ANS_PMGR_WORD_SIZE)
        return false;
    if (total_off > UINT64_MAX - NTASI_ANS_PMGR_WORD_SIZE ||
        base > UINT64_MAX - (total_off + NTASI_ANS_PMGR_WORD_SIZE))
        return false;
    resolved = base + total_off;
    if ((resolved & (NTASI_ANS_PMGR_WORD_SIZE - 1u)) != 0u)
        return false;
    *out_addr = resolved;
    return true;
}

static bool
pmgr_adt_find_domain(const uint8_t *devices,
                     uint32_t device_count,
                     const uint64_t *reg_bases,
                     const uint64_t *reg_sizes,
                     uint32_t reg_count,
                     const uint8_t *ps_regs,
                     uint32_t ps_regs_count,
                     const uint8_t *ps_groups,
                     uint32_t ps_groups_count,
                     const char *name,
                     uint64_t *out_addr)
{
    uint32_t i;
    bool use_ps_groups =
        !(ps_regs != NULL && ps_regs_count >= 3u) &&
        (ps_groups != NULL && ps_groups_count >= 3u);
    uint32_t nonvirt_matches = 0;
    uint64_t nonvirt_addr = 0;
    bool nonvirt_ok = false;
    uint32_t virt_matches = 0;
    uint64_t virt_addr = 0;
    bool virt_ok = false;

    for (i = 0; i < device_count; ++i) {
        const uint8_t *entry = devices + (size_t)i * 48u;
        uint8_t flags;

        if (!pmgr_adt_name_equals(entry, name))
            continue;
        flags = entry[0];
        if ((flags & 0x10u) == 0u) {
            nonvirt_matches++;
            if (nonvirt_matches == 1u) {
                nonvirt_ok = pmgr_adt_decode_entry(
                    entry, reg_bases, reg_sizes, reg_count,
                    ps_regs, ps_regs_count, ps_groups, ps_groups_count,
                    &nonvirt_addr);
            }
        } else if (use_ps_groups) {
            /* PMGR2 (e.g. t8152 /arm-io/pmgr-child) carries flags bit 4
             * alongside a non-zero (group, offset) on real hardware domains;
             * only (group == 0 && offset == 0) is a true virtual wrapper. */
            uint32_t gw = pmgr_rd32_le(entry + 16u);
            if (gw == 0u)
                continue;
            virt_matches++;
            if (virt_matches == 1u) {
                virt_ok = pmgr_adt_decode_entry(
                    entry, reg_bases, reg_sizes, reg_count,
                    ps_regs, ps_regs_count, ps_groups, ps_groups_count,
                    &virt_addr);
            }
        }
    }

    if (nonvirt_matches > 0u) {
        if (nonvirt_matches == 1u && nonvirt_ok) {
            *out_addr = nonvirt_addr;
            return true;
        }
        return false;
    }
    if (use_ps_groups && virt_matches == 1u && virt_ok) {
        *out_addr = virt_addr;
        return true;
    }
    return false;
}

static bool
pmgr_adt_select_domain(const uint8_t *devices,
                       uint32_t device_count,
                       const uint64_t *reg_bases,
                       const uint64_t *reg_sizes,
                       uint32_t reg_count,
                       const uint8_t *ps_regs,
                       uint32_t ps_regs_count,
                       const uint8_t *ps_groups,
                       uint32_t ps_groups_count,
                       const char *const *candidates,
                       unsigned int candidate_count,
                       uint64_t *out_addr,
                       const char **out_name)
{
    unsigned int c;

    for (c = 0; c < candidate_count; ++c) {
        if (pmgr_adt_find_domain(devices, device_count, reg_bases, reg_sizes,
                                 reg_count, ps_regs, ps_regs_count, ps_groups,
                                 ps_groups_count, candidates[c], out_addr)) {
            if (out_name != NULL)
                *out_name = candidates[c];
            return true;
        }
    }
    return false;
}

bool
ntasi_ans_pmgr_resolve_adt_layout(
    uint64_t asc_base,
    uint32_t chip_id,
    const uint8_t *devices,
    uint32_t devices_size,
    const uint64_t *reg_bases,
    const uint64_t *reg_sizes,
    uint32_t reg_count,
    const uint8_t *ps_regs,
    uint32_t ps_regs_size,
    const uint8_t *ps_groups,
    uint32_t ps_groups_size,
    struct ntasi_ans_pmgr_soc_layout *out_layout)
{
    static const char *const ans_names[] = { "ANS2", "ANS" };
    static const char *const st_names[] = { "APCIE_ST", "APCIE_ST0" };
    static const char *const sys0_names[] = {
        "APCIE_ST_SYS", "APCIE_SYS_ST", "APCIE_SYS_ST0", "APCIE_SYS_ST0_O"
    };
    static const char *const sys1_names[] = { "APCIE_ST1_SYS", "APCIE_SYS_ST1" };
    uint32_t dev_count;
    uint32_t ps_regs_words;
    uint32_t ps_groups_words;
    uint64_t ans_pa = 0;
    uint64_t st_pa = 0;
    uint64_t sys0_pa = 0;
    uint64_t sys1_pa = 0;
    const char *ans_name = "(absent)";
    const char *st_name = "(absent)";
    const char *sys0_name = "(absent)";
    const char *sys1_name = "(absent)";
    uint64_t page0;
    uint64_t page1 = 0;
    uint64_t st_page;

    if (out_layout == NULL || devices == NULL || devices_size < 48u ||
        (devices_size % 48u) != 0u || reg_bases == NULL || reg_sizes == NULL ||
        reg_count == 0u)
        return false;
    if ((ps_regs == NULL && ps_regs_size != 0u) ||
        (ps_groups == NULL && ps_groups_size != 0u) ||
        (ps_regs_size % 12u) != 0u || (ps_groups_size % 12u) != 0u)
        return false;

    dev_count = devices_size / 48u;
    ps_regs_words = (ps_regs != NULL) ? (ps_regs_size / 4u) : 0u;
    ps_groups_words = (ps_groups != NULL) ? (ps_groups_size / 4u) : 0u;
    if (ps_regs_words < 3u && ps_groups_words < 3u)
        return false;

    if (!pmgr_adt_select_domain(devices, dev_count, reg_bases, reg_sizes,
                                reg_count, ps_regs, ps_regs_words, ps_groups,
                                ps_groups_words, ans_names, 2u, &ans_pa,
                                &ans_name))
        return false;
    if (!pmgr_adt_select_domain(devices, dev_count, reg_bases, reg_sizes,
                                reg_count, ps_regs, ps_regs_words, ps_groups,
                                ps_groups_words, st_names, 2u, &st_pa,
                                &st_name))
        return false;
    if (ans_pa == st_pa)
        return false;

    {
        uint8_t *raw = (uint8_t *)out_layout;
        size_t z;

        for (z = 0; z < sizeof(*out_layout); ++z)
            raw[z] = 0u;
    }
    page0 = ans_pa & ~UINT64_C(0xfff);
    st_page = st_pa & ~UINT64_C(0xfff);
    if (st_page != page0)
        page1 = st_page;

    out_layout->name = "live-ADT";
    out_layout->asc_base = asc_base;
    out_layout->block_base = page0;
    out_layout->chip_id = chip_id;

    out_layout->offset[NTASI_ANS_PMGR_DOMAIN_ANS2] = ans_pa - page0;
    out_layout->policy[NTASI_ANS_PMGR_DOMAIN_ANS2] = NTASI_ANS_PMGR_POLICY_REQUIRED;
    out_layout->domain_name[NTASI_ANS_PMGR_DOMAIN_ANS2] = ans_name;

    out_layout->offset[NTASI_ANS_PMGR_DOMAIN_APCIE_ST] = st_pa - st_page;
    out_layout->domain_block[NTASI_ANS_PMGR_DOMAIN_APCIE_ST] =
        (st_page != page0) ? st_page : 0u;
    out_layout->policy[NTASI_ANS_PMGR_DOMAIN_APCIE_ST] = NTASI_ANS_PMGR_POLICY_REQUIRED;
    out_layout->domain_name[NTASI_ANS_PMGR_DOMAIN_APCIE_ST] = st_name;

    out_layout->policy[NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] = NTASI_ANS_PMGR_POLICY_ABSENT;
    out_layout->domain_name[NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] = "(absent)";
    out_layout->policy[NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] = NTASI_ANS_PMGR_POLICY_ABSENT;
    out_layout->domain_name[NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] = "(absent)";

    if (pmgr_adt_select_domain(devices, dev_count, reg_bases, reg_sizes,
                               reg_count, ps_regs, ps_regs_words, ps_groups,
                               ps_groups_words, sys0_names, 4u, &sys0_pa,
                               &sys0_name) &&
        sys0_pa != ans_pa && sys0_pa != st_pa) {
        uint64_t p = sys0_pa & ~UINT64_C(0xfff);

        if (p == page0 || page1 == 0u || p == page1) {
            if (p != page0 && page1 == 0u)
                page1 = p;
            out_layout->offset[NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] = sys0_pa - p;
            out_layout->domain_block[NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] =
                (p != page0) ? p : 0u;
            out_layout->policy[NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] =
                NTASI_ANS_PMGR_POLICY_ADVISORY;
            out_layout->domain_name[NTASI_ANS_PMGR_DOMAIN_APCIE_ST_SYS] = sys0_name;
        }
    }

    if (pmgr_adt_select_domain(devices, dev_count, reg_bases, reg_sizes,
                               reg_count, ps_regs, ps_regs_words, ps_groups,
                               ps_groups_words, sys1_names, 2u, &sys1_pa,
                               &sys1_name) &&
        sys1_pa != ans_pa && sys1_pa != st_pa && sys1_pa != sys0_pa) {
        uint64_t p = sys1_pa & ~UINT64_C(0xfff);

        if (p == page0 || page1 == 0u || p == page1) {
            if (p != page0 && page1 == 0u)
                page1 = p;
            out_layout->offset[NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] = sys1_pa - p;
            out_layout->domain_block[NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] =
                (p != page0) ? p : 0u;
            out_layout->policy[NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] =
                NTASI_ANS_PMGR_POLICY_ADVISORY;
            out_layout->domain_name[NTASI_ANS_PMGR_DOMAIN_APCIE_ST1_SYS] = sys1_name;
        }
    }

    return true;
}

struct ntasi_ans_board_quirk_entry {
    uint32_t chip_id;
    uint32_t board_id;
    const char *target_type;
    uint32_t quirks;
};

static const struct ntasi_ans_board_quirk_entry ntasi_ans_board_quirks_table[] = {
    /* J704 (MacBook Pro 14-inch, M5 / T8142, board-id 0x22): ANS RTKit cold
     * boot requires SET_IOP_PWR_STATE(INIT) after CPU release. */
    { 0x8142u, 0x22u, "j704", NTASI_ANS_BOARD_QUIRK_RTKIT_COLD_INIT },
};

static char
ans_ascii_lower(char c)
{
    if (c >= 'A' && c <= 'Z')
        return (char)(c + ('a' - 'A'));
    return c;
}

static bool
ans_target_type_matches(const char *candidate, const char *expected)
{
    static const char prefix[] = "apple,";
    size_t len = 0;
    size_t i;

    if (candidate == NULL || expected == NULL ||
        candidate[0] == '\0' || expected[0] == '\0')
        return false;

    for (i = 0; i < 6u; ++i) {
        if (candidate[i] == '\0' ||
            ans_ascii_lower(candidate[i]) != prefix[i])
            break;
    }
    if (i == 6u)
        candidate += 6u;

    while (candidate[len] != '\0')
        ++len;
    if (len > 2u &&
        ans_ascii_lower(candidate[len - 2u]) == 'a' &&
        ans_ascii_lower(candidate[len - 1u]) == 'p')
        len -= 2u;
    if (len == 0u)
        return false;

    for (i = 0; i < len; ++i) {
        if (expected[i] == '\0' ||
            ans_ascii_lower(candidate[i]) != ans_ascii_lower(expected[i]))
            return false;
    }
    return expected[len] == '\0';
}

uint32_t
ntasi_ans_board_quirks(uint32_t chip_id,
                       bool board_id_valid,
                       uint32_t board_id,
                       const char *target_type)
{
    bool has_target = (target_type != NULL && target_type[0] != '\0');
    uint32_t quirks = 0u;
    size_t i;

    if (chip_id == 0u || (!board_id_valid && !has_target))
        return 0u;

    for (i = 0;
         i < sizeof(ntasi_ans_board_quirks_table) /
             sizeof(ntasi_ans_board_quirks_table[0]);
         ++i) {
        const struct ntasi_ans_board_quirk_entry *entry =
            &ntasi_ans_board_quirks_table[i];

        if (entry->chip_id != chip_id)
            continue;
        if (board_id_valid && entry->board_id != board_id)
            continue;
        if (has_target &&
            !ans_target_type_matches(target_type, entry->target_type))
            continue;
        quirks |= entry->quirks;
    }

    return quirks;
}

int ntasi_ans_pmgr_validate_layout(const uint64_t *addresses,
                                   unsigned int count,
                                   const struct ntasi_ans_pmgr_soc_layout *soc,
                                   unsigned int *failed_step)
{
    unsigned int index;
    unsigned int other;

    if (failed_step != NULL)
        *failed_step = 0;
    if (addresses == NULL || soc == NULL ||
        count != NTASI_ANS_PMGR_DOMAIN_COUNT)
        return NTASI_ANS_PMGR_LAYOUT_ERR_ARGUMENT;

    for (index = 0; index < count; ++index) {
        const struct ntasi_ans_pmgr_domain_step *step =
            &ntasi_ans_pmgr_power_sequence[index];
        uint64_t address = addresses[step->domain];

        if (failed_step != NULL)
            *failed_step = index;
        if (soc->policy[step->domain] == NTASI_ANS_PMGR_POLICY_ABSENT) {
            if (address != 0)
                return NTASI_ANS_PMGR_LAYOUT_ERR_BLOCK;
            continue;
        }
        if (address == 0 ||
            (address & (NTASI_ANS_PMGR_WORD_SIZE - 1u)) != 0)
            return NTASI_ANS_PMGR_LAYOUT_ERR_ALIGNMENT;
        /*
         * Reject a plausible-looking but wrong PMGR block outright.  See the
         * ntasi_ans_pmgr_validate_layout() comment in the header: the wrong
         * base makes these offsets land on always-on DRAM controller
         * power-state registers, so "close enough" is not acceptable here.
         */
        {
            uint64_t domain_block =
                ntasi_ans_pmgr_domain_block(soc, step->domain);
            uint64_t block_mask = (domain_block & UINT64_C(0xffff)) != 0 ?
                                  ~UINT64_C(0xfff) : ~UINT64_C(0xffff);

            if ((address & block_mask) != domain_block)
                return NTASI_ANS_PMGR_LAYOUT_ERR_BLOCK;
            if ((address - domain_block) != soc->offset[step->domain])
                return NTASI_ANS_PMGR_LAYOUT_ERR_OFFSET;
        }
        for (other = 0; other < index; ++other) {
            enum ntasi_ans_pmgr_domain_id prior =
                ntasi_ans_pmgr_power_sequence[other].domain;

            if (soc->policy[prior] != NTASI_ANS_PMGR_POLICY_ABSENT &&
                addresses[prior] == address)
                return NTASI_ANS_PMGR_LAYOUT_ERR_DUPLICATE;
        }
    }
    if (failed_step != NULL)
        *failed_step = count;
    return NTASI_ANS_PMGR_LAYOUT_OK;
}

int ntasi_ans_pmgr_power_on_sequence(
    const struct ntasi_ans_pmgr_reset_ops *ops,
    const struct ntasi_ans_pmgr_sequence_ops *sequence_ops,
    const struct ntasi_ans_pmgr_soc_layout *soc,
    void *context, uint32_t poll_limit, unsigned int *failed_step)
{
    unsigned int index;

    if (failed_step != NULL)
        *failed_step = 0;
    if (ops == NULL || sequence_ops == NULL || soc == NULL ||
        sequence_ops->domain == NULL || poll_limit == 0)
        return NTASI_ANS_PMGR_POWER_ERR_ARGUMENT;

    for (index = 0; index < NTASI_ANS_PMGR_DOMAIN_COUNT; ++index) {
        const struct ntasi_ans_pmgr_domain_step *step =
            &ntasi_ans_pmgr_power_sequence[index];
        void *opaque;
        int status;

        if (failed_step != NULL)
            *failed_step = index;
        if (soc->policy[step->domain] != NTASI_ANS_PMGR_POLICY_REQUIRED) {
            if (sequence_ops->done != NULL)
                sequence_ops->done(context, step,
                                   NTASI_ANS_PMGR_POWER_OK_SKIPPED);
            continue;
        }
        opaque = sequence_ops->domain(context, step->domain);
        if (opaque == NULL)
            return NTASI_ANS_PMGR_POWER_ERR_ARGUMENT;
        if (sequence_ops->begin != NULL)
            sequence_ops->begin(context, step);
        status = ntasi_ans_pmgr_power_on(ops, opaque, poll_limit);
        if (sequence_ops->done != NULL)
            sequence_ops->done(context, step, status);
        /*
         * Fail closed: stop before touching any later domain.  A caller that
         * ignored this would issue MMIO against a domain whose parent never
         * came up, which stalls the bus rather than returning an error.
         */
        if (status != NTASI_ANS_PMGR_POWER_OK &&
            status != NTASI_ANS_PMGR_POWER_OK_ALREADY_ACTIVE)
            return status;
    }
    if (failed_step != NULL)
        *failed_step = NTASI_ANS_PMGR_DOMAIN_COUNT;
    return NTASI_ANS_PMGR_POWER_OK;
}

uint32_t ntasi_ans_pmgr_disable_value(uint32_t current)
{
    return (current & ~(NTASI_ANS_PMGR_FLAGS |
                        NTASI_ANS_PMGR_DEV_DISABLE)) |
           NTASI_ANS_PMGR_DEV_DISABLE;
}

uint32_t ntasi_ans_pmgr_assert_value(uint32_t current)
{
    return (current & ~(NTASI_ANS_PMGR_FLAGS | NTASI_ANS_PMGR_RESET)) |
           NTASI_ANS_PMGR_RESET;
}

uint32_t ntasi_ans_pmgr_deassert_value(uint32_t current)
{
    return current & ~(NTASI_ANS_PMGR_FLAGS | NTASI_ANS_PMGR_RESET);
}

uint32_t ntasi_ans_pmgr_enable_value(uint32_t current)
{
    return current & ~(NTASI_ANS_PMGR_FLAGS | NTASI_ANS_PMGR_DEV_DISABLE);
}

static int ntasi_ans_pmgr_wait(const struct ntasi_ans_pmgr_reset_ops *ops,
                               void *opaque, uint32_t poll_limit,
                               uint32_t mask, uint32_t expected,
                               int timeout_status)
{
    uint32_t index;

    for (index = 0; index < poll_limit; ++index) {
        if ((ops->read32(opaque) & mask) == expected)
            return NTASI_ANS_PMGR_RESET_OK;
        ops->stall_us(opaque, 1);
    }
    return timeout_status;
}

int ntasi_ans_pmgr_reset_assert(const struct ntasi_ans_pmgr_reset_ops *ops,
                                void *opaque, uint32_t poll_limit)
{
    uint32_t value;
    int status;

    if (ops == NULL || ops->read32 == NULL || ops->write32 == NULL ||
        ops->stall_us == NULL || poll_limit == 0)
        return NTASI_ANS_PMGR_RESET_ERR_ARGUMENT;

    value = ops->read32(opaque);
    if ((value & NTASI_ANS_PMGR_ACTUAL_MASK) !=
        NTASI_ANS_PMGR_ACTUAL_ACTIVE)
        return NTASI_ANS_PMGR_RESET_ERR_NOT_ACTIVE;
    if ((value & (NTASI_ANS_PMGR_RESET | NTASI_ANS_PMGR_DEV_DISABLE)) != 0)
        return NTASI_ANS_PMGR_RESET_ERR_STALE_CONTROL;

    ops->write32(opaque, ntasi_ans_pmgr_disable_value(value));
    status = ntasi_ans_pmgr_wait(
        ops, opaque, poll_limit,
        NTASI_ANS_PMGR_FLAGS | NTASI_ANS_PMGR_DEV_DISABLE,
        NTASI_ANS_PMGR_DEV_DISABLE,
        NTASI_ANS_PMGR_RESET_ERR_DISABLE_TIMEOUT);
    if (status != NTASI_ANS_PMGR_RESET_OK)
        return status;

    value = ops->read32(opaque);
    ops->write32(opaque, ntasi_ans_pmgr_assert_value(value));
    status = ntasi_ans_pmgr_wait(
        ops, opaque, poll_limit,
        NTASI_ANS_PMGR_FLAGS | NTASI_ANS_PMGR_DEV_DISABLE |
            NTASI_ANS_PMGR_RESET,
        NTASI_ANS_PMGR_DEV_DISABLE | NTASI_ANS_PMGR_RESET,
        NTASI_ANS_PMGR_RESET_ERR_ASSERT_TIMEOUT);
    if (status != NTASI_ANS_PMGR_RESET_OK)
        return status;

    /* Matches the reset controller's 1-2 us post-operation delay. */
    ops->stall_us(opaque, 2);
    return NTASI_ANS_PMGR_RESET_OK;
}

int ntasi_ans_pmgr_reset_deassert(const struct ntasi_ans_pmgr_reset_ops *ops,
                                  void *opaque, uint32_t poll_limit)
{
    uint32_t value;
    int status;

    if (ops == NULL || ops->read32 == NULL || ops->write32 == NULL ||
        ops->stall_us == NULL || poll_limit == 0)
        return NTASI_ANS_PMGR_RESET_ERR_ARGUMENT;

    value = ops->read32(opaque);
    if ((value & (NTASI_ANS_PMGR_RESET | NTASI_ANS_PMGR_DEV_DISABLE)) !=
        (NTASI_ANS_PMGR_RESET | NTASI_ANS_PMGR_DEV_DISABLE))
        return NTASI_ANS_PMGR_RESET_ERR_STALE_CONTROL;

    ops->write32(opaque, ntasi_ans_pmgr_deassert_value(value));
    status = ntasi_ans_pmgr_wait(
        ops, opaque, poll_limit,
        NTASI_ANS_PMGR_FLAGS | NTASI_ANS_PMGR_RESET,
        0, NTASI_ANS_PMGR_RESET_ERR_DEASSERT_TIMEOUT);
    if (status != NTASI_ANS_PMGR_RESET_OK)
        return status;

    value = ops->read32(opaque);
    ops->write32(opaque, ntasi_ans_pmgr_enable_value(value));
    status = ntasi_ans_pmgr_wait(
        ops, opaque, poll_limit,
        NTASI_ANS_PMGR_FLAGS | NTASI_ANS_PMGR_RESET |
            NTASI_ANS_PMGR_DEV_DISABLE | NTASI_ANS_PMGR_ACTUAL_MASK,
        NTASI_ANS_PMGR_ACTUAL_ACTIVE,
        NTASI_ANS_PMGR_RESET_ERR_ENABLE_TIMEOUT);
    if (status != NTASI_ANS_PMGR_RESET_OK)
        return status;

    ops->stall_us(opaque, 2);
    return NTASI_ANS_PMGR_RESET_OK;
}

uint32_t ntasi_ans_aqa(uint32_t slots)
{
    /* nvme.c:366: ((NVME_QUEUE_SIZE - 1) << 16) | (NVME_QUEUE_SIZE - 1) */
    return ((slots - 1u) << 16) | (slots - 1u);
}

uint32_t ntasi_ans_max_pend_cmds(uint32_t slots)
{
    /* Linux apple.c:1157-1160: register takes the actual depth, not depth-1. */
    return (slots << 16) | slots;
}

uint32_t ntasi_ans_nvmmu_num(uint32_t slots)
{
    /* nvme.c:355: write32(nvme_base + NVMMU_NUM, NVME_QUEUE_SIZE - 1) */
    return slots - 1u;
}

uint32_t ntasi_ans_cc_config(void)
{
    /* Matches nvme_enable_ctrl(): standard 64-byte SQEs and 16-byte CQEs. */
    return NTASI_ANS_CC_IOSQES_64 | NTASI_ANS_CC_IOCQES_16;
}

uint32_t ntasi_ans_sq_db_off(bool admin)
{
    /* nvme.c:234-237 */
    return admin ? NTASI_ANS_REG_DB_LINEAR_ASQ : NTASI_ANS_REG_DB_LINEAR_IOSQ;
}

uint32_t ntasi_ans_conventional_sq_db_off(bool admin)
{
    return admin ? NTASI_ANS_REG_DB_ASQ : NTASI_ANS_REG_DB_IOSQ;
}

uint32_t ntasi_ans_cq_db_off(bool admin)
{
    /* nvme.c:270-273 */
    return admin ? NTASI_ANS_REG_DB_ACQ : NTASI_ANS_REG_DB_IOCQ;
}

size_t ntasi_ans_sq_bytes(uint32_t slots)
{
    return (size_t)slots * NTASI_ANS_SQE_SIZE;
}

size_t ntasi_ans_cq_bytes(uint32_t slots)
{
    return (size_t)slots * NTASI_ANS_CQE_SIZE;
}

size_t ntasi_ans_tcb_bytes(uint32_t slots)
{
    return (size_t)slots * NTASI_ANS_TCB_SIZE;
}

size_t ntasi_ans_command_bytes(const struct ntasi_ans_hw *hw,
                               bool admin, uint32_t slots)
{
    size_t stride;

    if (hw == NULL)
        return 0;
    stride = admin ? NTASI_ANS_SQE_SIZE : hw->io_command_stride;
    return (size_t)slots * stride;
}

void ntasi_ans_tcb_fill(struct ntasi_ans_tcb *tcb,
                        const struct ntasi_ans_sqe *sqe,
                        enum ntasi_ans_dma_direction direction)
{
    /* Linux apple.c:826-837 and m1n1 nvme.c:406-418. */
    *tcb = (struct ntasi_ans_tcb){0};
    tcb->opcode = sqe->opcode;
    /* A command with no PRP moves no data.  Declaring a DMA direction for
     * PRP1 == 0 makes FLUSH fail on the newer controller generation. */
    tcb->dma_flags = sqe->prp1 != 0 ? (uint8_t)direction : 0u;
    tcb->command_id = sqe->tag;
    tcb->length = (uint16_t)sqe->cdw12;
    tcb->prp1 = sqe->prp1;
    tcb->prp2 = sqe->prp2;
}

void ntasi_ans_cmd_flush(struct ntasi_ans_sqe *c, uint32_t nsid)
{
    /* nvme.c:522-525 */
    *c = (struct ntasi_ans_sqe){0};
    c->opcode = NTASI_ANS_CMD_FLUSH;
    c->nsid = nsid;
}

void ntasi_ans_cmd_rw(struct ntasi_ans_sqe *c, uint8_t opcode, uint32_t nsid, uint64_t lba,
                      uint32_t cdw12, uint64_t prp1, uint64_t prp2)
{
    /* nvme.c:541-549 (READ path; see header for the WRITE generalization note) */
    *c = (struct ntasi_ans_sqe){0};
    c->opcode = opcode;
    c->nsid = nsid;
    c->prp1 = prp1;
    c->prp2 = prp2;
    c->cdw10 = (uint32_t)(lba & 0xffffffffu);
    c->cdw11 = (uint32_t)(lba >> 32);
    c->cdw12 = cdw12;
}

void ntasi_ans_cmd_create_iocq(struct ntasi_ans_sqe *c, uint16_t qid, uint32_t slots,
                               uint64_t prp1)
{
    /* nvme.c:373-384 */
    *c = (struct ntasi_ans_sqe){0};
    c->opcode = NTASI_ANS_ADMIN_CMD_CREATE_CQ;
    c->prp1 = prp1;
    c->cdw10 = (uint32_t)qid | ((slots - 1u) << 16);
    c->cdw11 = NTASI_ANS_QUEUE_CONTIGUOUS |
               NTASI_ANS_QUEUE_CQ_IRQ_ENABLED;
}

void ntasi_ans_cmd_create_iosq(struct ntasi_ans_sqe *c, uint16_t qid, uint16_t cqid,
                               uint32_t slots, uint64_t prp1)
{
    /* nvme.c:386-396 */
    *c = (struct ntasi_ans_sqe){0};
    c->opcode = NTASI_ANS_ADMIN_CMD_CREATE_SQ;
    c->prp1 = prp1;
    c->cdw10 = (uint32_t)qid | ((slots - 1u) << 16);
    c->cdw11 = NTASI_ANS_QUEUE_CONTIGUOUS | ((uint32_t)cqid << 16);
}

void ntasi_ans_cmd_delete_q(struct ntasi_ans_sqe *c, uint8_t opcode, uint16_t qid)
{
    /* nvme.c:482-494 */
    *c = (struct ntasi_ans_sqe){0};
    c->opcode = opcode;
    c->cdw10 = qid;
}

bool ntasi_ans_cqe_ready(uint16_t cqe_status, uint8_t phase)
{
    /* nvme.c:248: if ((cqe.status & 1) != q->cq_phase) continue; */
    return (uint8_t)(cqe_status & 1u) == phase;
}

uint16_t ntasi_ans_cqe_code(uint16_t cqe_status)
{
    /* nvme.c:282-284: cqe.status >>= 1 */
    return (uint16_t)(cqe_status >> 1);
}

void ntasi_ans_cq_advance(struct ntasi_ans_cq_state *st, uint32_t slots)
{
    /* nvme.c:264-268 */
    st->head += 1u;
    if ((uint32_t)st->head == slots) {
        st->head = 0;
        st->phase ^= 1u;
    }
}
