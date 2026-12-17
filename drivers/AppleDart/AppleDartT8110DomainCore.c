/* SPDX-License-Identifier: MIT */
#include "AppleDartT8110DomainCore.h"

#include <stddef.h>
#include <string.h>

static int io_read32(const struct ntasi_dart_t8110_io *io, uint32_t offset,
                     uint32_t *value)
{
    if (io->read32(io->context, offset, value) != 0)
        return NTASI_DART_T8110_DOMAIN_ERR_IO;
    return NTASI_DART_T8110_DOMAIN_OK;
}

static int io_write32(const struct ntasi_dart_t8110_io *io, uint32_t offset,
                      uint32_t value)
{
    if (io->write32(io->context, offset, value) != 0)
        return NTASI_DART_T8110_DOMAIN_ERR_IO;
    return NTASI_DART_T8110_DOMAIN_OK;
}

static int io_barrier(const struct ntasi_dart_t8110_io *io)
{
    if (io->barrier(io->context) != 0)
        return NTASI_DART_T8110_DOMAIN_ERR_IO;
    return NTASI_DART_T8110_DOMAIN_OK;
}

static int read_exact(const struct ntasi_dart_t8110_io *io, uint32_t offset,
                      uint32_t expected)
{
    uint32_t value = 0;
    int status = io_read32(io, offset, &value);

    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return status;
    if (value != expected)
        return NTASI_DART_T8110_DOMAIN_ERR_READBACK;
    return NTASI_DART_T8110_DOMAIN_OK;
}

static int read_snapshot(struct ntasi_dart_t8110_domain_snapshot *snapshot,
                         const struct ntasi_dart_t8110_io *io)
{
    if (io_read32(io, NTASI_DART_T8110_PARAMS1_OFFSET,
                  &snapshot->params1) != NTASI_DART_T8110_DOMAIN_OK ||
        io_read32(io, NTASI_DART_T8110_PARAMS2_OFFSET,
                  &snapshot->params2) != NTASI_DART_T8110_DOMAIN_OK ||
        io_read32(io, NTASI_DART_T8110_PARAMS3_OFFSET,
                  &snapshot->params3) != NTASI_DART_T8110_DOMAIN_OK ||
        io_read32(io, NTASI_DART_T8110_PARAMS4_OFFSET,
                  &snapshot->params4) != NTASI_DART_T8110_DOMAIN_OK ||
        io_read32(io, NTASI_DART_T8110_PROTECT_OFFSET,
                  &snapshot->protect) != NTASI_DART_T8110_DOMAIN_OK ||
        io_read32(io, NTASI_DART_T8110_TCR_SID1_OFFSET,
                  &snapshot->tcr_sid1) != NTASI_DART_T8110_DOMAIN_OK ||
        io_read32(io, NTASI_DART_T8110_TTBR_SID1_OFFSET,
                  &snapshot->ttbr_sid1) != NTASI_DART_T8110_DOMAIN_OK ||
        io_read32(io, NTASI_DART_T8110_TLB_COMMAND_OFFSET,
                  &snapshot->tlb_command) != NTASI_DART_T8110_DOMAIN_OK)
        return NTASI_DART_T8110_DOMAIN_ERR_IO;

    snapshot->valid = 1;
    return NTASI_DART_T8110_DOMAIN_OK;
}

static int validate_snapshot(
    const struct ntasi_dart_t8110_domain_snapshot *snapshot,
    uint64_t l1_physical)
{
    uint32_t log2_page_size =
        (snapshot->params1 &
         NTASI_DART_T8110_PARAMS1_LOG2_PAGE_SIZE_MASK) >>
        NTASI_DART_T8110_PARAMS1_LOG2_PAGE_SIZE_SHIFT;
    uint32_t pa_width =
        (snapshot->params3 & NTASI_DART_T8110_PARAMS3_PA_WIDTH_MASK) >>
        NTASI_DART_T8110_PARAMS3_PA_WIDTH_SHIFT;
    uint32_t sid_count =
        snapshot->params4 & NTASI_DART_T8110_PARAMS4_SID_COUNT_MASK;

    if (log2_page_size != NTASI_DART_T8110_PAGE_SHIFT ||
        pa_width < NTASI_DART_T8110_PAGE_SHIFT || pa_width > 63u ||
        sid_count <= NTASI_DART_T8110_SID)
        return NTASI_DART_T8110_DOMAIN_ERR_PARAMS;
    if ((snapshot->protect & NTASI_DART_T8110_PROTECT_TCR_TTBR) != 0u)
        return NTASI_DART_T8110_DOMAIN_ERR_PROTECTED;
    if ((snapshot->tlb_command & NTASI_DART_T8110_TLB_COMMAND_BUSY) != 0u)
        return NTASI_DART_T8110_DOMAIN_ERR_BUSY;
    if ((l1_physical >> pa_width) != 0u)
        return NTASI_DART_T8110_DOMAIN_ERR_RANGE;
    return NTASI_DART_T8110_DOMAIN_OK;
}

