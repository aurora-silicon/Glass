/* SPDX-License-Identifier: MIT */
#include "../AppleTpmCrbCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Golden vectors are literal bytes on purpose. The command and response
 * frames below are what the EL2 side (m1n1 src/hv_tpm.c) and a TPM 2.0
 * engine exchange on the wire, written out by hand rather than generated
 * from the macros under test, so a core that "passes" by agreeing with a
 * copy of its own constants is not possible.
 */

/* TPM2_Startup(TPM_SU_CLEAR): tag NO_SESSIONS, size 12, cc 0x144. */
static const uint8_t k_startup_clear_cmd[] = {
    0x80, 0x01, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x01, 0x44, 0x00, 0x00,
};

/* TPM2_Startup(TPM_SU_CLEAR) answer from a healthy engine: rc 0. */
static const uint8_t k_startup_clear_rsp[] = {
    0x80, 0x01, 0x00, 0x00, 0x00, 0x0a, 0x00, 0x00, 0x00, 0x00,
};

/* The failure answer the device must give when the backend cannot. */
static const uint8_t k_rc_failure_rsp[] = {
    0x80, 0x01, 0x00, 0x00, 0x00, 0x0a, 0x00, 0x00, 0x01, 0x01,
};

/* TPM2_GetCapability(TPM_CAP_TPM_PROPERTIES, TPM_PT_MANUFACTURER, 1). */
static const uint8_t k_get_capability_probe[] = {
    0x80, 0x01, 0x00, 0x00, 0x00, 0x16, 0x00, 0x00, 0x01, 0x7a,
    0x00, 0x00, 0x00, 0x06, 0x00, 0x00, 0x01, 0x05, 0x00, 0x00, 0x00, 0x01,
};

/* A locality page in the device MMIO aperture, above 4 GiB. */
#define TEST_TPM_BASE UINT64_C(0x200800000)

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("apple-tpm-crb: FAIL: %s\n", what);
        exit(1);
    }
}

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t read_le64(const uint8_t *p)
{
    return (uint64_t)read_le32(p) | ((uint64_t)read_le32(p + 4) << 32);
}

