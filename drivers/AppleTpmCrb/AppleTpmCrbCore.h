/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_TPM_CRB_CORE_H
#define NTASI_APPLE_TPM_CRB_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Shared wire contract for the emulated TPM 2.0 CRB (Command Response Buffer).
 *
 * The same TPM is described to three different consumers:
 *
 *   - the guest, through the EL2 CRB register file in m1n1's src/hv_tpm.c;
 *   - firmware (Project Mu), through the ACPI "TPM2" table and the MSFT0101
 *     device object that point the OS at those registers;
 *   - the host, through drivers/AppleTpmCrb/host/tpm_host.py, which runs each
 *     command on a real TPM 2.0 engine (swtpm or the ms-tpm-20-ref
 *     simulator) and returns the raw response.
 *
 * m1n1, Mu and Glass are separate repositories that must agree on the same
 * boot, so the register layout, the INTF_ID probe value, the TPM 2.0 wire
 * header rules and the ACPI encoding are stated here once. hv_tpm.c names
 * these functions in its comments, and the host tests feed the exact byte
 * sequences the EL2 side produces and consumes.
 *
 * Nothing in this module touches MMIO, the WDK or an OS. It is portable C11
 * with no dependency beyond the C library, so every rule below is
 * host-testable.
 *
 * Normative references:
 *   - TCG PC Client Platform TPM Profile (PTP) v1.05 r14, Tables 12 and 25;
 *   - edk2 MdePkg TpmPtp.h (register offsets) and Tpm2Acpi.h (TPM2 table);
 *   - TCG ACPI Specification v1.3 r8 Table 7 and the Microsoft TEE ACPI
 *     Profile Table 3 (the two agree on every TPM2 offset);
 *   - TPM 2.0 Library Specification Part 1, section 18 (command/response
 *     header: tag(2) | size(4) | commandCode/responseCode(4), big-endian).
 */

/* ------------------------------------------------------------------------- */
/* CRB register offsets within one 4 KiB locality page                       */
/* ------------------------------------------------------------------------- */

#define NTASI_TPM_LOC_STATE      0x000u
#define NTASI_TPM_LOC_CTRL       0x008u
#define NTASI_TPM_LOC_STS        0x00cu
#define NTASI_TPM_INTF_ID        0x030u
#define NTASI_TPM_CTRL_EXT       0x038u
#define NTASI_TPM_CTRL_REQ       0x040u
#define NTASI_TPM_CTRL_STS       0x044u
#define NTASI_TPM_CTRL_CANCEL    0x048u
#define NTASI_TPM_CTRL_START     0x04cu
#define NTASI_TPM_INT_ENABLE     0x050u
#define NTASI_TPM_INT_STS        0x054u
#define NTASI_TPM_CTRL_CMD_SIZE  0x058u
#define NTASI_TPM_CMD_LADDR      0x05cu
#define NTASI_TPM_CMD_HADDR      0x060u
#define NTASI_TPM_CTRL_RSP_SIZE  0x064u
#define NTASI_TPM_CTRL_RSP_ADDR  0x068u
#define NTASI_TPM_DATA_BUFFER    0x080u

#define NTASI_TPM_LOCALITY_SIZE  0x1000u
#define NTASI_TPM_DATA_SIZE      (NTASI_TPM_LOCALITY_SIZE - NTASI_TPM_DATA_BUFFER)

/* Register bits, named as the TCG PTP tables name them. */
#define NTASI_TPM_REQ_CMD_READY  (1u << 0)
#define NTASI_TPM_REQ_GO_IDLE    (1u << 1)
#define NTASI_TPM_STS_TPM_STS    (1u << 0)
#define NTASI_TPM_STS_TPM_IDLE   (1u << 1)
#define NTASI_TPM_START_START    (1u << 0)
#define NTASI_TPM_CANCEL_CANCEL  (1u << 0)

#define NTASI_TPM_LOC_CTRL_REQUEST_ACCESS (1u << 0)
#define NTASI_TPM_LOC_CTRL_RELINQUISH     (1u << 1)
#define NTASI_TPM_LOC_STS_GRANTED         (1u << 0)
#define NTASI_TPM_LOC_STATE_LOC_ASSIGNED  (1u << 1)
#define NTASI_TPM_LOC_STATE_VALID_STS     (1u << 7)