static int rollback_domain(struct ntasi_dart_t8110_domain *domain,
                           const struct ntasi_dart_t8110_io *io)
{
    int clean = 1;

    domain->rollback_attempted = 1;
    if (io_write32(io, NTASI_DART_T8110_STREAM_DISABLE_OFFSET,
                   NTASI_DART_T8110_STREAM_SID1_MASK) !=
        NTASI_DART_T8110_DOMAIN_OK)
        clean = 0;
    if (io_write32(io, NTASI_DART_T8110_TCR_SID1_OFFSET, 0u) !=
        NTASI_DART_T8110_DOMAIN_OK)
        clean = 0;
    if (io_write32(io, NTASI_DART_T8110_TTBR_SID1_OFFSET, 0u) !=
        NTASI_DART_T8110_DOMAIN_OK)
        clean = 0;
    if (io_barrier(io) != NTASI_DART_T8110_DOMAIN_OK)
        clean = 0;

    if (read_exact(io, NTASI_DART_T8110_TCR_SID1_OFFSET, 0u) !=
        NTASI_DART_T8110_DOMAIN_OK)
        clean = 0;
    if (read_exact(io, NTASI_DART_T8110_TTBR_SID1_OFFSET, 0u) !=
        NTASI_DART_T8110_DOMAIN_OK)
        clean = 0;

    domain->rollback_succeeded = clean;
    domain->rollback_status = clean ? NTASI_DART_T8110_DOMAIN_OK :
                                      NTASI_DART_T8110_DOMAIN_ERR_ROLLBACK;
    return domain->rollback_status;
}

static int fail_after_write(struct ntasi_dart_t8110_domain *domain,
                            const struct ntasi_dart_t8110_io *io,
                            int failure_status)
{
    domain->failure_status = failure_status;
    domain->installed = 0;
    if (rollback_domain(domain, io) != NTASI_DART_T8110_DOMAIN_OK)
        return NTASI_DART_T8110_DOMAIN_ERR_ROLLBACK;
    return failure_status;
}

static int validate_bus_master_gate(
    const struct ntasi_dart_t8110_bus_master_gate *gate)
{
    if (gate == NULL)
        return NTASI_DART_T8110_DOMAIN_ERR_ARGUMENT;
    if ((gate->wifi_bus_master_clear != 0 &&
         gate->wifi_bus_master_clear != 1) ||
        (gate->bluetooth_bus_master_clear != 0 &&
         gate->bluetooth_bus_master_clear != 1))
        return NTASI_DART_T8110_DOMAIN_ERR_ARGUMENT;
    if (gate->wifi_bus_master_clear != 1 ||
        gate->bluetooth_bus_master_clear != 1)
        return NTASI_DART_T8110_DOMAIN_ERR_BUS_MASTER_ACTIVE;
    return NTASI_DART_T8110_DOMAIN_OK;
}

int ntasi_dart_t8110_domain_encode_ttbr(uint64_t l1_physical,
                                        uint32_t *encoded_ttbr)
{
    uint64_t page;
    uint64_t maximum_page =
        (uint64_t)(NTASI_DART_T8110_TTBR_ADDRESS_MASK >> 2);

    if (encoded_ttbr == NULL)
        return NTASI_DART_T8110_DOMAIN_ERR_ARGUMENT;
    if ((l1_physical & (NTASI_DART_T8110_PAGE_SIZE - UINT64_C(1))) != 0u)
        return NTASI_DART_T8110_DOMAIN_ERR_ALIGN;
    page = l1_physical >> NTASI_DART_T8110_PAGE_SHIFT;
    if (page > maximum_page)
        return NTASI_DART_T8110_DOMAIN_ERR_RANGE;

    *encoded_ttbr =
        (uint32_t)((page << 2) & NTASI_DART_T8110_TTBR_ADDRESS_MASK) |
        NTASI_DART_T8110_TTBR_VALID;
    return NTASI_DART_T8110_DOMAIN_OK;
}