static void test_crb_layout(void)
{
    /* The register offsets TCG PTP Table 12 / Table 25 and edk2 TpmPtp.h
     * agree on. A wrong offset is not a crash: it is a guest that polls a
     * register nobody updates. */
    check(NTASI_TPM_LOC_STATE == 0x000u, "LOC_STATE offset");
    check(NTASI_TPM_LOC_CTRL == 0x008u, "LOC_CTRL offset");
    check(NTASI_TPM_LOC_STS == 0x00cu, "LOC_STS offset");
    check(NTASI_TPM_INTF_ID == 0x030u, "INTF_ID offset");
    check(NTASI_TPM_CTRL_EXT == 0x038u, "CTRL_EXT offset");
    check(NTASI_TPM_CTRL_REQ == 0x040u, "CTRL_REQ offset");
    check(NTASI_TPM_CTRL_STS == 0x044u, "CTRL_STS offset");
    check(NTASI_TPM_CTRL_CANCEL == 0x048u, "CTRL_CANCEL offset");
    check(NTASI_TPM_CTRL_START == 0x04cu, "CTRL_START offset");
    check(NTASI_TPM_INT_ENABLE == 0x050u, "INT_ENABLE offset");
    check(NTASI_TPM_INT_STS == 0x054u, "INT_STS offset");
    check(NTASI_TPM_CTRL_CMD_SIZE == 0x058u, "CTRL_CMD_SIZE offset");
    check(NTASI_TPM_CMD_LADDR == 0x05cu, "CMD_LADDR offset");
    check(NTASI_TPM_CMD_HADDR == 0x060u, "CMD_HADDR offset");
    check(NTASI_TPM_CTRL_RSP_SIZE == 0x064u, "CTRL_RSP_SIZE offset");
    check(NTASI_TPM_CTRL_RSP_ADDR == 0x068u, "CTRL_RSP_ADDR offset");
    check(NTASI_TPM_DATA_BUFFER == 0x080u, "DATA_BUFFER offset");
    check(NTASI_TPM_LOCALITY_SIZE == 0x1000u, "locality page size");
    check(NTASI_TPM_DATA_SIZE == 0xf80u, "data buffer size");

    /*
     * The Control Area the ACPI table points at is a window over the same
     * registers: every field of Microsoft's Table 4 must land on the CRB
     * register that implements it.
     */
    check(NTASI_TPM_CTRL_AREA_OFFSET == 0x40u, "control area offset");
    check(NTASI_TPM_CTRL_AREA_OFFSET + 0x00u == NTASI_TPM_CTRL_REQ,
          "control area +0x00 is CTRL_REQ");
    check(NTASI_TPM_CTRL_AREA_OFFSET + 0x04u == NTASI_TPM_CTRL_STS,
          "control area +0x04 is CTRL_STS");
    check(NTASI_TPM_CTRL_AREA_OFFSET + 0x08u == NTASI_TPM_CTRL_CANCEL,
          "control area +0x08 is CTRL_CANCEL");
    check(NTASI_TPM_CTRL_AREA_OFFSET + 0x0cu == NTASI_TPM_CTRL_START,
          "control area +0x0c is CTRL_START");
    check(NTASI_TPM_CTRL_AREA_OFFSET + 0x10u == NTASI_TPM_INT_ENABLE,
          "control area +0x10 is INT_ENABLE");
    check(NTASI_TPM_CTRL_AREA_OFFSET + 0x18u == NTASI_TPM_CTRL_CMD_SIZE,
          "control area +0x18 is CTRL_CMD_SIZE");
    check(NTASI_TPM_CTRL_AREA_OFFSET + 0x1cu == NTASI_TPM_CMD_LADDR,
          "control area +0x1c is CMD_LADDR");
    check(NTASI_TPM_CTRL_AREA_OFFSET + 0x20u == NTASI_TPM_CMD_HADDR,
          "control area +0x20 is CMD_HADDR");
    check(NTASI_TPM_CTRL_AREA_OFFSET + 0x24u == NTASI_TPM_CTRL_RSP_SIZE,
          "control area +0x24 is CTRL_RSP_SIZE");
    check(NTASI_TPM_CTRL_AREA_OFFSET + 0x28u == NTASI_TPM_CTRL_RSP_ADDR,
          "control area +0x28 is CTRL_RSP_ADDR");

    check(ntasi_tpm_control_area(TEST_TPM_BASE) ==
              TEST_TPM_BASE + UINT64_C(0x40),
          "control area is base + 0x40");
    check(ntasi_tpm_control_area(TEST_TPM_BASE) ==
              TEST_TPM_BASE + NTASI_TPM_CTRL_REQ,
          "control area is the CTRL_REQ register");
    check(ntasi_tpm_control_area(0u) == 0u, "zero base has no control area");
    check(ntasi_tpm_control_area(TEST_TPM_BASE + 0x100u) == 0u,
          "unaligned base has no control area");
    /* The highest locality-aligned base still yields base + 0x40 without
     * wrapping: the locality alignment keeps the addition far from 2^64. */
    check(ntasi_tpm_control_area(UINT64_MAX - 0xfffu) ==
              UINT64_MAX - 0xfffu + 0x40u,
          "top-aligned base yields a control area");
}

static void test_intf_id(void)
{
    uint32_t value = NTASI_TPM_INTF_ID_VALUE;

    /* TpmPtp.h layout: InterfaceType = CRB (1) in bits [3:0],
     * InterfaceVersion = 1 in bits [7:4], CapCRB in bit 14,
     * InterfaceSelector = CRB (1) in bits [18:17] (so bit 17 is set).
     * CapLocality is bit 8 and CapCRBIdleBypass is bit 9. */
    check(value == 0x00024011u, "INTF_ID value matches TpmPtp.h");
    check((value & 0x0000000fu) == 1u, "InterfaceType is CRB, bits [3:0]");
    check(((value >> 4) & 0x0000000fu) == 1u, "InterfaceVersion is 1, bits [7:4]");
    check((value & (1u << 14)) != 0u, "CapCRB is set, bit 14");
    check((value & (1u << 17)) != 0u, "InterfaceSelector CRB is bit 17, bits [18:17]");
    /* The two deliberate clears: CapLocality is bit 8, CapCRBIdleBypass is
     * bit 9. Bits 15 and 16 are CapIFRes and stay clear too. */
    check((value & (1u << 8)) == 0u, "CapLocality stays clear, bit 8");
    check((value & (1u << 9)) == 0u, "CapCRBIdleBypass stays clear, bit 9");
    check((value & (1u << 15)) == 0u, "CapIFRes stays clear, bit 15");
    check((value & (1u << 16)) == 0u, "CapIFRes stays clear, bit 16");
    /* No stray bits anywhere else: a set CapIFRes bit is how the selector
     * ended up on the wrong bit before. */
    check((value & ~0x00024011u) == 0u, "no other INTF_ID bits are set");
}