/*
 * The ACPI TPM2 table does not point at the locality page base: it points at
 * the Control Area, which starts at TPM_CTRL_REQ (base + 0x40). The Control
 * Area is a window over the same registers (Microsoft TEE ACPI Profile,
 * Table 4):
 *
 *   +0x00 Reserved          -> TPM_CTRL_REQ      (0x40)
 *   +0x04 Error             -> TPM_CTRL_STS      (0x44)
 *   +0x08 Cancel            -> TPM_CTRL_CANCEL   (0x48)
 *   +0x0c Start             -> TPM_CTRL_START    (0x4c)
 *   +0x10 Interrupt Control -> TPM_INT_ENABLE    (0x50)
 *   +0x18 Command Size      -> TPM_CTRL_CMD_SIZE (0x58)
 *   +0x1c Command address   -> TPM_CMD_LADDR     (0x5c), TPM_CMD_HADDR (0x60)
 *   +0x24 Response Size     -> TPM_CTRL_RSP_SIZE (0x64)
 *   +0x28 Response address  -> TPM_CTRL_RSP_ADDR (0x68)
 *
 * Publishing the base here instead of base + 0x40 puts the guest's first
 * write (CTRL_REQ) 0x40 bytes below where the device decodes it.
 */
#define NTASI_TPM_CTRL_AREA_OFFSET NTASI_TPM_CTRL_REQ

/* ------------------------------------------------------------------------- */
/* TPM_CRB_INTF_ID (offset 0x30): the value edk2 and Windows probe for       */
/* ------------------------------------------------------------------------- */

/*
 * Bit layout (edk2 TpmPtp.h PTP_CRB_INTERFACE_IDENTIFIER):
 *
 *   InterfaceType      bits [3:0]   CRB = 1
 *   InterfaceVersion   bits [7:4]   1
 *   CapLocality        bit 8
 *   CapCRBIdleBypass   bit 9
 *   Reserved           bit 10
 *   CapDataXferSize    bits [12:11]
 *   CapFIFO            bit 13
 *   CapCRB             bit 14
 *   CapIFRes           bits [16:15]
 *   InterfaceSelector  bits [18:17] CRB = 1
 *   IntfSelLock        bit 19
 *   Reserved           bits [23:20]
 *   Rid                bits [31:24]
 *
 * edk2's Tpm2GetPtpInterface() only treats a device as a CRB if
 * InterfaceType is 1, InterfaceVersion is 1 or 2, and CapCRB is set; anything
 * else is rejected before Windows is ever told a TPM exists.
 *
 * CapLocality (bit 8) is deliberately clear: only locality 0 is implemented
 * and advertising more would invite a request that never gets granted.
 * CapCRBIdleBypass (bit 9) is clear so the guest walks the full
 * goIdle/cmdReady handshake, which is the path edk2 actually exercises.
 */
#define NTASI_TPM_INTF_ID_VALUE                                             \
    ((uint32_t)((1u << 0) |  /* InterfaceType      = CRB, bits [3:0] */     \
                (1u << 4) |  /* InterfaceVersion  = 1, bits [7:4]    */     \
                (1u << 14) | /* CapCRB, bit 14                      */     \
                (1u << 17))) /* InterfaceSelector = CRB, bits [18:17] */

/* ------------------------------------------------------------------------- */
/* TPM 2.0 wire header                                                       */
/* ------------------------------------------------------------------------- */

#define NTASI_TPM_ST_NO_SESSIONS 0x8001u
#define NTASI_TPM_ST_SESSIONS    0x8002u
#define NTASI_TPM_RC_SUCCESS     0x00000000u
#define NTASI_TPM_RC_INITIALIZE  0x00000100u
#define NTASI_TPM_RC_FAILURE     0x00000101u
#define NTASI_TPM_HEADER_LEN     10u

#define NTASI_TPM_CC_GET_CAPABILITY     0x0000017au
#define NTASI_TPM_CAP_TPM_PROPERTIES    0x00000006u
#define NTASI_TPM_PT_MANUFACTURER       0x00000105u