int ntasi_dart_t8110_domain_validate_inherited(
    struct ntasi_dart_t8110_domain_snapshot *snapshot,
    const struct ntasi_dart_t8110_io *io,
    uint64_t l1_physical)
{
    uint32_t expected_ttbr = 0;
    int status;

    if (snapshot == NULL || io == NULL || io->read32 == NULL)
        return NTASI_DART_T8110_DOMAIN_ERR_ARGUMENT;

    memset(snapshot, 0, sizeof(*snapshot));
    status = ntasi_dart_t8110_domain_encode_ttbr(l1_physical,
                                                 &expected_ttbr);
    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return status;
    status = read_snapshot(snapshot, io);
    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return status;
    status = validate_snapshot(snapshot, l1_physical);
    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return status;
    if (snapshot->tcr_sid1 != NTASI_DART_T8110_TCR_TRANSLATE_ENABLE ||
        snapshot->ttbr_sid1 != expected_ttbr)
        return NTASI_DART_T8110_DOMAIN_ERR_READBACK;

    return NTASI_DART_T8110_DOMAIN_OK;
}

int ntasi_dart_t8110_domain_install(
    struct ntasi_dart_t8110_domain *domain,
    const struct ntasi_dart_t8110_io *io,
    const struct ntasi_dart_t8110_bus_master_gate *bus_master_gate,
    uint64_t l1_physical,
    uint32_t poll_attempts)
{
    uint32_t tlb_command = 0;
    uint32_t poll = 0;
    int status;

    if (domain == NULL || io == NULL || io->read32 == NULL ||
        io->write32 == NULL || io->barrier == NULL || poll_attempts == 0u ||
        poll_attempts > NTASI_DART_T8110_MAX_POLL_ATTEMPTS)
        return NTASI_DART_T8110_DOMAIN_ERR_ARGUMENT;

    memset(domain, 0, sizeof(*domain));
    status = validate_bus_master_gate(bus_master_gate);
    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return status;
    status = ntasi_dart_t8110_domain_encode_ttbr(l1_physical,
                                                 &domain->encoded_ttbr);
    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return status;
    domain->l1_physical = l1_physical;

    status = read_snapshot(&domain->initial, io);
    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return status;
    status = validate_snapshot(&domain->initial, l1_physical);
    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return status;

    status = io_write32(io, NTASI_DART_T8110_TCR_SID1_OFFSET, 0u);
    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return fail_after_write(domain, io, status);
    status = read_exact(io, NTASI_DART_T8110_TCR_SID1_OFFSET, 0u);
    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return fail_after_write(domain, io, status);

    status = io_write32(io, NTASI_DART_T8110_TTBR_SID1_OFFSET, 0u);
    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return fail_after_write(domain, io, status);
    status = read_exact(io, NTASI_DART_T8110_TTBR_SID1_OFFSET, 0u);
    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return fail_after_write(domain, io, status);

    status = io_write32(io, NTASI_DART_T8110_STREAM_ENABLE_OFFSET,
                        NTASI_DART_T8110_STREAM_SID1_MASK);
    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return fail_after_write(domain, io, status);

    status = io_barrier(io);
    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return fail_after_write(domain, io, status);
    status = io_write32(io, NTASI_DART_T8110_TTBR_SID1_OFFSET,
                        domain->encoded_ttbr);
    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return fail_after_write(domain, io, status);
    status = read_exact(io, NTASI_DART_T8110_TTBR_SID1_OFFSET,
                        domain->encoded_ttbr);
    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return fail_after_write(domain, io, status);

    status = io_write32(io, NTASI_DART_T8110_TCR_SID1_OFFSET,
                        NTASI_DART_T8110_TCR_TRANSLATE_ENABLE);
    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return fail_after_write(domain, io, status);
    status = read_exact(io, NTASI_DART_T8110_TCR_SID1_OFFSET,
                        NTASI_DART_T8110_TCR_TRANSLATE_ENABLE);
    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return fail_after_write(domain, io, status);

    status = io_barrier(io);
    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return fail_after_write(domain, io, status);
    status = io_write32(io, NTASI_DART_T8110_TLB_COMMAND_OFFSET,
                        NTASI_DART_T8110_TLB_COMMAND_FLUSH_SID1);
    if (status != NTASI_DART_T8110_DOMAIN_OK)
        return fail_after_write(domain, io, status);

    for (poll = 0u; poll < poll_attempts; poll++) {
        status = io_read32(io, NTASI_DART_T8110_TLB_COMMAND_OFFSET,
                           &tlb_command);
        domain->poll_reads = poll + 1u;
        if (status != NTASI_DART_T8110_DOMAIN_OK)
            return fail_after_write(domain, io, status);
        if ((tlb_command & NTASI_DART_T8110_TLB_COMMAND_BUSY) == 0u) {
            domain->installed = 1;
            domain->failure_status = NTASI_DART_T8110_DOMAIN_OK;
            domain->rollback_status = NTASI_DART_T8110_DOMAIN_OK;
            return NTASI_DART_T8110_DOMAIN_OK;
        }
    }

    return fail_after_write(domain, io,
                            NTASI_DART_T8110_DOMAIN_ERR_TIMEOUT);
}