static void test_cmd_frame_check(void)
{
    uint8_t buf[64];
    uint8_t cmd[32];

    check(ntasi_tpm_cmd_frame_check(k_startup_clear_cmd,
                                    sizeof(k_startup_clear_cmd)) == 12u,
          "Startup(CLEAR) is a 12-byte command");
    check(ntasi_tpm_cmd_frame_check(k_get_capability_probe,
                                    sizeof(k_get_capability_probe)) == 22u,
          "GetCapability probe is a 22-byte command");

    /*
     * The stale-tail case: a full 64-byte CRB buffer whose first 12 bytes
     * are a Startup(CLEAR) command. The engine must execute 12 bytes, never
     * the 52 stale bytes behind it.
     */
    memset(buf, 0xaa, sizeof(buf));
    memcpy(buf, k_startup_clear_cmd, sizeof(k_startup_clear_cmd));
    check(ntasi_tpm_cmd_frame_check(buf, sizeof(buf)) == 12u,
          "stale tail after a valid command is not executed");

    /* The guest declared fewer bytes than the header claims: refuse, even
     * though the bytes behind it look like a command. */
    check(ntasi_tpm_cmd_frame_check(buf, 11u) == 0u,
          "header size above avail is refused");
    check(ntasi_tpm_cmd_frame_check(buf, 9u) == 0u,
          "avail below header length is refused");
    check(ntasi_tpm_cmd_frame_check(buf, 0u) == 0u, "zero avail is refused");
    check(ntasi_tpm_cmd_frame_check(NULL, 12u) == 0u, "NULL command is refused");

    /* A command whose own size field is below the 10-byte header. */
    memset(cmd, 0, sizeof(cmd));
    cmd[0] = 0x80;
    cmd[1] = 0x01;
    cmd[5] = 9u;
    check(ntasi_tpm_cmd_frame_check(cmd, sizeof(cmd)) == 0u,
          "size below header is refused");
    cmd[5] = 10u;
    check(ntasi_tpm_cmd_frame_check(cmd, sizeof(cmd)) == 10u,
          "10-byte command is exact");
    check(ntasi_tpm_cmd_frame_check(cmd, 10u) == 10u,
          "10-byte command with matching avail");

    /* size = 0xffffffff: the arithmetic must not wrap into "fits". */
    cmd[2] = 0xffu;
    cmd[3] = 0xffu;
    cmd[4] = 0xffu;
    cmd[5] = 0xffu;
    check(ntasi_tpm_cmd_frame_check(cmd, sizeof(cmd)) == 0u,
          "huge size field is refused");

    /* SESSIONS is the other legal tag. */
    cmd[0] = 0x80;
    cmd[1] = 0x02;
    cmd[2] = 0;
    cmd[3] = 0;
    cmd[4] = 0;
    cmd[5] = 10u;
    check(ntasi_tpm_cmd_frame_check(cmd, sizeof(cmd)) == 10u,
          "SESSIONS-tagged command is accepted");

    /* Any other tag is a malformed command. */
    cmd[1] = 0x03;
    check(ntasi_tpm_cmd_frame_check(cmd, sizeof(cmd)) == 0u,
          "unknown tag is refused");
    cmd[1] = 0x00;
    check(ntasi_tpm_cmd_frame_check(cmd, sizeof(cmd)) == 0u,
          "0x8000 tag is refused");
}

