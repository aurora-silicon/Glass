/* SPDX-License-Identifier: MIT */

#include "AppleTpmCrbCore.h"

#include <string.h>

/*
 * Byte-order helpers. The TPM wire format is big-endian; ACPI table fields
 * are little-endian. Every multi-byte field is written one byte at a time so
 * the module has no alignment or host-endianness assumptions.
 */

static uint16_t
tpm_read_be16(const uint8_t *bytes)
{
    return (uint16_t)(((uint16_t)bytes[0] << 8) | (uint16_t)bytes[1]);
}

static uint32_t
tpm_read_be32(const uint8_t *bytes)
{
    return ((uint32_t)bytes[0] << 24) | ((uint32_t)bytes[1] << 16) |
           ((uint32_t)bytes[2] << 8) | (uint32_t)bytes[3];
}

static void
tpm_write_be16(uint8_t *bytes, uint16_t value)
{
    bytes[0] = (uint8_t)(value >> 8);
    bytes[1] = (uint8_t)(value & 0xffu);
}

static void
tpm_write_be32(uint8_t *bytes, uint32_t value)
{
    bytes[0] = (uint8_t)(value >> 24);
    bytes[1] = (uint8_t)((value >> 16) & 0xffu);
    bytes[2] = (uint8_t)((value >> 8) & 0xffu);
    bytes[3] = (uint8_t)(value & 0xffu);
}

static void
tpm_write_le32(uint8_t *bytes, uint32_t value)
{
    bytes[0] = (uint8_t)(value & 0xffu);
    bytes[1] = (uint8_t)((value >> 8) & 0xffu);
    bytes[2] = (uint8_t)((value >> 16) & 0xffu);
    bytes[3] = (uint8_t)(value >> 24);
}

static void
tpm_write_le64(uint8_t *bytes, uint64_t value)
{
    tpm_write_le32(bytes, (uint32_t)(value & 0xffffffffu));
    tpm_write_le32(bytes + 4, (uint32_t)(value >> 32));
}

static bool
tpm_tag_valid(const uint8_t *buf)
{
    uint16_t tag = tpm_read_be16(buf);

    return tag == NTASI_TPM_ST_NO_SESSIONS || tag == NTASI_TPM_ST_SESSIONS;
}

static bool
tpm_locality_valid(uint64_t locality_base)
{
    if (locality_base == 0u)
        return false;
    return (locality_base & (uint64_t)(NTASI_TPM_LOCALITY_SIZE - 1u)) == 0u;
}

uint64_t
ntasi_tpm_control_area(uint64_t locality_base)
{
    if (!tpm_locality_valid(locality_base))
        return 0u;
    /* A 4 KiB aligned base leaves 0xfff bytes below 2^64: no wrap. */
    return locality_base + (uint64_t)NTASI_TPM_CTRL_AREA_OFFSET;
}

size_t
ntasi_tpm_cmd_frame_check(const uint8_t *cmd, size_t avail)
{
    uint32_t hdr_size;

    if (cmd == NULL || avail < (size_t)NTASI_TPM_HEADER_LEN)
        return 0;
    if (!tpm_tag_valid(cmd))
        return 0;
    hdr_size = tpm_read_be32(cmd + 2);
    if (hdr_size < NTASI_TPM_HEADER_LEN || (size_t)hdr_size > avail)
        return 0;
    return (size_t)hdr_size;
}

bool
ntasi_tpm_rsp_frame_check(const uint8_t *rsp, size_t len)
{
    if (rsp == NULL)
        return false;
    if (len < (size_t)NTASI_TPM_HEADER_LEN ||
        len > (size_t)NTASI_TPM_DATA_SIZE)
        return false;
    if (!tpm_tag_valid(rsp))
        return false;
    return tpm_read_be32(rsp + 2) == (uint32_t)len;
}

size_t
ntasi_tpm_failure_frame(uint8_t *frame, size_t frame_max)
{
    if (frame == NULL || frame_max < (size_t)NTASI_TPM_HEADER_LEN)
        return 0;

    tpm_write_be16(frame, NTASI_TPM_ST_NO_SESSIONS);
    tpm_write_be32(frame + 2, NTASI_TPM_HEADER_LEN);
    tpm_write_be32(frame + 6, NTASI_TPM_RC_FAILURE);
    return (size_t)NTASI_TPM_HEADER_LEN;
}

size_t
ntasi_tpm_backend_finalize(uint8_t *rsp, size_t rsp_max, size_t rsp_len)
{
    if (rsp == NULL || rsp_max < (size_t)NTASI_TPM_HEADER_LEN)
        return 0;

    if (rsp_len <= rsp_max && ntasi_tpm_rsp_frame_check(rsp, rsp_len))
        return rsp_len;

    (void)ntasi_tpm_failure_frame(rsp, rsp_max);
    return (size_t)NTASI_TPM_HEADER_LEN;
}