int ntasi_dart_t6000_domain_validate_inherited(
    struct ntasi_dart_t8110_domain_snapshot *snapshot,
    const struct ntasi_dart_t8110_io *io,
    uint64_t l1_physical)
{
    uint32_t page_shift;
    uint32_t expected_ttbr;

    if (snapshot == NULL || io == NULL || io->read32 == NULL)
        return NTASI_DART_T8110_DOMAIN_ERR_ARGUMENT;
    memset(snapshot, 0, sizeof(*snapshot));
    if ((l1_physical & (NTASI_DART_T8110_PAGE_SIZE - UINT64_C(1))) != 0u)
        return NTASI_DART_T8110_DOMAIN_ERR_ALIGN;
    if (l1_physical == 0u ||
        (l1_physical >> NTASI_DART_T6000_PA_WIDTH) != 0u ||
        (l1_physical >> NTASI_DART_T6000_TTBR_SHIFT) >
            NTASI_DART_T6000_TTBR_ADDRESS_MASK)
        return NTASI_DART_T8110_DOMAIN_ERR_RANGE;
    expected_ttbr = NTASI_DART_T6000_TTBR_VALID |
                    (uint32_t)(l1_physical >> NTASI_DART_T6000_TTBR_SHIFT);

    if (io_read32(io, NTASI_DART_T8110_PARAMS1_OFFSET,
                  &snapshot->params1) != NTASI_DART_T8110_DOMAIN_OK ||
        io_read32(io, NTASI_DART_T6000_CONFIG_OFFSET,
                  &snapshot->protect) != NTASI_DART_T8110_DOMAIN_OK ||
        io_read32(io, NTASI_DART_T6000_TCR_SID1_OFFSET,
                  &snapshot->tcr_sid1) != NTASI_DART_T8110_DOMAIN_OK ||
        io_read32(io, NTASI_DART_T6000_TTBR_SID1_OFFSET,
                  &snapshot->ttbr_sid1) != NTASI_DART_T8110_DOMAIN_OK ||
        io_read32(io, NTASI_DART_T6000_STREAM_COMMAND_OFFSET,
                  &snapshot->tlb_command) != NTASI_DART_T8110_DOMAIN_OK)
        return NTASI_DART_T8110_DOMAIN_ERR_IO;
    snapshot->valid = 1;

    page_shift = (snapshot->params1 &
                  NTASI_DART_T8110_PARAMS1_LOG2_PAGE_SIZE_MASK) >>
                 NTASI_DART_T8110_PARAMS1_LOG2_PAGE_SIZE_SHIFT;
    if (page_shift != NTASI_DART_T8110_PAGE_SHIFT)
        return NTASI_DART_T8110_DOMAIN_ERR_PARAMS;
    if ((snapshot->tlb_command & NTASI_DART_T6000_STREAM_COMMAND_BUSY) != 0u)
        return NTASI_DART_T8110_DOMAIN_ERR_BUSY;
    /* A locked CONFIG drops the handoff writes; the exact readback catches it. */
    if (snapshot->tcr_sid1 != NTASI_DART_T6000_TCR_TRANSLATE_ENABLE ||
        snapshot->ttbr_sid1 != expected_ttbr)
        return NTASI_DART_T8110_DOMAIN_ERR_READBACK;
    return NTASI_DART_T8110_DOMAIN_OK;
}