static void test_rsp_frame_check(void)
{
    uint8_t buf[4096];
    uint8_t rsp[16];

    check(ntasi_tpm_rsp_frame_check(k_startup_clear_rsp,
                                    sizeof(k_startup_clear_rsp)),
          "Startup success response is valid");
    check(ntasi_tpm_rsp_frame_check(k_rc_failure_rsp,
                                    sizeof(k_rc_failure_rsp)),
          "TPM_RC_FAILURE response is valid");

    /* A SESSIONS-tagged response is legal too. */
    memset(rsp, 0, sizeof(rsp));
    rsp[0] = 0x80;
    rsp[1] = 0x02;
    rsp[5] = 10u;
    check(ntasi_tpm_rsp_frame_check(rsp, 10u),
          "SESSIONS-tagged response is valid");

    /* Header must agree with the byte count exactly. */
    check(!ntasi_tpm_rsp_frame_check(k_startup_clear_rsp, 11u),
          "response shorter than its size field is refused");
    check(!ntasi_tpm_rsp_frame_check(k_startup_clear_rsp, 9u),
          "response below header length is refused");

    memcpy(rsp, k_startup_clear_rsp, sizeof(k_startup_clear_rsp));
    rsp[5] = 11u;
    check(!ntasi_tpm_rsp_frame_check(rsp, 10u),
          "response whose size field disagrees with len is refused");
    rsp[5] = 10u;
    rsp[1] = 0x03;
    check(!ntasi_tpm_rsp_frame_check(rsp, 10u),
          "response with an unknown tag is refused");

    /* Size bounds: the CRB data buffer is the hard ceiling. */
    memset(buf, 0, sizeof(buf));
    buf[0] = 0x80;
    buf[1] = 0x01;
    buf[4] = (uint8_t)((NTASI_TPM_DATA_SIZE >> 8) & 0xffu);
    buf[5] = (uint8_t)(NTASI_TPM_DATA_SIZE & 0xffu);
    check(ntasi_tpm_rsp_frame_check(buf, NTASI_TPM_DATA_SIZE),
          "response of exactly TPM_DATA_SIZE bytes is valid");
    check(!ntasi_tpm_rsp_frame_check(buf, NTASI_TPM_DATA_SIZE + 1u),
          "response larger than TPM_DATA_SIZE is refused");
    check(!ntasi_tpm_rsp_frame_check(NULL, 10u), "NULL response is refused");
}