size_t
ntasi_tpm_build_probe(uint8_t *out, size_t out_max)
{
    if (out == NULL || out_max < (size_t)NTASI_TPM_PROBE_LEN)
        return 0;

    tpm_write_be16(out, NTASI_TPM_ST_NO_SESSIONS);
    tpm_write_be32(out + 2, NTASI_TPM_PROBE_LEN);
    tpm_write_be32(out + 6, NTASI_TPM_CC_GET_CAPABILITY);
    tpm_write_be32(out + 10, NTASI_TPM_CAP_TPM_PROPERTIES);
    tpm_write_be32(out + 14, NTASI_TPM_PT_MANUFACTURER);
    tpm_write_be32(out + 18, 1u);
    return (size_t)NTASI_TPM_PROBE_LEN;
}

uint8_t
ntasi_tpm_acpi_checksum(const uint8_t *table, size_t length)
{
    uint8_t sum = 0;
    size_t i;

    if (table == NULL)
        return 0;

    for (i = 0; i < length; i++)
        sum = (uint8_t)(sum + table[i]);

    return (uint8_t)(0u - (unsigned int)sum);
}

size_t
ntasi_tpm_acpi_build_tpm2(uint64_t locality_base, uint8_t *out, size_t out_max)
{
    uint64_t control_area;

    if (out == NULL || out_max < (size_t)NTASI_TPM2_ACPI_TABLE_LENGTH)
        return 0;

    control_area = ntasi_tpm_control_area(locality_base);
    if (control_area == 0u)
        return 0;

    memset(out, 0, (size_t)NTASI_TPM2_ACPI_TABLE_LENGTH);

    memcpy(out + 0, NTASI_TPM2_ACPI_SIGNATURE,
           sizeof(NTASI_TPM2_ACPI_SIGNATURE) - 1u);
    tpm_write_le32(out + 4, NTASI_TPM2_ACPI_TABLE_LENGTH);
    out[8] = (uint8_t)NTASI_TPM2_ACPI_REVISION;
    /* out[9] is the checksum; filled in last. */
    memcpy(out + 10, NTASI_TPM2_ACPI_OEM_ID,
           sizeof(NTASI_TPM2_ACPI_OEM_ID) - 1u);
    memcpy(out + 16, NTASI_TPM2_ACPI_OEM_TABLE_ID,
           sizeof(NTASI_TPM2_ACPI_OEM_TABLE_ID) - 1u);
    tpm_write_le32(out + 24, NTASI_TPM2_ACPI_OEM_REVISION);
    memcpy(out + 28, NTASI_TPM2_ACPI_CREATOR_ID,
           sizeof(NTASI_TPM2_ACPI_CREATOR_ID) - 1u);
    tpm_write_le32(out + 32, NTASI_TPM2_ACPI_CREATOR_REVISION);
    /* PlatformClass = client (0), reserved bits zero. */
    tpm_write_le32(out + NTASI_TPM2_ACPI_FLAGS_OFFSET,
                   NTASI_TPM2_ACPI_PLATFORM_CLASS_CLIENT);
    tpm_write_le64(out + NTASI_TPM2_ACPI_CONTROL_AREA_OFFSET, control_area);
    tpm_write_le32(out + NTASI_TPM2_ACPI_START_METHOD_OFFSET,
                   NTASI_TPM2_ACPI_START_METHOD_CRB);

    out[9] = ntasi_tpm_acpi_checksum(out, NTASI_TPM2_ACPI_TABLE_LENGTH);
    return (size_t)NTASI_TPM2_ACPI_TABLE_LENGTH;
}

size_t
ntasi_tpm_acpi_build_crs(uint64_t locality_base, uint8_t *out, size_t out_max)
{
    uint64_t limit;

    if (out == NULL || out_max < (size_t)NTASI_TPM_ACPI_CRS_SIZE)
        return 0;
    if (!tpm_locality_valid(locality_base))
        return 0;

    /* A 4 KiB aligned base leaves 0xfff bytes below 2^64: no wrap. */
    limit = locality_base + (uint64_t)(NTASI_TPM_LOCALITY_SIZE - 1u);

    memset(out, 0, (size_t)NTASI_TPM_ACPI_CRS_SIZE);

    /* QWord Address Space descriptor header. */
    out[0] = NTASI_TPM_ACPI_CRS_QWORD_TAG;
    out[1] = NTASI_TPM_ACPI_CRS_DESCRIPTOR_LENGTH;
    out[2] = 0u;
    /* ResourceType: memory range. */
    out[3] = 0u;
    /*
     * GeneralFlags: resource consumer (bit 0 clear), positive decode
     * (bit 1 clear), MinFixed and MaxFixed (bits 2 and 3 set).
     */
    out[4] = 0x0cu;
    /*
     * TypeSpecificFlags: read/write (bit 0), non-cacheable (bits 2:1 = 0),
     * memory (bits 4:3 = 0), static type (bit 5 clear).
     */
    out[5] = 0x01u;
    /* Granularity at 6..13 is zero. */
    tpm_write_le64(out + 14, locality_base);
    tpm_write_le64(out + 22, limit);
    /* Translation offset at 30..37 is zero. */
    tpm_write_le64(out + 38, (uint64_t)NTASI_TPM_LOCALITY_SIZE);

    /* End Tag: the resource template terminates here. */
    out[46] = NTASI_TPM_ACPI_CRS_END_TAG;
    out[47] = 0u;
    return (size_t)NTASI_TPM_ACPI_CRS_SIZE;
}