/* TPM2_GetCapability(TPM_CAP_TPM_PROPERTIES, TPM_PT_MANUFACTURER, 1). */
#define NTASI_TPM_PROBE_LEN 22u

/*
 * Address of the Control Area for a locality page at `locality_base`, i.e.
 * the value the TPM2 ACPI table must publish as AddressOfControlArea.
 * Returns 0 (which ACPI defines as "no Control Area") when the base is zero
 * or not 4 KiB aligned.
 */
uint64_t ntasi_tpm_control_area(uint64_t locality_base);

/*
 * Exact command length from the wire header, or 0 to refuse.
 *
 * The header's own size field is authoritative for how many bytes the engine
 * executes, but it may never exceed what the guest actually presented: the
 * tail of the CRB data buffer is stale data from earlier commands, and no
 * engine should ever see it. Refuses avail < 10, a tag other than
 * NO_SESSIONS/SESSIONS, and a size below the header or above avail.
 */
size_t ntasi_tpm_cmd_frame_check(const uint8_t *cmd, size_t avail);

/*
 * True only when the response header agrees with the byte count EXACTLY.
 *
 * A response is shown to the guest only if 10 <= len <= TPM_DATA_SIZE, the
 * tag is NO_SESSIONS or SESSIONS, and the size field equals len. A mismatch
 * means the transport lost or invented bytes, and there is no safe way to
 * guess which.
 */
bool ntasi_tpm_rsp_frame_check(const uint8_t *rsp, size_t len);

/*
 * Write the well-formed TPM_RC_FAILURE response (tag NO_SESSIONS, size 10,
 * response code 0x00000101, big-endian) at `frame` and return 10, or return
 * 0 when `frame` is NULL or `frame_max` is smaller than one header.
 */
size_t ntasi_tpm_failure_frame(uint8_t *frame, size_t frame_max);

/*
 * Decide what the guest sees after a backend attempt.
 *
 * `rsp` holds the backend's answer of `rsp_len` bytes in a buffer of
 * `rsp_max` bytes. If those bytes form a valid response frame that lies
 * inside the buffer (ntasi_tpm_rsp_frame_check), the answer is kept and its
 * length returned. Otherwise -- no engine, malformed guest command, a
 * backend that returned nothing, more than the buffer holds or a frame that
 * disagrees with its own header -- a well-formed TPM_RC_FAILURE is written
 * over the start of the buffer and 10 is returned. The guest never hangs on
 * stale bytes and a bad TPM never gets to answer a command it did not run.
 *
 * Returns 0 only when `rsp` is NULL or `rsp_max` cannot even hold the
 * failure header.
 */
size_t ntasi_tpm_backend_finalize(uint8_t *rsp, size_t rsp_max,
                                  size_t rsp_len);

/*
 * Build the liveness probe command (TPM2_GetCapability for
 * TPM_PT_MANUFACTURER). Returns NTASI_TPM_PROBE_LEN, or 0 when `out` is
 * NULL or `out_max` is too small. The host transport sends exactly these
 * bytes from tpm_host.probe() before the guest's own Startup transition,
 * and the probe must not issue Startup itself.
 */
size_t ntasi_tpm_build_probe(uint8_t *out, size_t out_max);

/* ------------------------------------------------------------------------- */
/* ACPI encoding: the "TPM2" table and the MSFT0101 device object            */
/* ------------------------------------------------------------------------- */

/*
 * Hardware ID of the TPM 2.0 ACPI device (Microsoft TEE ACPI Profile,
 * section 4.3.2: _HID MUST be "MSFT0101", or _CID MUST be "MSFT0101").
 * The string is eight ASCII characters, no terminator.
 */
#define NTASI_TPM_ACPI_HID        "MSFT0101"