static void test_failure_frame_and_finalize(void)
{
    uint8_t buf[4096];
    uint8_t frame[16];
    uint8_t valid[32];

    check(ntasi_tpm_failure_frame(frame, sizeof(frame)) == 10u,
          "failure frame is 10 bytes");
    check(memcmp(frame, k_rc_failure_rsp, sizeof(k_rc_failure_rsp)) == 0,
          "failure frame is the golden TPM_RC_FAILURE bytes");
    check(ntasi_tpm_failure_frame(frame, 9u) == 0u,
          "failure frame needs room for a header");
    check(ntasi_tpm_failure_frame(NULL, 16u) == 0u,
          "failure frame refuses NULL");

    /* A valid backend answer is kept verbatim. */
    memset(buf, 0xaa, sizeof(buf));
    memcpy(buf, k_startup_clear_rsp, sizeof(k_startup_clear_rsp));
    check(ntasi_tpm_backend_finalize(buf, sizeof(buf),
                                     sizeof(k_startup_clear_rsp)) == 10u,
          "valid response length is returned");
    check(memcmp(buf, k_startup_clear_rsp, sizeof(k_startup_clear_rsp)) == 0,
          "valid response bytes are untouched");

    /* Backend declined (no engine, transport error): stale bytes in the
     * buffer must not survive as the answer. */
    memset(buf, 0xaa, sizeof(buf));
    memcpy(buf, k_startup_clear_rsp, sizeof(k_startup_clear_rsp));
    check(ntasi_tpm_backend_finalize(buf, sizeof(buf), 0u) == 10u,
          "declined backend answers 10 bytes");
    check(memcmp(buf, k_rc_failure_rsp, sizeof(k_rc_failure_rsp)) == 0,
          "declined backend is replaced by TPM_RC_FAILURE");

    /* Backend returned garbage, a truncated frame, a frame whose size field
     * disagrees, or more bytes than the buffer holds. */
    memset(buf, 0, sizeof(buf));
    check(ntasi_tpm_backend_finalize(buf, sizeof(buf), 10u) == 10u,
          "all-zero garbage answers 10 bytes");
    check(memcmp(buf, k_rc_failure_rsp, sizeof(k_rc_failure_rsp)) == 0,
          "all-zero garbage is replaced by TPM_RC_FAILURE");

    memset(buf, 0xaa, sizeof(buf));
    memcpy(buf, k_startup_clear_rsp, sizeof(k_startup_clear_rsp));
    check(ntasi_tpm_backend_finalize(buf, sizeof(buf), 5u) == 10u,
          "5-byte backend answer answers 10 bytes");
    check(memcmp(buf, k_rc_failure_rsp, sizeof(k_rc_failure_rsp)) == 0,
          "short backend answer is replaced by TPM_RC_FAILURE");

    memset(buf, 0xaa, sizeof(buf));
    memcpy(buf, k_startup_clear_rsp, sizeof(k_startup_clear_rsp));
    buf[5] = 12u;
    check(ntasi_tpm_backend_finalize(buf, sizeof(buf), 10u) == 10u,
          "size mismatch answers 10 bytes");
    check(memcmp(buf, k_rc_failure_rsp, sizeof(k_rc_failure_rsp)) == 0,
          "size mismatch is replaced by TPM_RC_FAILURE");

    memset(buf, 0xaa, sizeof(buf));
    memcpy(buf, k_get_capability_probe, sizeof(k_get_capability_probe));
    buf[1] = 0x03;
    check(ntasi_tpm_backend_finalize(buf, sizeof(buf), 10u) == 10u,
          "bad tag answers 10 bytes");
    check(memcmp(buf, k_rc_failure_rsp, sizeof(k_rc_failure_rsp)) == 0,
          "bad tag is replaced by TPM_RC_FAILURE");

    memset(buf, 0xaa, sizeof(buf));
    memcpy(buf, k_startup_clear_rsp, sizeof(k_startup_clear_rsp));
    check(ntasi_tpm_backend_finalize(buf, 10u, 11u) == 10u,
          "backend answer longer than rsp_max is refused");
    check(memcmp(buf, k_rc_failure_rsp, sizeof(k_rc_failure_rsp)) == 0,
          "oversized backend answer is replaced by TPM_RC_FAILURE");

    /* A SESSIONS response of 22 bytes (GetCapability, property present)
     * passes through with its exact length. */
    memset(valid, 0, sizeof(valid));
    valid[0] = 0x80;
    valid[1] = 0x02;
    valid[5] = 22u;
    valid[6] = 0x00;
    valid[7] = 0x00;
    valid[8] = 0x00;
    valid[9] = 0x00;
    memcpy(buf, valid, 22u);
    check(ntasi_tpm_backend_finalize(buf, sizeof(buf), 22u) == 22u,
          "22-byte SESSIONS response length is kept");
    check(memcmp(buf, valid, 22u) == 0, "22-byte response is untouched");

    check(ntasi_tpm_backend_finalize(NULL, 64u, 10u) == 0u,
          "NULL buffer is refused");
    check(ntasi_tpm_backend_finalize(buf, 9u, 10u) == 0u,
          "buffer smaller than a header is refused");
}

static void test_probe_frame(void)
{
    uint8_t probe[32];

    memset(probe, 0xaa, sizeof(probe));
    check(ntasi_tpm_build_probe(probe, sizeof(probe)) == 22u,
          "probe frame is 22 bytes");
    check(memcmp(probe, k_get_capability_probe,
                 sizeof(k_get_capability_probe)) == 0,
          "probe frame matches the golden TPM2_GetCapability bytes");
    check(ntasi_tpm_cmd_frame_check(probe, 22u) == 22u,
          "probe frame is a well-formed command");
    check(ntasi_tpm_build_probe(probe, 21u) == 0u,
          "probe refuses a short output buffer");
    check(ntasi_tpm_build_probe(NULL, 32u) == 0u,
          "probe refuses NULL output");
}

static void test_acpi_tpm2_table(void)
{
    uint8_t table[64];
    uint8_t expected[NTASI_TPM2_ACPI_TABLE_LENGTH];
    unsigned int sum = 0;
    size_t i;

    /* The expected table, written out by hand. The base is
     * 0x200800000, so the control area is 0x200800040. */
    static const uint8_t golden_prefix[] = {
        'T', 'P', 'M', '2',             /* Signature                */
        0x34, 0x00, 0x00, 0x00,         /* Length = 52              */
        0x04, 0x00,                     /* Revision, checksum (0)   */
        'A', 'U', 'R', 'O', 'R', 'A',   /* OEM ID                   */
        'A', 'U', 'R', 'A', 'T', 'P', 'M', '0', /* OEM Table ID     */
        0x01, 0x00, 0x00, 0x00,         /* OEM Revision = 1         */
        'A', 'U', 'R', ' ',             /* Creator ID               */
        0x01, 0x00, 0x00, 0x00,         /* Creator Revision = 1     */
        0x00, 0x00, 0x00, 0x00,         /* Flags: client, reserved  */
        0x40, 0x00, 0x80, 0x00, 0x02, 0x00, 0x00, 0x00, /* 0x200800040 */
        0x07, 0x00, 0x00, 0x00,         /* StartMethod = 7 (CRB)    */
    };

    check(ntasi_tpm_acpi_build_tpm2(TEST_TPM_BASE, table, sizeof(table)) ==
              NTASI_TPM2_ACPI_TABLE_LENGTH,
          "TPM2 table is 52 bytes");
    check(sizeof(golden_prefix) == NTASI_TPM2_ACPI_TABLE_LENGTH,
          "golden TPM2 prefix is exactly one table");
    check(memcmp(table, golden_prefix, 9u) == 0,
          "TPM2 table header matches the golden bytes up to the checksum");
    check(memcmp(table + 10, golden_prefix + 10,
                 NTASI_TPM2_ACPI_TABLE_LENGTH - 10u) == 0,
          "TPM2 table body matches the golden bytes after the checksum");
    check(table[9] != 0u, "TPM2 table carries a nonzero checksum");

    /* Checksum: the whole table, checksum included, adds to zero. */
    for (i = 0; i < NTASI_TPM2_ACPI_TABLE_LENGTH; i++)
        sum += table[i];
    check((sum & 0xffu) == 0u, "TPM2 table sums to zero");
    check(ntasi_tpm_acpi_checksum(table, NTASI_TPM2_ACPI_TABLE_LENGTH) == 0u,
          "checksum helper validates the finished table");
    memcpy(expected, golden_prefix, sizeof(golden_prefix));
    expected[9] = 0u;
    check(ntasi_tpm_acpi_checksum(expected, sizeof(expected)) != 0u,
          "checksum helper returns a nonzero byte for an unsealed table");
    expected[9] = ntasi_tpm_acpi_checksum(expected, sizeof(expected));
    check(memcmp(expected, table, sizeof(expected)) == 0,
          "golden table with computed checksum matches the builder");

    /* Field-by-field cross-check of what Windows reads. */
    check(read_le32(table + 4) == 52u, "Length field says 52");
    check(table[8] == 4u, "Revision field is 4");
    check(read_le32(table + NTASI_TPM2_ACPI_FLAGS_OFFSET) == 0u,
          "Flags field is PlatformClass client, reserved zero");
    check((read_le32(table + NTASI_TPM2_ACPI_FLAGS_OFFSET) &
           NTASI_TPM2_ACPI_PLATFORM_CLASS_MASK) ==
              NTASI_TPM2_ACPI_PLATFORM_CLASS_CLIENT,
          "PlatformClass is client");
    check(read_le32(table + NTASI_TPM2_ACPI_START_METHOD_OFFSET) == 7u,
          "StartMethod field is 7 (CRB)");

    /*
     * The load-bearing cross-check: the address the TPM2 table publishes
     * equals base + TPM_CTRL_REQ, the register the EL2 code decodes
     * CTRL_REQ at. Publishing base itself puts the control area 0x40 bytes
     * too low.
     */
    check(read_le64(table + NTASI_TPM2_ACPI_CONTROL_AREA_OFFSET) ==
              TEST_TPM_BASE + NTASI_TPM_CTRL_REQ,
          "AddressOfControlArea equals base + TPM_CTRL_REQ");
    check(read_le64(table + NTASI_TPM2_ACPI_CONTROL_AREA_OFFSET) ==
              ntasi_tpm_control_area(TEST_TPM_BASE),
          "AddressOfControlArea equals ntasi_tpm_control_area()");
    check(read_le64(table + NTASI_TPM2_ACPI_CONTROL_AREA_OFFSET) !=
              TEST_TPM_BASE,
          "AddressOfControlArea is not the locality page base");

    /* Rejected inputs never write a table. */
    memset(table, 0xaa, sizeof(table));
    check(ntasi_tpm_acpi_build_tpm2(0u, table, sizeof(table)) == 0u,
          "zero base is refused");
    check(ntasi_tpm_acpi_build_tpm2(TEST_TPM_BASE + 0x100u, table,
                                    sizeof(table)) == 0u,
          "unaligned base is refused");
    check(ntasi_tpm_acpi_build_tpm2(TEST_TPM_BASE, table,
                                    NTASI_TPM2_ACPI_TABLE_LENGTH - 1u) == 0u,
          "short output buffer is refused");
    check(ntasi_tpm_acpi_build_tpm2(TEST_TPM_BASE, NULL, sizeof(table)) == 0u,
          "NULL output is refused");
    check(table[0] == 0xaa, "a refused table writes nothing");
}