/*
 * "TPM2" table, revision 4, 52 bytes. Layout (little-endian fields):
 *
 *   0x00 4  Signature              "TPM2"
 *   0x04 4  Length                 52
 *   0x08 1  Revision               4
 *   0x09 1  Checksum               sum of all 52 bytes is zero
 *   0x0a 6  OEM ID                 "AURORA"
 *   0x10 8  OEM Table ID           "AURATPM0"
 *   0x18 4  OEM Revision           1
 *   0x1c 4  Creator ID             "AUR "
 *   0x20 4  Creator Revision       1
 *   0x24 4  Flags                  PlatformClass in bits [15:0]: 0 = client
 *   0x28 8  AddressOfControlArea   locality_base + 0x40
 *   0x30 4  StartMethod            7 = Command Response Buffer
 *
 * Start method 7 has no start-method-specific parameters, so the table ends
 * right after StartMethod even though revision 4 allows for them.
 */
#define NTASI_TPM2_ACPI_SIGNATURE        "TPM2"
#define NTASI_TPM2_ACPI_TABLE_LENGTH     52u
#define NTASI_TPM2_ACPI_REVISION         4u
#define NTASI_TPM2_ACPI_OEM_ID           "AURORA"
#define NTASI_TPM2_ACPI_OEM_TABLE_ID     "AURATPM0"
#define NTASI_TPM2_ACPI_OEM_REVISION     1u
#define NTASI_TPM2_ACPI_CREATOR_ID       "AUR "
#define NTASI_TPM2_ACPI_CREATOR_REVISION 1u

#define NTASI_TPM2_ACPI_FLAGS_OFFSET        36u
#define NTASI_TPM2_ACPI_CONTROL_AREA_OFFSET 40u
#define NTASI_TPM2_ACPI_START_METHOD_OFFSET 48u

#define NTASI_TPM2_ACPI_PLATFORM_CLASS_MASK   0x0000ffffu
#define NTASI_TPM2_ACPI_PLATFORM_CLASS_CLIENT 0u

#define NTASI_TPM2_ACPI_START_METHOD_CRB 7u

/*
 * ACPI checksum value for a table: the byte that makes the sum of every byte
 * in the table zero modulo 256. Pass the table with its Checksum field zeroed
 * to get the value to store; pass a finished table to verify it (0 = valid).
 */
uint8_t ntasi_tpm_acpi_checksum(const uint8_t *table, size_t length);

/*
 * Serialize the "TPM2" table for a locality page at `locality_base`.
 * Returns NTASI_TPM2_ACPI_TABLE_LENGTH, or 0 when `out` is NULL, `out_max` is
 * too small, or the base is not a valid nonzero 4 KiB aligned address. The
 * table is only written when it can be completed.
 */
size_t ntasi_tpm_acpi_build_tpm2(uint64_t locality_base, uint8_t *out,
                                 size_t out_max);

/*
 * _CRS resource template bytes for the MSFT0101 device: one QWordMemory
 * descriptor (resource consumer, positive decode, MinFixed, MaxFixed,
 * non-cacheable, read/write) claiming the whole 4 KiB locality page, then
 * the End Tag descriptor. 46 + 2 = 48 bytes.
 *
 * A QWordMemory descriptor is used rather than Memory32Fixed because the
 * TPM locality page is allocated in the device MMIO aperture, above 4 GiB,
 * and 64-bit bases are what Mu's AmlCodeGenRdQWordMemory() already emits for
 * every other device.
 *
 * Descriptor bytes: 8a 2b 00 | 00 (memory) | 0c (general flags) |
 * 01 (type flags: read/write, non-cacheable, memory, static type) |
 * granularity 0 (8) | minimum (8) | maximum (8) | translation 0 (8) |
 * length (8) | end tag 79 00.
 */
#define NTASI_TPM_ACPI_CRS_QWORD_TAG            0x8au
#define NTASI_TPM_ACPI_CRS_DESCRIPTOR_LENGTH    43u
#define NTASI_TPM_ACPI_CRS_END_TAG              0x79u
#define NTASI_TPM_ACPI_CRS_SIZE                 48u

/*
 * Serialize the MSFT0101 _CRS resource template bytes for a locality page at
 * `locality_base`. Returns NTASI_TPM_ACPI_CRS_SIZE, or 0 when `out` is NULL,
 * `out_max` is too small, or the base is not a valid nonzero 4 KiB aligned
 * address.
 */
size_t ntasi_tpm_acpi_build_crs(uint64_t locality_base, uint8_t *out,
                                size_t out_max);

#endif /* NTASI_APPLE_TPM_CRB_CORE_H */