static void test_acpi_crs(void)
{
    uint8_t crs[64];
    static const uint8_t golden[NTASI_TPM_ACPI_CRS_SIZE] = {
        0x8a, 0x2b, 0x00,             /* QWordSpace, length 43     */
        0x00,                         /* ResourceType: memory      */
        0x0c,                         /* consumer, pos, min/max fix */
        0x01,                         /* RW, non-cacheable, static */
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* granularity 0 */
        0x00, 0x00, 0x80, 0x00, 0x02, 0x00, 0x00, 0x00, /* 0x200800000   */
        0xff, 0x0f, 0x80, 0x00, 0x02, 0x00, 0x00, 0x00, /* 0x200800fff   */
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* translation 0 */
        0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* length 0x1000 */
        0x79, 0x00,                   /* End Tag                   */
    };

    check(ntasi_tpm_acpi_build_crs(TEST_TPM_BASE, crs, sizeof(crs)) ==
              NTASI_TPM_ACPI_CRS_SIZE,
          "_CRS template is 48 bytes");
    check(memcmp(crs, golden, sizeof(golden)) == 0,
          "_CRS bytes match the golden QWordMemory descriptor");
    check(crs[0] == NTASI_TPM_ACPI_CRS_QWORD_TAG, "descriptor tag is 0x8a");
    check(read_le64(crs + 14) == TEST_TPM_BASE, "descriptor minimum is base");
    check(read_le64(crs + 22) == TEST_TPM_BASE + 0xfffu,
          "descriptor maximum is base + 0xfff");
    check(read_le64(crs + 38) == NTASI_TPM_LOCALITY_SIZE,
          "descriptor length is the locality page size");

    /* The published control area lies inside the resources _CRS claims. */
    check(ntasi_tpm_control_area(TEST_TPM_BASE) >= read_le64(crs + 14) &&
              ntasi_tpm_control_area(TEST_TPM_BASE) <= read_le64(crs + 22),
          "control area lies inside the _CRS range");

    memset(crs, 0xaa, sizeof(crs));
    check(ntasi_tpm_acpi_build_crs(0u, crs, sizeof(crs)) == 0u,
          "zero base is refused");
    check(ntasi_tpm_acpi_build_crs(TEST_TPM_BASE + 0x10u, crs,
                                   sizeof(crs)) == 0u,
          "unaligned base is refused");
    check(ntasi_tpm_acpi_build_crs(TEST_TPM_BASE, crs,
                                   NTASI_TPM_ACPI_CRS_SIZE - 1u) == 0u,
          "short output buffer is refused");
    check(ntasi_tpm_acpi_build_crs(TEST_TPM_BASE, NULL, sizeof(crs)) == 0u,
          "NULL output is refused");
}

static void test_acpi_checksum(void)
{
    uint8_t bytes[4] = { 0x01u, 0x02u, 0x03u, 0x00u };

    check(ntasi_tpm_acpi_checksum(bytes, sizeof(bytes)) == 0xfau,
          "checksum of 01+02+03 is 0xfa");
    bytes[3] = ntasi_tpm_acpi_checksum(bytes, sizeof(bytes));
    check(ntasi_tpm_acpi_checksum(bytes, sizeof(bytes)) == 0u,
          "checksummed bytes sum to zero");
    check(ntasi_tpm_acpi_checksum(NULL, 4u) == 0u, "NULL table is refused");
    check(ntasi_tpm_acpi_checksum(bytes, 0u) == 0u, "empty table checksums to 0");
}

int main(void)
{
    test_crb_layout();
    test_intf_id();
    test_cmd_frame_check();
    test_rsp_frame_check();
    test_failure_frame_and_finalize();
    test_probe_frame();
    test_acpi_tpm2_table();
    test_acpi_crs();
    test_acpi_checksum();
    printf("apple-tpm-crb: CRB register, frame, finalize and ACPI contract "
           "passed\n");
    return 0;
}
