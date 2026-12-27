/* SPDX-License-Identifier: MIT */
#ifndef APPLE_BCM_BLUETOOTH_CORE_H
#define APPLE_BCM_BLUETOOTH_CORE_H

#include <stddef.h>
#include <stdint.h>

#define APPLE_BCM4378_BT_DEVICE_ID           0x5f69u
#define APPLE_BCM4387_BT_DEVICE_ID           0x5f71u
#define APPLE_BCM4388_BT_DEVICE_ID           0x5f72u
#define APPLE_BCM_BT_SYNTHETIC_BAR0_SIZE     0x00010000u
#define APPLE_BCM_BT_SYNTHETIC_BAR2_SIZE     0x00800000u
#define APPLE_BCM_BT_TRANSFER_RING_COUNT     9u
#define APPLE_BCM_BT_COMPLETION_RING_COUNT   6u
#define APPLE_BCM_BT_CONTEXT_VERSION         1u
#define APPLE_BCM_BT_CONTEXT_CAPABILITIES    2u
#define APPLE_BCM_BT_DOORBELL_RING           (1u << 5)

#define APPLE_BCM_BT_XFER_PAYLOAD_MAPPED     (1u << 0)
#define APPLE_BCM_BT_XFER_PAYLOAD_IN_FOOTER  (1u << 1)

/*
 * The three values of the BAR0 sleep-control register (whose offset, 0x150,
 * is in the KMDF-only header next to the other BAR0 offsets). THEY ARE NOT
 * INTERCHANGEABLE:
 *
 *   hci_bcm4377.c:65  _UNQUIESCE = 0   written on RESUME (:2440)
 *   hci_bcm4377.c:66  _AWAKE     = 2   written on EVERY enqueue (:948)
 *   hci_bcm4377.c:67  _QUIESCE   = 3   written on SUSPEND (:2429)
 *
 * bcm4377_enqueue writes _AWAKE before every doorbell, on every ring, with
 * the comment "The 4377 chips stop responding to any commands as soon as they
 * have been idle for a while. Poking the sleep control register here makes
 * them come alive again." (:944-949). This driver used to write 0 -- the
 * RESUME value -- on the HCI and ACL paths, and nothing at all on the control
 * ring, which is the ring that carries every ring-creation message
 * immediately after firmware boot.
 */
#define APPLE_BCM_BT_BAR0_SLEEP_CONTROL_UNQUIESCE 0u  /* :65 */
#define APPLE_BCM_BT_BAR0_SLEEP_CONTROL_AWAKE     2u  /* :66 */
#define APPLE_BCM_BT_BAR0_SLEEP_CONTROL_QUIESCE   3u  /* :67 */

#define APPLE_BCM_BT_CONTROL_MESSAGE_SIZE     0x34u
#define APPLE_BCM_BT_CONTROL_CREATE_TRANSFER  1u
#define APPLE_BCM_BT_CONTROL_CREATE_COMPLETION 2u
/*
 * BCM4377_CONTROL_MSG_DESTROY_XFER_RING / _DESTROY_COMPLETION_RING,
 * hci_bcm4377.c:190-191. bcm4377_hci_close() destroys every transfer and
 * completion ring with these on an orderly stop (:1377-1396); until 0.23.0.0
 * this driver never sent either, so a warm restart's controller kept twelve
 * live rings the next instance could neither reuse nor tear down.
 */
#define APPLE_BCM_BT_CONTROL_DESTROY_TRANSFER   3u
#define APPLE_BCM_BT_CONTROL_DESTROY_COMPLETION 4u
#define APPLE_BCM_BT_TRANSFER_VIRTUAL         (1u << 7)
/*
 * BCM4377_XFER_RING_FLAG_SYNC, hci_bcm4377.c:273. Set on exactly the two SCO
 * transfer rings (sco_h2d at hci_bcm4377.c:1747, sco_d2h at :1752) and on no
 * others. The ring table has carried a Sync column since physical bring-up;
 * until 0.21.0.0 AppleBcmBtBuildCreateTransfer never consumed it, so the flag
 * was correct in this driver's own description of the topology and absent from
 * the create-ring message actually put on the wire.
 */
#define APPLE_BCM_BT_TRANSFER_SYNC            (1u << 8)

/*
 * Shared common-buffer layout. These are pure protocol/ABI facts (Broadcom
 * firmware's fixed converged-IPC ring geometry), not Windows-specific, so
 * they live here rather than in the KMDF-only header even though today only
 * AppleBcmBluetooth.c consumes most of them directly.
 */
#define APPLE_BCM_BT_MAX_EVENT_SIZE           260u
#define APPLE_BCM_BT_DMA_SIZE                 0x40000u
#define APPLE_BCM_BT_CONTEXT_OFFSET           0x0000u
#define APPLE_BCM_BT_RING_STATE_OFFSET        0x0100u
#define APPLE_BCM_BT_PERIPHERAL_OFFSET        0x0200u
#define APPLE_BCM_BT_CONTROL_XFER_OFFSET      0x1000u
#define APPLE_BCM_BT_CONTROL_ACK_OFFSET       0x4000u
#define APPLE_BCM_BT_HCI_XFER_OFFSET          0x5000u
#define APPLE_BCM_BT_HCI_ACK_OFFSET           0xe000u
#define APPLE_BCM_BT_HCI_EVENT_OFFSET         0x10000u
#define APPLE_BCM_BT_CONTROL_ENTRIES          128u
#define APPLE_BCM_BT_CONTROL_ACK_ENTRIES      32u
#define APPLE_BCM_BT_HCI_ENTRIES              128u
#define APPLE_BCM_BT_HCI_COMPLETION_ENTRIES   256u
#define APPLE_BCM_BT_HCI_FOOTER_SIZE          260u

/*
 * Extended (SCO + ACL) ring layout, added to the same shared common buffer
 * as the control/HCI rings above. hci_bcm4377.c hardcodes all seven
 * transfer rings and five completion rings regardless of which are
 * actually exercised by a given profile (ring ids/doorbells are baked into
 * firmware, not negotiable), so a compliant HCI-open sequence must create
 * all of them even though this driver's BTHX capability initially declares
 * ScoSupportNone. There is ~0x1ec00 bytes of headroom after the existing
 * HCI event ring (which ends at 0x21400) inside APPLE_BCM_BT_DMA_SIZE, so
 * everything below fits without growing the common buffer.
 */
#define APPLE_BCM_BT_SCO_XFER_OFFSET          0x24000u
#define APPLE_BCM_BT_SCO_ACK_OFFSET           0x2d000u
#define APPLE_BCM_BT_SCO_EVENT_OFFSET         0x2e000u
#define APPLE_BCM_BT_ACL_H2D_OFFSET           0x37000u
#define APPLE_BCM_BT_ACL_D2H_OFFSET           0x38000u
#define APPLE_BCM_BT_SCO_ENTRIES              128u
#define APPLE_BCM_BT_SCO_COMPLETION_ENTRIES   128u
#define APPLE_BCM_BT_SCO_FOOTER_SIZE          260u
#define APPLE_BCM_BT_ACL_ENTRIES              128u

/*
 * ACL payloads do not fit inside a ring-entry footer (hci_bcm4377.c: "This
 * ring has to use mapped_payload_size because the largest ACL packet
 * doesn't fit inside the largest possible footer"), so each direction gets
 * its own dedicated mapped-payload pool, sized to match the
 * MaxAclTransferInSize this driver reports through
 * IOCTL_BTHX_QUERY_CAPABILITIES plus the 4-byte HCI ACL header that
 * BTHX_HCI_READ_WRITE_CONTEXT.Data carries inline.
 */
#define APPLE_BCM_BT_ACL_APPLICATION_DATA_SIZE 1024u
#define APPLE_BCM_BT_ACL_HDR_SIZE              4u
#define APPLE_BCM_BT_ACL_MAPPED_PAYLOAD_SIZE                                 \
    (APPLE_BCM_BT_ACL_APPLICATION_DATA_SIZE + APPLE_BCM_BT_ACL_HDR_SIZE)
#define APPLE_BCM_BT_ACL_PAYLOAD_POOL_SIZE                                   \
    (APPLE_BCM_BT_ACL_ENTRIES * APPLE_BCM_BT_ACL_MAPPED_PAYLOAD_SIZE)

#define APPLE_BCM_BT_CALIBRATION_CHUNK_SIZE   0xe6u
#define APPLE_BCM_BT_CALIBRATION_LEADING_BYTE 0x03u
#define APPLE_BCM_BT_CALIBRATION_COMMAND_SIZE                                \
    (1u + 2u + APPLE_BCM_BT_CALIBRATION_CHUNK_SIZE)
#define APPLE_BCM_BT_PTB_CHUNK_SIZE            0xcfu
#define APPLE_BCM_BT_PTB_COMMAND_SIZE          (2u + APPLE_BCM_BT_PTB_CHUNK_SIZE)
/* 3-byte HCI command header (opcode LE16 + parameter length) plus the
 * largest vendor command payload this driver ever builds. */
#define APPLE_BCM_BT_MAX_HCI_COMMAND_SIZE                                    \
    (3u + APPLE_BCM_BT_CALIBRATION_COMMAND_SIZE)

enum APPLE_BCM_BT_TRANSFER_RING_ID {
    AppleBcmBtControlH2D = 0,
    AppleBcmBtHciH2D = 1,
    AppleBcmBtHciD2H = 2,
    AppleBcmBtScoH2D = 3,
    AppleBcmBtScoD2H = 4,
    AppleBcmBtAclH2D = 5,
    AppleBcmBtAclD2H = 6
};

#pragma pack(push, 1)
typedef struct _APPLE_BCM_BT_TRANSFER_ENTRY {
    uint8_t Flags;
    uint16_t Length;
    uint8_t Reserved0;
    uint64_t Payload;
    uint16_t MessageId;
    uint8_t Reserved1[2];
} APPLE_BCM_BT_TRANSFER_ENTRY;

typedef struct _APPLE_BCM_BT_COMPLETION_ENTRY {
    uint8_t Flags;
    uint8_t Reserved0;
    uint16_t RingId;
    uint16_t MessageId;
    uint32_t Length;
    uint8_t Reserved1[6];
} APPLE_BCM_BT_COMPLETION_ENTRY;

typedef struct _APPLE_BCM_BT_CREATE_COMPLETION {
    uint8_t MessageType;
    uint8_t HeaderWords;
    uint8_t FooterWords;
    uint8_t Reserved0;
    uint16_t RingId;
    uint16_t RingIdAgain;
    uint64_t RingAddress;
    uint16_t EntryCount;
    uint32_t Unknown;
    uint8_t Reserved1[6];
    uint16_t Msi;
    uint16_t InterruptModerationDelay;
    uint32_t InterruptModerationBytes;
    uint16_t Reserved2;
    uint32_t Reserved3;
    uint8_t Reserved4[10];
} APPLE_BCM_BT_CREATE_COMPLETION;

typedef struct _APPLE_BCM_BT_CREATE_TRANSFER {
    uint8_t MessageType;
    uint8_t HeaderWords;
    uint8_t FooterWords;
    uint8_t Reserved0;
    uint16_t RingId;
    uint16_t RingIdAgain;
    uint64_t RingAddress;
    uint8_t Reserved1[8];
    uint16_t EntryCount;
    uint16_t CompletionRingId;
    uint16_t Doorbell;
    uint16_t Flags;
    uint8_t Reserved2[20];
} APPLE_BCM_BT_CREATE_TRANSFER;

/*
 * One shape serves both destroy messages: bcm4377_destroy_transfer_ring_msg
 * (hci_bcm4377.c:286-293) and bcm4377_destroy_completion_ring_msg (:234-241)
 * are byte-identical apart from msg_type -- msg_type u8, one pad byte, ring_id
 * LE16, then 48 bytes of padding to the fixed 0x34-byte control message.
 */
typedef struct _APPLE_BCM_BT_DESTROY_RING {
    uint8_t MessageType;
    uint8_t Reserved0;
    uint16_t RingId;
    uint8_t Reserved1[48];
} APPLE_BCM_BT_DESTROY_RING;

typedef struct _APPLE_BCM_BT_CONTEXT {
    uint16_t Version;
    uint16_t Size;
    uint32_t EnabledCapabilities;
    uint64_t PeripheralInfoAddress;
    uint64_t CompletionRingHeadsAddress;
    uint64_t TransferRingTailsAddress;
    uint64_t CompletionRingTailsAddress;
    uint64_t TransferRingHeadsAddress;
    uint16_t CompletionRingCount;
    uint16_t TransferRingCount;
    uint64_t ControlCompletionRingAddress;
    uint64_t ControlTransferRingAddress;
    uint16_t ControlTransferEntryCount;
    uint16_t ControlCompletionEntryCount;
    uint16_t ControlTransferDoorbell;
    uint16_t ControlCompletionDoorbell;
    uint16_t ControlTransferMsi;
    uint16_t ControlCompletionMsi;
    uint8_t ControlTransferHeaderWords;
    uint8_t ControlTransferFooterWords;
    uint8_t ControlCompletionHeaderWords;
    uint8_t ControlCompletionFooterWords;
    uint16_t Reserved0;
    uint16_t Reserved1;
    uint64_t ScratchAddress;
    uint32_t ScratchSize;
    uint32_t Reserved2;
} APPLE_BCM_BT_CONTEXT;

typedef struct _APPLE_BCM_BT_RING_STATE {
    uint16_t CompletionHead[APPLE_BCM_BT_COMPLETION_RING_COUNT];
    uint16_t CompletionTail[APPLE_BCM_BT_COMPLETION_RING_COUNT];
    uint16_t TransferHead[APPLE_BCM_BT_TRANSFER_RING_COUNT];
    uint16_t TransferTail[APPLE_BCM_BT_TRANSFER_RING_COUNT];
} APPLE_BCM_BT_RING_STATE;
#pragma pack(pop)

typedef struct _APPLE_BCM_BT_CONTEXT_ADDRESSES {
    uint64_t PeripheralInfo;
    uint64_t CompletionHeads;
    uint64_t TransferTails;
    uint64_t CompletionTails;
    uint64_t TransferHeads;
    uint64_t ControlCompletionRing;
    uint64_t ControlTransferRing;
    uint64_t Scratch;
} APPLE_BCM_BT_CONTEXT_ADDRESSES;

void AppleBcmBtBuildContext(APPLE_BCM_BT_CONTEXT *Context,
                            const APPLE_BCM_BT_CONTEXT_ADDRESSES *Addresses,
                            uint16_t ControlTransferEntryCount,
                            uint16_t ControlCompletionEntryCount,
                            uint32_t ScratchSize);
int AppleBcmBtClassifySyntheticBars(const uint32_t *Lengths, size_t Count,
                                    size_t *Bar0Index, size_t *Bar2Index);
uint32_t AppleBcmBtEncodeDoorbell(uint8_t Doorbell, uint16_t Value);
uint16_t AppleBcmBtEncodeMessageId(uint8_t Generation, uint8_t Id);
int AppleBcmBtDecodeMessageId(uint16_t Raw, uint8_t ExpectedGeneration,
                              uint16_t EntryCount, uint8_t *Id);
void AppleBcmBtBuildTransfer(APPLE_BCM_BT_TRANSFER_ENTRY *Entry,
                             uint16_t RawMessageId, uint64_t PayloadAddress,
                             uint16_t Length, int PayloadMapped);
int AppleBcmBtValidateCompletion(
    const APPLE_BCM_BT_COMPLETION_ENTRY *Completion, uint16_t ExpectedRing,
    uint8_t ExpectedGeneration, uint16_t EntryCount, uint8_t *MessageId);
void AppleBcmBtBuildCreateCompletion(APPLE_BCM_BT_CREATE_COMPLETION *Message,
                                     uint16_t RingId, uint64_t RingAddress,
                                     uint16_t EntryCount,
                                     uint16_t FooterBytes);
void AppleBcmBtBuildCreateTransfer(APPLE_BCM_BT_CREATE_TRANSFER *Message,
                                   uint16_t RingId, uint64_t RingAddress,
                                   uint16_t EntryCount,
                                   uint16_t CompletionRingId,
                                   uint16_t Doorbell, uint16_t FooterBytes,
                                   int VirtualRing, int SyncRing);
/* bcm4377_destroy_transfer_ring (hci_bcm4377.c:1110-1112) and
 * bcm4377_destroy_completion_ring (:1020-1022): msg_type plus the ring id,
 * everything else zero. */
void AppleBcmBtBuildDestroyTransfer(APPLE_BCM_BT_DESTROY_RING *Message,
                                    uint16_t RingId);
void AppleBcmBtBuildDestroyCompletion(APPLE_BCM_BT_DESTROY_RING *Message,
                                      uint16_t RingId);

/*
 * Physical PCI resource classification. Unlike the synthetic (QEMU) path,
 * where BAR0/BAR2 are distinguished by their distinctive sizes because the
 * model exposes exactly two same-shaped memory resources in arbitrary
 * order, a physical BCM4388 has a 64-bit BAR0 and a 64-bit BAR2 with no
 * BAR1/BAR3 in between, so pci.sys presents exactly two memory resources in
 * ascending BAR order: index 0 is always BAR0, index 1 is always BAR2. This
 * still fails closed on any resource count other than exactly two rather
 * than assuming it elsewhere in the driver.
 */
int AppleBcmBtClassifyPhysicalBars(size_t Count, size_t *Bar0Index,
                                   size_t *Bar2Index);

/*
 * Confirms the ACPI/PnP-assigned BAR lengths actually cover the highest byte
 * this driver ever touches in each aperture, rather than exact-matching a size
 * from documentation.
 *
 * This is deliberately a coverage test, not an equality test. The real
 * hardware BAR sizes were measured on a live J414s by write-all-ones/read-back
 * as BAR0 = 64 KiB and BAR2 = 16 MiB, which CONTRADICTS
 * drivers/AppleBcmWifi/README.md:83's claim of a 32 KiB BAR0 -- that
 * figure came from brcmfmac's BRCMF_PCIE_REG_MAP_SIZE (how much of BAR0
 * mainline chooses to map), not from the BAR itself. Any classifier that
 * hard-matched a documented size would reject the real device, so this asks
 * only the question that matters.
 *
 * Highest offsets touched:
 *   BAR0: the OTP window (APPLE_BCM_BT_4388_OTP_OFFSET + APPLE_BCM_BT_OTP_SIZE)
 *         and the sleep/doorbell/host-window registers up to 0x598+4.
 *   BAR2: Bar2Offset + APPLE_BCM_BT_BAR2_RTI_WINDOW_SIZE + 4, which on BCM4388
 *         is 0x200000 + 0x20049c + 4 -- see the two-part BAR2 addressing note
 *         in AppleBcmBluetooth.h.
 *
 * Returns 1 when both apertures are large enough, 0 otherwise.
 */
int AppleBcmBtValidateBarCoverage(uint32_t Bar0Length, uint32_t Bar2Length,
                                  uint32_t Bar2Offset);

/* ------------------------------------------------------------------ *
 * THE SINGLE CHOKE POINT FOR EVERY MMIO ACCESS THIS DRIVER ISSUES.
 *
 * On this platform an MMIO access to an address the PCIe fabric does not
 * decode is completed as an Unsupported Request and arrives at the CPU as a
 * SYNCHRONOUS EXTERNAL ABORT (ESR EC=0x24, DFSC 0b010000). m1n1's hypervisor
 * traps it and the ENTIRE GUEST STOPS -- it is not a driver error that can be
 * reported, it costs a physical power cycle. Three separate instances of this
 * have already been measured on J414s, all of them accesses whose offset was
 * never compared against the length the PCI bus driver actually assigned.
 *
 * So every access must be PLANNED before it is ISSUED. These two functions are
 * pure arithmetic so the planning can be tested on the host, where an
 * out-of-aperture plan costs nothing.
 *
 * AppleBcmBtValidateBarCoverage above is the up-front, whole-driver gate ("is
 * this aperture big enough for anything I will ever touch?"). It is necessary
 * but NOT sufficient: it is a hand-maintained high-water mark that silently
 * stops covering a new access the day someone adds one. These are the
 * per-access check that cannot drift, because the access itself goes through
 * them.
 * ------------------------------------------------------------------ */

/*
 * TRUE when [Offset, Offset+AccessLength) lies wholly inside a mapping of
 * MappedLength bytes.
 *
 * Written as `Offset <= MappedLength - AccessLength` rather than
 * `Offset + AccessLength <= MappedLength` because the latter wraps: an
 * Offset near UINT32_MAX would pass and then be issued. A zero AccessLength
 * is refused rather than treated as trivially safe, so a caller that computed
 * a length of zero finds out here instead of silently doing nothing.
 */
int AppleBcmBtPlanBarAccess(uint32_t MappedLength, uint32_t Offset,
                            uint32_t AccessLength);

/*
 * The same check for BAR2, where the address is the TWO-PART SUM described at
 * length in AppleBcmBluetooth.h: Bar2Offset (the per-variant part, 0x200000 on
 * BCM4388) plus the register constant (which already embeds its own 0x200000).
 *
 * Doing the sum here, in 64-bit, is the point: at every call site the driver
 * now names only the register, so the sum cannot be written twice, forgotten
 * once, or overflow unnoticed. Writes *EffectiveOffset only on success.
 *
 * Returns 0 -- refusing -- if the sum does not fit in 32 bits or falls outside
 * the mapping.
 */
int AppleBcmBtPlanBar2Access(uint32_t MappedLength, uint32_t Bar2Offset,
                             uint32_t RegisterOffset, uint32_t AccessLength,
                             uint32_t *EffectiveOffset);

/* ------------------------------------------------------------------ *
 * Per-variant constants, enumerated from the PCI device id rather than
 * assumed.
 *
 * WHY: every BCM4388 constant in this driver -- the OTP offset 0x415c, the
 * BAR2 offset 0x200000, the chip id 0x4388 used by the BD_ADDR placeholder
 * test -- was applied unconditionally, while the INF binds PCI\VEN_14E4&DEV_5F71
 * (BCM4387) to the same physical install section. hci_bcm4377.c's variant
 * table (bcm4377_hw_variants) gives BCM4387 `.otp_offset = 0x413c` and NO
 * `.bar2_offset` at all, so on a 4387 this driver would have read the OTP from
 * the wrong 224 bytes and then addressed BAR2 4 MiB higher than the registers
 * actually live -- the exact shape of the defect that has frozen this machine
 * three times.
 *
 * Every supported variant (BCM4378, BCM4387, BCM4388) therefore carries its
 * own verified windows, OTP/BAR2 offsets, subsystem-control errata, manifest
 * PCI ID, and calibration selector. Unknown IDs fail closed with NULL.
 * ------------------------------------------------------------------ */
enum APPLE_BCM_BT_CALIBRATION_MODE {
    /* BCM4388 always sends the beamforming calibration blob. */
    AppleBcmBtCalAlwaysBf = 0,
    /* BCM4378 sends beamforming calibration on b1/b3, else regular. */
    AppleBcmBtCalB1B3 = 1,
    /* BCM4387 sends beamforming calibration on c2, else regular. */
    AppleBcmBtCalC2 = 2,
};

/*
 * Per-chip variant constants from hci_bcm4377.c's bcm4377_hw_variants[] and
 * bcm4377_devid_table[] (BCM4378 0x5f69, BCM4387 0x5f71, BCM4388 0x5f72).
 * Unknown device IDs fail closed with NULL from AppleBcmBtGetVariant().
 */
typedef struct _APPLE_BCM_BT_VARIANT {
    uint16_t PciDeviceId;         /* PCI device id, from bcm4377_devid_table */
    uint16_t ChipId;              /* bcm4377_hw.id -- NOT the PCI device id */
    uint32_t OtpOffset;           /* bcm4377_hw.otp_offset, offset within BAR0 */
    uint32_t Bar2Offset;          /* bcm4377_hw.bar2_offset */
    uint32_t Bar0Window1;         /* config offset 0x80 */
    uint32_t Bar0Window2;         /* config offset 0x70 */
    uint32_t Core2Window1;        /* config offset 0x74 */
    uint32_t Core2Window2;        /* config offset 0x78 */
    uint32_t Bar2Window;          /* config offset 0x84 */
    uint8_t HasCore2Window2;      /* 1 when offset 0x78 is programmed */
    uint8_t ClearSubsysCtrlBit19; /* 1 for BCM4387 subsystem-control erratum */
    uint8_t CalibrationMode;      /* APPLE_BCM_BT_CALIBRATION_MODE */
    uint8_t BrokenLeCoded;        /* 1 to strip false LE Coded PHY claim */
    uint8_t BrokenMwsTransportConfig; /* 1 to strip broken MWS claim */
    uint8_t BrokenLeExtAdvPhy;    /* 1 to mask reserved ext-adv PHY bits */
    const char *ManifestPciId;    /* expected pci.bluetooth manifest string */
} APPLE_BCM_BT_VARIANT;

/* Returns NULL for any device id this driver has no verified constants for. */
const APPLE_BCM_BT_VARIANT *AppleBcmBtGetVariant(uint16_t PciDeviceId);

/*
 * Returns default DartBypass DART target parameters for variants that run with
 * DartBypass=1 on T8103 (BCM4378, SID 1 on T8020 dart-apcie0 so BT fn1 never
 * collides with Wi-Fi fn0 on SID 0) and T6000 (BCM4387, SID 1 with 42-bit
 * T6000 PTEs). Returns 0 for BCM4388 (uses AppleDart.sys) or NULL.
 */
int AppleBcmBtVariantGetBypassDefaults(const APPLE_BCM_BT_VARIANT *Variant,
                                       uint64_t *DartBaseOut,
                                       uint32_t *SidOut,
                                       uint32_t *PteFormatOut);

/* Per-variant BAR0/BAR2 coverage check using Variant->OtpOffset and
 * Variant->Bar2Offset. Returns 1 when both apertures are large enough. */
int AppleBcmBtVariantValidateBarCoverage(const APPLE_BCM_BT_VARIANT *Variant,
                                         uint32_t Bar0Length,
                                         uint32_t Bar2Length);

/* Extracts the device id from a raw read of configuration dword 0x00
 * (vendor in the low half, device in the high half). */
uint16_t AppleBcmBtDeviceIdFromConfigDword(uint32_t IdentityDword);

/*
 * Derives the chip stepping letter from a ChipCommon "chipid" register value,
 * using brcmfmac's field layout: chip id in bits[15:0], revision in
 * bits[19:16] (CID_ID_MASK / CID_REV_MASK, CID_REV_SHIFT == 16). The
 * revision-to-letter threshold (rev <= 3 => 'B', rev >= 4 => 'C') is this
 * project's, from drivers/AppleBcmWifi/README.md.
 *
 * A live J414s reads chipid == 0x10044388: chip 0x4388, revision 4, therefore
 * BCM4388 **C0**. Returns 1 and writes 'B' or 'C' if the chip field is 0x4388,
 * 0 otherwise.
 */
int AppleBcmBtSteppingFromChipId(uint32_t ChipCommonId, char *SteppingLetter);

/*
 * Cross-checks an OTP-reported stepping token (e.g. "c0", "b0") against a
 * stepping letter established independently from silicon.
 *
 * This matters because the two firmware outcomes are not equally viable: per
 * drivers/AppleBcmWifi/README.md section 2.4, the Tokara C0 package is
 * complete on this machine while B0 is missing its `.ptb` entirely. So an OTP
 * read claiming B0 on silicon that identifies as C0 is not a harmless
 * disagreement -- it would send firmware resolution down a path known to be
 * unsatisfiable. Returns 1 when they agree (case-insensitively), 0 when they
 * contradict, so the caller can fail loudly rather than trusting OTP alone.
 */
int AppleBcmBtSteppingAgreesWithSilicon(const char *OtpStepping,
                                        char SiliconLetter);

/*
 * hci_bcm4377.c's per-chip config-space vendor windows. See
 * bcm4377_hw_variants[BCM4388] and bcm4377_init_cfg(): BCM4388 always
 * writes CORE2_WINDOW1/2 (unlike BCM4377/4378) and never clears
 * subsystem-control bit 19 (unlike BCM4387 -- that is a 4387-only errata
 * workaround and must not be copied).
 */
typedef struct _APPLE_BCM_BT_CONFIG_WINDOWS {
    uint32_t Bar0Window1;    /* config offset 0x80 */
    uint32_t Bar0Window2;    /* config offset 0x70 */
    uint32_t Core2Window1;   /* config offset 0x74, always written */
    uint32_t Core2Window2;   /* config offset 0x78 */
    uint32_t Bar2Window;     /* config offset 0x84, always written */
} APPLE_BCM_BT_CONFIG_WINDOWS;

void AppleBcmBt4388GetConfigWindows(APPLE_BCM_BT_CONFIG_WINDOWS *Windows);
int AppleBcmBtVariantGetConfigWindows(const APPLE_BCM_BT_VARIANT *Variant,
                                      APPLE_BCM_BT_CONFIG_WINDOWS *Windows);

/*
 * Classify cold versus warm state from configuration space before touching a
 * BAR. Exact vendor windows make the BAR2 bootstage/RTI probe safe. A warm
 * running controller can be resumed only when this device object retained the
 * exact DART arena and converged-IPC context that firmware is still using.
 */
#define APPLE_BCM_BT_CONFIG_WINDOW_COUNT 5u
#define APPLE_BCM_BT_CONFIG_WINDOW_ALL   0x1fu /* all five dwords matched */

/* The two "firmware is up" values, restated here so the classifier is host
 * testable without ntddk.h. AppleBcmBluetooth.c pins them to the driver
 * header's APPLE_BCM_BT_BOOTSTAGE_BOOTED / _RTI_STATE_TWO. */
#define APPLE_BCM_BT_CORE_BOOTSTAGE_BOOTED 2u
#define APPLE_BCM_BT_CORE_RTI_STATE_TWO    2u

enum APPLE_BCM_BT_START_PATH {
    /* The probe has not run. A record showing this with a failure means the
     * failure is earlier than the probe, not that the device was cold. */
    AppleBcmBtStartPathNotProbed = 0,
    /* Windows not ours: a cold part. The original path, unchanged. */
    AppleBcmBtStartPathCold = 1,
    /* Windows ours, firmware and RTI still running. */
    AppleBcmBtStartPathWarmRunning = 2,
    /*
     * Windows ours but the firmware did not confirm (bootstage/RTI not at 2).
     * Half-initialised is still warm; keep it distinct for diagnostics.
     */
    AppleBcmBtStartPathWarmUnconfirmed = 3,
};

/*
 * WindowMask is one bit per matching vendor window dword, Bootstage/RtiStatus
 * are what BAR2 reported (or 0xffffffff when they were not read, because the
 * windows were not ours and reading them would not have been safe).
 */
uint8_t AppleBcmBtClassifyStartPath(uint32_t WindowMask, uint32_t Bootstage,
                                    uint32_t RtiStatus);
/* A stable, decoder-free name for a start path. Never NULL. */
const char *AppleBcmBtStartPathName(uint8_t Path);
/* Applies BCM4388's read-modify-write rule to the raw offset-0x88
 * subsystem-control dword: set bit 16, leave bit 19 untouched. */
uint32_t AppleBcmBt4388ApplySubsystemControl(uint32_t CurrentValue);
/* Applies Variant's read-modify-write rule to offset 0x88: sets bit 16 for
 * every variant and clears bit 19 only when Variant->ClearSubsysCtrlBit19. */
uint32_t AppleBcmBtVariantApplySubsystemControl(
    const APPLE_BCM_BT_VARIANT *Variant, uint32_t CurrentValue);
/* Returns 1 when Variant should push the beamforming calibration blob for the
 * given OTP Stepping token, 0 when it should push the regular calibration blob. */
int AppleBcmBtVariantUsesBeamformingCalibration(
    const APPLE_BCM_BT_VARIANT *Variant, const char *Stepping);

/* Type-0 header fields this module reads. */
#define APPLE_BCM_BT_CFG_VENDOR_DEVICE       0x00u
#define APPLE_BCM_BT_CFG_COMMAND             0x04u

/* PCI COMMAND register bits (PCI Local Bus spec 3.0 section 6.2.2). */
#define APPLE_BCM_BT_CMD_IO_SPACE            (1u << 0)
#define APPLE_BCM_BT_CMD_MEMORY_SPACE        (1u << 1)
#define APPLE_BCM_BT_CMD_BUS_MASTER          (1u << 2)
#define APPLE_BCM_BT_CMD_INTX_DISABLE        (1u << 10)

/*
 * TRUE when a COMMAND dword permits the memory decode every BAR access in
 * this driver depends on. Takes the raw 32-bit read of offset 0x04 (COMMAND
 * in the low half, STATUS in the high half) because that is what the driver's
 * only config accessor returns.
 */
int AppleBcmBtCommandEnablesMemoryDecode(uint32_t CommandDword);

/*
 * The COMMAND dword to write when a repair is warranted: memory decode and
 * bus master on (this function DMAs), INTx disabled (it is required to run
 * message-signaled -- see AppleBcmBtPrepareHardwarePhysical), STATUS bits in
 * the high half forced to 0 so the write-1-to-clear half is a no-op.
 */
uint32_t AppleBcmBtCommandWithMemoryDecode(uint32_t CommandDword);

/*
 * TRUE when a configuration read looks like a function that is absent or
 * still held in reset. PCIe host bridges synthesise all-ones for a config
 * read that is completed as an Unsupported Request, which is what a function
 * mid-FLR returns.
 */
int AppleBcmBtConfigReadIsAllOnes(uint32_t Value);

/*
 * Ring topology table. Ring ids/doorbells/completion-ring assignments are
 * hardcoded in Broadcom's firmware (hci_bcm4377.c bcm4377_prepare_rings()
 * comment: "even though many of these settings appear to be configurable
 * ... most of these are actually hardcoded"), so these tables exist to give
 * the Windows glue one reviewed, testable source of truth instead of
 * scattering the same constants across bring-up code.
 */
typedef struct _APPLE_BCM_BT_TRANSFER_RING_CONFIG {
    uint8_t RingId;
    uint8_t Doorbell;
    uint8_t CompletionRingId;
    uint8_t Virtual;
    uint8_t Sync;
    uint8_t D2hBuffersOnly;
    uint16_t EntryCount;
    uint16_t FooterSize;         /* in-place payload; 0 if mapped-only */
    uint16_t MappedPayloadSize;  /* 0 if entries never map external payload */
    uint32_t RingOffset;         /* offset within the shared common buffer,
                                    or 0 for virtual rings (no buffer) */
} APPLE_BCM_BT_TRANSFER_RING_CONFIG;

typedef struct _APPLE_BCM_BT_COMPLETION_RING_CONFIG {
    uint8_t RingId;
    uint16_t EntryCount;
    uint16_t FooterSize;
    uint32_t RingOffset;
} APPLE_BCM_BT_COMPLETION_RING_CONFIG;

/* Returns NULL for an unknown ring id. */
const APPLE_BCM_BT_TRANSFER_RING_CONFIG *AppleBcmBtGetTransferRingConfig(
    uint8_t RingId);
const APPLE_BCM_BT_COMPLETION_RING_CONFIG *AppleBcmBtGetCompletionRingConfig(
    uint8_t RingId);

/*
 * Builds one chunk of the beamforming calibration vendor command (opcode
 * 0xfd97, hci_bcm4378_hci_send_calibration_cmd). BCM4388 always uses the
 * beamforming blob unconditionally (hci_bcm4377.c bcm4388_send_calibration():
 * "BCM4388 always uses beamforming" -- unlike 4378/4387 this is not
 * stepping-conditional). CommandOut must be at least
 * APPLE_BCM_BT_MAX_HCI_COMMAND_SIZE bytes; ChunkLength must be <=
 * APPLE_BCM_BT_CALIBRATION_CHUNK_SIZE. Returns the total HCI command length
 * (including the 3-byte opcode/length header) or 0 on invalid input.
 */
size_t AppleBcmBtBuildCalibrationCommand(uint8_t *CommandOut,
                                         size_t CommandOutSize,
                                         const uint8_t *ChunkData,
                                         size_t ChunkLength,
                                         uint16_t BlocksLeft);

/*
 * Builds one chunk of the PTB vendor command (opcode 0xfe0d,
 * bcm4378_send_ptb_chunk -- the chunked variant used by 4378/4387/4388, not
 * the single-shot 0xfd98 4377-only command). Same buffer contract as above.
 */
size_t AppleBcmBtBuildPtbCommand(uint8_t *CommandOut, size_t CommandOutSize,
                                 const uint8_t *ChunkData, size_t ChunkLength,
                                 uint16_t BlocksLeft);

/* Number of chunks DIV_ROUND_UP(DataLength, ChunkSize), clamped to 0 if
 * ChunkSize is 0. */
size_t AppleBcmBtChunkCount(size_t DataLength, size_t ChunkSize);

/* ------------------------------------------------------------------ *
 * THE WINDOWS BLUETOOTH TRANSPORT DDI (BTHX)
 * ------------------------------------------------------------------ *
 *
 * MEASURED 2026-08-01 on the live J414s: the transport reached
 * AppleBcmBtStageTransportReady (firmware verified, DART client acquired,
 * core AND extended rings up, HCI answering) and Windows STILL had no
 * Bluetooth. `pnputil /enum-devices /problem` reported the child devnode
 *
 *   APPLEBCM\BCM4388_HCI\5&23f0ff0&0&0
 *   Driver Name: bth.inf   Problem Code: 31 (CM_PROB_FAILED_ADD)
 *   Problem Status: 0xC0000010
 *
 * 0xC0000010 is STATUS_INVALID_DEVICE_REQUEST -- the same number, from the
 * same cause, as the AppleDart defect this project already fixed once (see
 * AppleDart.inx 0.7.0.0): a request type with NO dispatch target is completed
 * by FxPkgIo *before* dispatch, with exactly that status, and the driver's own
 * handler never runs.
 *
 * WHICH REQUEST TYPE. bthxddi.h calls IOCTL_BTHX_* "kernel-level (internal)
 * IOCTLs" and this driver believed that literally: the child PDO's queue
 * registered EvtIoInternalDeviceControl and nothing else. Microsoft's own
 * reference transport -- Windows-driver-samples/bluetooth/serialhcibus, the
 * sample whose PDO carries the identical MS_BTHX_BTHMINI compatible id -- does
 * the opposite. pdo.c:750 and driver.c:260 register
 *
 *     QueueConfig.EvtIoDeviceControl = PdoIoQuDeviceControl;   (PDO)
 *     QueueConfig.EvtIoDeviceControl = FdoIoQuDeviceControl;   (FDO)
 *
 * and register NO internal handler anywhere. BthMini therefore sends the
 * whole DDI as IRP_MJ_DEVICE_CONTROL. Every IOCTL_BTHX_GET_VERSION this
 * machine has ever seen was completed by the framework with 0xC0000010 before
 * this driver was consulted, and BthMini's AddDevice failed on the reply.
 *
 * pdo.c:743-748 also states, in the sample's own words, WHEN it is sent:
 *
 *     "Cannot be power managed queue (dispatch only at D0) as BthMini issues
 *      BthX DDI to get version and capabilities before enter D0. A deadlock
 *      occurs if this is power managed."
 *
 * so the queue carrying it must have PowerManaged = WdfFalse -- which is why
 * the failure is an AddDevice failure and not a start failure.
 *
 * The five control codes are reconstructed here ARITHMETICALLY rather than
 * copied, so a host test can assert the exact 32-bit values this binary will
 * compare against. bthxddi.h builds them as
 *     CTL_CODE(FILE_DEVICE_BLUETOOTH, 0x100 + n, METHOD_NEITHER,
 *              FILE_ANY_ACCESS)
 * and wdm.h:7152 defines FILE_DEVICE_BLUETOOTH as 0x41. AppleBcmBluetooth.c
 * carries _Static_asserts tying every constant below to the real macro.
 */
#define APPLE_BCM_BT_BTHX_DEVICE_TYPE        0x41u /* FILE_DEVICE_BLUETOOTH */
#define APPLE_BCM_BT_BTHX_METHOD_NEITHER     3u
#define APPLE_BCM_BT_BTHX_ACCESS_ANY         0u    /* FILE_ANY_ACCESS */
#define APPLE_BCM_BT_BTHX_FUNCTION_BASE      0x100u

#define APPLE_BCM_BT_IOCTL_BTHX_GET_VERSION        0x00410403u
#define APPLE_BCM_BT_IOCTL_BTHX_SET_VERSION        0x00410407u
#define APPLE_BCM_BT_IOCTL_BTHX_QUERY_CAPABILITIES 0x0041040bu
#define APPLE_BCM_BT_IOCTL_BTHX_WRITE_HCI          0x0041040fu
#define APPLE_BCM_BT_IOCTL_BTHX_READ_HCI           0x00410413u

/* BTHX_DDI_VERSION_1. */
#define APPLE_BCM_BT_BTHX_DDI_VERSION_1      1u

/*
 * The five bthxddi.h buffer sizes this driver's contract depends on, restated
 * so the freestanding validator below can be host-tested without ntddk.h.
 * AppleBcmBluetooth.c static-asserts each against the real type; the record of
 * this project's repeated "the header said X, the silicon said Y" failures
 * (the source-level contract, "Verify struct offsets, not headers") is why the
 * numbers are anchored on both sides instead of trusted once.
 *
 * BTHX_HCI_READ_WRITE_CONTEXT is #pragma pack(1): ULONG DataLen, UCHAR Type,
 * UCHAR Data[1]. FIELD_OFFSET(.., Data) is therefore 5, and sizeof() is 6 --
 * the sample validates against sizeof(), this driver against the offset, which
 * is the strictly more permissive of the two and cannot reject a caller the
 * sample would accept.
 */
#define APPLE_BCM_BT_BTHX_VERSION_SIZE        4u  /* BTHX_VERSION      */
#define APPLE_BCM_BT_BTHX_CAPABILITIES_SIZE   16u /* BTHX_CAPABILITIES */
#define APPLE_BCM_BT_BTHX_PACKET_TYPE_SIZE    4u  /* BTHX_HCI_PACKET_TYPE */
#define APPLE_BCM_BT_BTHX_WRITE_RESULT_SIZE   4u  /* ULONG byte count  */
#define APPLE_BCM_BT_BTHX_CONTEXT_HEADER_SIZE 5u  /* FIELD_OFFSET(.., Data) */

/* BTHX_HCI_PACKET_TYPE. Command and ACL are writable, Event and ACL readable;
 * there is deliberately no "any" value. */
#define APPLE_BCM_BT_HCI_PACKET_COMMAND       0x01u
#define APPLE_BCM_BT_HCI_PACKET_ACL_DATA      0x02u
#define APPLE_BCM_BT_HCI_PACKET_EVENT         0x04u

/* Bluetooth Core packet bounds as presented through BTHX. The firmware ring
 * footers are 260 bytes, but Windows allocates exactly 2 + 255 bytes for an
 * event read, so footer capacity must never be published as a packet size. */
#define APPLE_BCM_BT_HCI_COMMAND_HEADER_SIZE  3u
#define APPLE_BCM_BT_HCI_EVENT_HEADER_SIZE    2u
#define APPLE_BCM_BT_HCI_MAX_PARAMETERS       255u
/*
 * The two inbound HCI event codes the Add-a-device modal alone produces: it is
 * the only Windows surface that runs classic inquiry (0x2f once
 * Write_Inquiry_Mode has selected extended results) and LE scanning (0x3e, the
 * LE Meta event that carries every advertising report) at the same time.
 * Counted by name so a record can say whether that traffic ever reached the
 * Bluetooth stack.
 */
#define APPLE_BCM_BT_HCI_EVENT_EXTENDED_INQUIRY_RESULT 0x2fu
#define APPLE_BCM_BT_HCI_EVENT_LE_META                 0x3eu
/*
 * LE Meta subevent 0x0d, LE Extended Advertising Report
 * (include/net/bluetooth/hci.h:3000). Its per-report fixed part is 24 bytes --
 * struct hci_ev_le_ext_adv_info at hci.h:3001-3015 -- followed by Data_Length
 * payload bytes, with Primary_PHY at byte 9 and Secondary_PHY at byte 10.
 *
 * Bits 5-7 of both PHY bytes are RESERVED by the core specification. The
 * BCM4388 sets them anyway (hci_bcm4377.c:502-505, :2521), which upstream
 * discards through HCI_QUIRK_FIXUP_LE_EXT_ADV_REPORT_PHY at
 * net/bluetooth/hci_event.c:6524-6528.
 */
#define APPLE_BCM_BT_HCI_LE_EXT_ADV_REPORT             0x0du
#define APPLE_BCM_BT_LE_EXT_ADV_REPORT_FIXED           24u
#define APPLE_BCM_BT_LE_PHY_MASK                       0x1fu

/*
 * Discards the reserved Primary/Secondary_PHY bits the BCM4388 abuses, in
 * place, on a caller-owned COPY of an inbound HCI event. Returns the number of
 * reports actually modified and, through ReportsSeen, the number walked -- so
 * "the erratum is real on this part" and "it never fires" stay distinguishable
 * in the record. A frame that is not an LE Extended Advertising Report, or is
 * malformed, is left untouched and reports 0.
 */
uint32_t AppleBcmBtFixupLeExtAdvReportPhy(uint8_t *Data, size_t Length,
                                          uint32_t *ReportsSeen);

/*
 * THE OTHER TWO QUIRKS IN THE REFERENCE'S BCM4388 ENTRY. hci_bcm4377.c's
 * BCM4388 table sets THREE host-behavior quirks (:2520-2522):
 *
 *     .broken_mws_transport_config = true,
 *     .broken_le_coded = true,
 *     .broken_le_ext_adv_report_phy = true,
 *
 * 0.21.0.0 ported only the third (the fixup above). These two are the same
 * shape of defect -- the chip CLAIMS a capability whose implementation is
 * broken -- and Linux handles both by making the host IGNORE the claim, not by
 * touching the wire. Windows has no quirk mechanism, so the only equivalent is
 * to remove the claim from the one place BthPort learns it: the Command
 * Complete that carries it. Both helpers below operate on a caller-owned COPY
 * of the frame (never the DART arena), match the answering opcode explicitly
 * so no other Command Complete is touched, and are counted seen/stripped so
 * the record can distinguish "the reply never passed" from "the chip does not
 * claim it".
 *
 * Command Complete framing, from the event code (the same base every other
 * validator here indexes): [0]=0x0e, [1]=param_len, [2]=Num_HCI_Command_
 * Packets, [3..4]=opcode LE16, [5]=status, [6..]=return parameters.
 */
/*
 * LE Coded PHY: the BCM4388 falsely claims it in LE_Read_Local_Supported_
 * Features (opcode 0x2003), whose reply carries LE_Features[0..7] at [6..13];
 * spec bit 11 (LE Coded PHY) is byte 1 bit 0x08 -- exactly the bit Linux tests
 * as `le_features[1] & HCI_LE_PHY_CODED` (hci_core.h:1984-1986, hci.h:643).
 * HCI_QUIRK_BROKEN_LE_CODED (raised for this part at hci_bcm4377.c:2395-2396,
 * documented at hci.h:333-341 -- "erroneously claim to support it but it
 * causes problems with extended scanning") makes le_coded_capable() false, so
 * upstream never adds Coded to the default PHYs (hci_sync.c:4931-4936) and
 * never includes LE_SCAN_PHY_CODED in extended-scan parameters
 * (hci_sync.c:2996-3001). Clearing the feature bit before BthPort reads it
 * produces the identical host behavior.
 */
#define APPLE_BCM_BT_HCI_OP_LE_READ_LOCAL_FEATURES     0x2003u
#define APPLE_BCM_BT_LE_FEATURES_OFFSET                6u  /* after status   */
#define APPLE_BCM_BT_LE_FEATURE_CODED_PHY_BYTE         1u  /* spec bit 11    */
#define APPLE_BCM_BT_LE_FEATURE_CODED_PHY_MASK         0x08u
/*
 * MWS transport config: mws_transport_config_capable() is `(commands[30] &
 * 0x08) && !quirk` (hci_core.h:2080), gating HCI_OP_GET_MWS_TRANSPORT_CONFIG
 * during init (hci_sync.c:4810-4817). The claim reaches the host in
 * Read_Local_Supported_Commands (opcode 0x1002): 64 octets at [6..69], octet
 * 30 at [36], bit 0x08.
 */
#define APPLE_BCM_BT_HCI_OP_READ_LOCAL_COMMANDS        0x1002u
#define APPLE_BCM_BT_SUPPORTED_COMMANDS_OCTETS         64u
#define APPLE_BCM_BT_SUPPORTED_COMMANDS_MWS_OCTET      30u
#define APPLE_BCM_BT_SUPPORTED_COMMANDS_MWS_MASK       0x08u

/*
 * Each returns nonzero when it actually CLEARED the claim, and reports through
 * RepliesSeen (0 or 1) whether the frame was a successful Command Complete for
 * its opcode at all. A frame for any other opcode, a failed reply, or a
 * truncated one is left byte-for-byte untouched and reports 0 seen.
 */
int AppleBcmBtMaskLeCodedPhyClaim(uint8_t *Data, size_t Length,
                                  uint32_t *RepliesSeen);
int AppleBcmBtMaskMwsTransportConfigClaim(uint8_t *Data, size_t Length,
                                          uint32_t *RepliesSeen);

/*
 * THE FOUR LE SCAN CONTROL COMMANDS, NAMED SO THE RECORD CAN SAY WHETHER THE
 * ADD-A-DEVICE MODAL EVER TRIED TO SCAN AND IN WHICH DIALECT (0.24.0.0).
 *
 * The 0.22.0.0 record proved a paradox: the modal fails while the transport is
 * flawless (commands written == completed, zero timeouts/drops/malformed) and
 * LeExtAdvReports stays 0 for the whole session. Reports are only produced by
 * extended scanning, so either BthPort never STARTED a scan when the modal was
 * clicked -- which moves the fault above this driver -- or it started one and
 * something about the exchange was wrong in a way no existing counter can see.
 * The throttled persist could not separate those histories per click. These
 * opcodes, counted individually and traced through the host-opcode ring,
 * separate them in ONE capture.
 *
 * Linux gates the choice of dialect at hci_core.h:2013-2015 (use_ext_scan:
 * Supported_Commands octet 37 bits 0x20 AND 0x40) and issues either
 * HCI_OP_LE_SET_EXT_SCAN_PARAMS/ENABLE (hci_sync.c:3018) or the legacy pair
 * (hci_sync.c:3013-3037). Windows' equivalent selection has no public source,
 * which is exactly why it has to be measured.
 */
#define APPLE_BCM_BT_HCI_OP_LE_SET_SCAN_PARAM          0x200bu
#define APPLE_BCM_BT_HCI_OP_LE_SET_SCAN_ENABLE         0x200cu
#define APPLE_BCM_BT_HCI_OP_LE_SET_EXT_SCAN_PARAMS     0x2041u
#define APPLE_BCM_BT_HCI_OP_LE_SET_EXT_SCAN_ENABLE     0x2042u

/* Mirrored value-for-value by the offline reader; 0 deliberately means "not a
 * scan command" so a zeroed field can never impersonate one. */
enum APPLE_BCM_BT_LE_SCAN_OPCODE {
    AppleBcmBtLeScanOpcodeNone = 0,
    AppleBcmBtLeScanOpcodeExtParams = 1,   /* 0x2041 */
    AppleBcmBtLeScanOpcodeExtEnable = 2,   /* 0x2042 */
    AppleBcmBtLeScanOpcodeLegacyParams = 3,/* 0x200b */
    AppleBcmBtLeScanOpcodeLegacyEnable = 4,/* 0x200c */
};

int AppleBcmBtClassifyLeScanOpcode(uint16_t Opcode);

/*
 * Parse a Command Complete (0x0e) or Command Status (0x0f) for BOTH the
 * answered opcode and the status byte. AppleBcmBtHciEventCompletedOpcode
 * deliberately reports only the opcode; the status is what decides whether the
 * chip ACCEPTED a scan command -- a completion counter alone cannot tell
 * "completed" from "refused with Unsupported Feature (0x11) / Invalid
 * Parameters (0x12)", and that distinction is the whole difference between
 * "the modal's scan ran" and "the chip refused the modal's scan".
 * Returns nonzero only when both fields were present and parsed.
 */
int AppleBcmBtHciCommandCompleteStatus(const uint8_t *Event, size_t Length,
                                       uint16_t *Opcode, uint8_t *Status);

/*
 * THE HOST-COMMAND LATENCY HISTOGRAM: eight log2 buckets in milliseconds.
 *
 *   0: <1   1: 1-2   2: 2-4   3: 4-8
 *   4: 8-16 5: 16-32 6: 32-64 7: >=64
 *
 * The ladder is chosen so that the 32 ms poll interval falls exactly on the
 * bucket 5/6 boundary. With MSI undelivered the completion ring is drained by
 * the periodic timer and by BthMini's own read pump, so a command's reply is
 * expected to land uniformly inside one poll interval: a healthy distribution
 * is concentrated in buckets 0-5 and EMPTY in 6-7. Weight in 6-7 means replies
 * are taking longer than a whole poll period, which is the only shape that
 * supports a latency explanation for a UI that gives up.
 *
 * A histogram rather than a maximum because a single outlier and a sustained
 * mean demand opposite responses, and MaxCommandLatencyUs could not tell them
 * apart -- which is exactly how a 329 ms figure that belonged to firmware
 * download was read on 2026-08-05 as if it described the Bluetooth stack.
 */
#define APPLE_BCM_BT_LATENCY_BUCKETS 8u
uint8_t AppleBcmBtLatencyBucket(uint32_t Microseconds);
#define APPLE_BCM_BT_HCI_MAX_COMMAND_TRANSFER \
    (APPLE_BCM_BT_HCI_COMMAND_HEADER_SIZE + APPLE_BCM_BT_HCI_MAX_PARAMETERS)
#define APPLE_BCM_BT_HCI_MAX_EVENT_TRANSFER \
    (APPLE_BCM_BT_HCI_EVENT_HEADER_SIZE + APPLE_BCM_BT_HCI_MAX_PARAMETERS)

/*
 * Which DDI request arrived. MIRRORED value-for-value as
 * APPLE_BCM_BT_TELEMETRY_BTHX_REQUEST in AppleBcmBluetoothTelemetry.h (which
 * is what the offline layout generator parses for enumerator names, and it
 * reads only that one header); the host test asserts the two agree, so a
 * divergence is a test failure rather than a mislabelled record.
 */
enum APPLE_BCM_BT_BTHX_REQUEST {
    AppleBcmBtBthxRequestUnknown = 0,
    AppleBcmBtBthxRequestGetVersion = 1,
    AppleBcmBtBthxRequestSetVersion = 2,
    AppleBcmBtBthxRequestQueryCapabilities = 3,
    AppleBcmBtBthxRequestWriteHci = 4,
    AppleBcmBtBthxRequestReadHci = 5,
};

/*
 * ------------------------------------------------------------------
 * THE INBOX STACK'S OWN ACCEPTANCE TEST FOR BTHX_CAPABILITIES
 * ------------------------------------------------------------------
 *
 * These are not preferences and they are not inferred from a sample. They are
 * read out of the binary that rejects us.
 *
 * bthmini.sys 10.0.26100.8972 (x64; sha256
 * 8912b4c3f6fd1a2192a6bca492c6c6d8ac0357d932e103547f684c208e674505, the same
 * source as the ARM64 image on the target), function
 * `Fdo::EvtDevicePrepareHardware` at RVA 0xe0a0, issues
 * IOCTL_BTHX_QUERY_CAPABILITIES (0x0041040b) into a 16-byte BTHX_CAPABILITIES
 * and then executes exactly this, in this order:
 *
 *     14000e29b  mov  rdx, [rdi+0x18]     ; rdx+8 == &Caps
 *     14000e29f  mov  r9d, [rdx+0x08]     ; Caps.MaxAclTransferInSize
 *     14000e2a3  cmp  r9d, 0x103          ; 259
 *     14000e2aa  jb   fail
 *     14000e2b0  cmp  dword [rdx+0x0c], 2 ; Caps.ScoSupport == ScoSupportHCIBypass
 *     14000e2b4  jne  fail
 *     14000e2ba  cmp  [rdx+0x10], esi     ; Caps.MaxScoChannels == 1 (esi := 1 @0xe0ce)
 *     14000e2bd  jne  fail
 *     ...
 *     14000e3fb  mov  eax, 0xC0000182     ; STATUS_DEVICE_CONFIGURATION_ERROR
 *
 * 0xc0000182 appears at exactly one instruction in the whole image, so there
 * is no second producer of that status: a Bluetooth radio devnode showing
 * CM_PROB_FAILED_START with problem status 0xC0000182 failed THIS test and
 * nothing else. The three checks gate the creation of bthmini's ReceiveQueue
 * and TransmitQueue, which are the only emitters of IOCTL_BTHX_READ_HCI
 * (0x00410413) and IOCTL_BTHX_WRITE_HCI (0x0041040f) -- which is why a
 * transport that fails the gate sees precisely three requests and no HCI, and
 * why "the two IOCTLs we never answered" can never be the cause.
 *
 * MaxScoChannels == 1 and ScoSupport == HCIBypass are demanded and then never
 * honoured: bthmini's BthMini_ScoAddChannel / ScoRemoveChannel /
 * ScoControlChannel / ScoValidateChannel (RVAs 0x10d0/0x11b0/0x1140/0x1220)
 * are four-instruction stubs that trace and return STATUS_NOT_IMPLEMENTED
 * (0xc000000d). Declaring bypass therefore creates no obligation on this
 * transport whatsoever -- it is a password, not a promise. Microsoft's own
 * reference transport declares the same pair and calls it "Only option"
 * (Windows-driver-samples/bluetooth/serialhcibus, Fdo.c:481-482).
 */
#define APPLE_BCM_BT_BTHMINI_MIN_ACL_TRANSFER_IN 259u /* cmp 0x103 / jb   */
#define APPLE_BCM_BT_BTHMINI_SCO_SUPPORT         2u   /* ScoSupportHCIBypass */
#define APPLE_BCM_BT_BTHMINI_MAX_SCO_CHANNELS    1u

/*
 * Which of bthmini's three predicates a candidate BTHX_CAPABILITIES fails, in
 * bthmini's own evaluation order. Mirrored value-for-value as
 * APPLE_BCM_BT_TELEMETRY_CAPS_GATE in AppleBcmBluetoothTelemetry.h.
 */
enum APPLE_BCM_BT_BTHX_CAPS_GATE {
    AppleBcmBtBthxCapsGateOk = 0,
    AppleBcmBtBthxCapsGateAclTransferInTooSmall = 1,
    AppleBcmBtBthxCapsGateScoSupportNotBypass = 2,
    AppleBcmBtBthxCapsGateScoChannelsNotOne = 3,
};

/* One bit per failing predicate, so a record can report all of them at once
 * rather than only the first bthmini would have reached. */
#define APPLE_BCM_BT_BTHX_CAPS_GATE_ACL_BIT      0x01u
#define APPLE_BCM_BT_BTHX_CAPS_GATE_SCO_BIT      0x02u
#define APPLE_BCM_BT_BTHX_CAPS_GATE_CHANNELS_BIT 0x04u

/*
 * Evaluate bthmini's gate against what this driver is about to publish.
 * Returns APPLE_BCM_BT_BTHX_CAPS_GATE: the FIRST field bthmini would reject,
 * so the answer is the one the inbox stack would actually have acted on.
 */
uint8_t AppleBcmBtBthxCapabilitiesGate(uint32_t MaxAclTransferInSize,
                                       uint32_t ScoSupport,
                                       uint32_t MaxScoChannels);

/* Every failing predicate as a bitmask; 0 means bthmini accepts. */
uint8_t AppleBcmBtBthxCapabilitiesGateMask(uint32_t MaxAclTransferInSize,
                                           uint32_t ScoSupport,
                                           uint32_t MaxScoChannels);

/* A stable, decoder-free name for a gate verdict. Never NULL. */
const char *AppleBcmBtBthxCapsGateFieldName(uint8_t Field);

/*
 * ------------------------------------------------------------------
 * WHICH APERTURE, AND WHY IT WAS REFUSED
 * ------------------------------------------------------------------
 *
 * A refusal that cannot say WHAT it refused is worth very little. On
 * 2026-08-01 a cold boot took a synchronous external abort (ESR 0x92000010,
 * DFSC 0x10) at FAR 0x5c20f0408 with this driver in StartPending, and the
 * only thing this driver's record could have contributed was one boolean.
 * The abort turned out to belong to a different driver entirely -- but
 * establishing that took a disassembly, because the record could not exclude
 * us on its own evidence. It can now.
 *
 * Mirrored as APPLE_BCM_BT_TELEMETRY_BAR / _BAR_REFUSAL in
 * AppleBcmBluetoothTelemetry.h; AppleBcmBluetooth.c static-asserts the pair.
 */
enum APPLE_BCM_BT_BAR {
    AppleBcmBtBar0 = 0,
    AppleBcmBtBar2 = 1,
};

enum APPLE_BCM_BT_BAR_REFUSAL {
    AppleBcmBtBarRefusalNone = 0,
    /* The aperture was never mapped, or has already been torn down. */
    AppleBcmBtBarRefusalNotMapped = 1,
    /* The access does not fit inside the length PnP granted. */
    AppleBcmBtBarRefusalOutOfAperture = 2,
    /*
     * The access is inside the aperture and the aperture is NOT KNOWN LIVE:
     * BAR0 is a window whose decode is chosen by configuration dwords
     * 0x70/0x74/0x78/0x80/0x84, and reading it before they are programmed
     * aborts. This is the refusal the aperture-length planner cannot produce,
     * and the one that corresponds to the class of fault measured on this
     * platform in both directions -- a read above the live register file
     * aborts, and a posted write into a dead window wedges the machine until
     * a power cycle.
     */
    AppleBcmBtBarRefusalWindowNotProgrammed = 3,
};

/* A stable, decoder-free name for a refusal reason. Never NULL. */
const char *AppleBcmBtBarRefusalName(uint8_t Reason);

/* Why a request was refused. Ok is the only value that lets it proceed. */
enum APPLE_BCM_BT_BTHX_CHECK {
    AppleBcmBtBthxCheckOk = 0,
    AppleBcmBtBthxCheckUnknownCode = 1,
    AppleBcmBtBthxCheckInputTooSmall = 2,
    AppleBcmBtBthxCheckOutputTooSmall = 3,
    AppleBcmBtBthxCheckPacketTypeInvalid = 4,
    AppleBcmBtBthxCheckDataLenOverrun = 5,
    AppleBcmBtBthxCheckDataLenTooShort = 6,
};

/*
 * CTL_CODE(FILE_DEVICE_BLUETOOTH, Function, METHOD_NEITHER, FILE_ANY_ACCESS),
 * open-coded. Function is the RAW function code (0x100..0x104), not an index.
 */
uint32_t AppleBcmBtBthxControlCode(uint32_t Function);

/* APPLE_BCM_BT_BTHX_REQUEST for a control code; Unknown for anything else. */
uint8_t AppleBcmBtClassifyBthxControlCode(uint32_t ControlCode);

/*
 * The buffer contract, evaluated before a single byte is dereferenced.
 * Lengths are what the I/O manager reported, NOT what the caller's payload
 * claims.
 */
uint8_t AppleBcmBtValidateBthxRequest(uint8_t Request, size_t InputLength,
                                      size_t OutputLength);

/*
 * The second half of IOCTL_BTHX_WRITE_HCI validation: the packet type and the
 * self-declared DataLen, against the input length the I/O manager reported.
 * Written so no addition can overflow, because the operand being checked is
 * attacker-adjacent (it is the only field in the request that the transport
 * does not choose).
 */
uint8_t AppleBcmBtValidateBthxWritePayload(uint32_t PacketType,
                                           uint32_t DataLen,
                                           size_t InputLength);

/* IOCTL_BTHX_READ_HCI accepts Event or ACL data and nothing else. */
uint8_t AppleBcmBtValidateBthxReadPacketType(uint32_t PacketType);

/* Validate exact on-wire packet framing before bytes cross the BTHX boundary.
 * These accept complete HCI packets including their command/event/ACL header. */
int AppleBcmBtValidateHciCommandFrame(const uint8_t *Data, size_t Length);
int AppleBcmBtValidateHciEventFrame(const uint8_t *Data, size_t Length);
int AppleBcmBtValidateHciAclFrame(const uint8_t *Data, size_t Length);
/*
 * The publish rule for completion ring 2's HCI event branch. Nonzero only when
 * the completion names the expected transfer ring, fits that ring's footer,
 * and is a well-formed HCI event. The payload-location flag is deliberately
 * NOT an input: hci_bcm4377.c:670 consults it only for d2h_buffers_only rings,
 * of which the event ring is not one, so the payload is in the footer either
 * way and refusing on the flag would drop frames the reference delivers.
 */
int AppleBcmBtEventCompletionIsPublishable(uint8_t ExpectedTransferRing,
                                           uint8_t TransferRingId,
                                           size_t Length, size_t FooterSize,
                                           const uint8_t *Data);

/* IOCTL_BTHX_WRITE_HCI returns the number of HCI data bytes accepted, not
 * the BTHX_HCI_PACKET_TYPE value.  Information is the size of that ULONG. */
uint32_t AppleBcmBtBthxWriteBytes(uint32_t DataLen);
size_t AppleBcmBtBthxWriteInformation(void);

/*
 * THE LARGEST HCI ACL PACKET THAT CAN EXIST.
 *
 * The Bluetooth Core specification's largest ACL payload is 1021 bytes (a
 * 3-DH5 packet), and the HCI ACL header in front of it is 4 bytes. The
 * reference transport writes exactly this sum:
 *
 *     #define HCI_ACL_HEADER_SIZE      (4)
 *     #define HCI_MAX_ACL_PAYLOAD_SIZE (1021)
 *     #define MAX_HCI_ACLDATA_SIZE     (HCI_ACL_HEADER_SIZE + \
 *                                       HCI_MAX_ACL_PAYLOAD_SIZE)
 *                                                  -- serialhcibus/WDK/device.h
 *
 * 1025 is therefore a CEILING, not a preference: no legal ACL packet is
 * larger, so declaring more describes a packet the Bluetooth protocol cannot
 * produce.
 */
#define APPLE_BCM_BT_HCI_MAX_ACL_PAYLOAD 1021u
#define APPLE_BCM_BT_HCI_MAX_ACL_TRANSFER \
    (APPLE_BCM_BT_ACL_HDR_SIZE + APPLE_BCM_BT_HCI_MAX_ACL_PAYLOAD)

/*
 * The value this driver must report as BTHX_CAPABILITIES.MaxAclTransferInSize.
 *
 * TWO constraints, and the correct answer is the SMALLER of them:
 *
 *   1. It must not exceed what this transport can deliver, because BthMini
 *      sizes the output buffer of every IOCTL_BTHX_READ_HCI from this number
 *      and a larger inbound frame is completed STATUS_BUFFER_TOO_SMALL. That
 *      is APPLE_BCM_BT_ACL_MAPPED_PAYLOAD_SIZE (1028) -- a number this driver
 *      chose, not one the protocol implies.
 *
 *   2. It must not exceed APPLE_BCM_BT_HCI_MAX_ACL_TRANSFER (1025), because no
 *      legal ACL packet is bigger.
 *
 * MEASURED 2026-08-01, AND THIS IS A REGRESSION THIS DRIVER INTRODUCED. The
 * previous value was APPLE_BCM_BT_ACL_APPLICATION_DATA_SIZE (1024), which
 * violated (1) by omitting the 4-byte header. The repair overshot to 1028,
 * which satisfies (1) and violates (2) by three bytes -- and on the first boot
 * where BthMini got far enough to READ this field, the child devnode moved
 * from CM_PROB_FAILED_ADD to CM_PROB_FAILED_START with the record showing
 * GET_VERSION / SET_VERSION / QUERY_CAPABILITIES answered and NOTHING after
 * them. Capability consumption is exactly where a start stops between
 * QUERY_CAPABILITIES and the first read, so an out-of-range declaration here
 * is the leading suspect for that stop.
 *
 * Taking the minimum satisfies both constraints by construction and lands on
 * the reference transport's own number, so this can never again be a value
 * nobody bounded.
 */
uint32_t AppleBcmBtBthxMaxAclTransferInSize(void);

/*
 * The same clamp, exposed so an operator-supplied override can be range-checked
 * by the identical rule instead of a second copy of it. Requested==0 means "no
 * override"; anything outside
 * [APPLE_BCM_BT_BTHMINI_MIN_ACL_TRANSFER_IN, min(Capacity, spec ceiling)] is
 * refused and the default is returned. Never returns 0.
 *
 * THE FLOOR IS BTHMINI'S, NOT A STYLE CHOICE. It used to be "more than the
 * 4-byte ACL header", which would have let an operator type 8 into
 * BthxMaxAclTransferInSize and reproduce the exact 0xC0000182 this driver was
 * changed to eliminate, with the record blaming the operator's own override.
 * The override mechanism exists to make a hypothesis testable; it must not be
 * able to manufacture a known-fatal declaration.
 */
uint32_t AppleBcmBtBthxClampAclTransferInSize(uint32_t Requested,
                                              uint32_t Capacity);

/* Bytes to report as Information when completing an IOCTL_BTHX_READ_HCI that
 * carries FrameLength bytes of HCI data. */
size_t AppleBcmBtBthxReadInformation(size_t FrameLength);

/*
 * ------------------------------------------------------------------
 * NAMING THE COMMAND THAT WAS NEVER ANSWERED
 * ------------------------------------------------------------------
 *
 * MEASURED 2026-08-01: with the radio finally live, BthMini logged
 * "A command sent to the adapter has timed out. The adapter did not respond."
 * (System log, provider BthMini, Event ID 3) and tore the stack down mid-pair.
 * Inquiry results were arriving, so the transport was carrying traffic in both
 * directions; ONE reply went missing. The record could count requests but
 * could not say which command was outstanding when the stack gave up, and
 * "some HCI command" is not an actionable fact.
 *
 * These two extractions are pure Bluetooth Core protocol -- HCI command
 * packets and the two events that answer them -- so they are freestanding and
 * host-tested rather than open-coded at the three sites that need them.
 *
 *   HCI command packet   : opcode (LE16), parameter length (u8), parameters
 *   Command Complete 0x0e: code, plen, num_allowed, opcode (LE16), status...
 *   Command Status   0x0f: code, plen, status, num_allowed, opcode (LE16)
 *
 * The opcode's position DIFFERS between the two events (offset 3 vs offset 4),
 * which is exactly the kind of detail that is wrong in half the reimplementa-
 * tions of it; both are asserted by the host tests against real captures.
 */
#define APPLE_BCM_BT_HCI_EVT_COMMAND_COMPLETE 0x0eu
#define APPLE_BCM_BT_HCI_EVT_COMMAND_STATUS   0x0fu

/* Nonzero and *Opcode set when Length describes a whole HCI command header. */
int AppleBcmBtHciCommandOpcode(const uint8_t *Command, size_t Length,
                               uint16_t *Opcode);

/*
 * Nonzero and *Opcode set when the event is a Command Complete or Command
 * Status LONG ENOUGH to carry the opcode it answers. An event that is one of
 * the two codes but too short returns 0: a truncated reply names no command,
 * and guessing one would put a fabricated opcode in the record.
 */
/*
 * MAY THIS COMMAND COMPLETE / COMMAND STATUS SATISFY THE OUTSTANDING COMMAND?
 *
 * Before 0.16.0.0 the drain consumed the FIRST 0x0e/0x0f it saw while a
 * command was pending, whatever opcode it carried, and handed those bytes back
 * as that command's reply. Two things make that wrong rather than merely
 * sloppy:
 *
 *   - a Command Complete for opcode 0x0000 is not a reply at all. It is the
 *     controller re-granting command credit (Core spec, "Command Complete"
 *     with Command_Opcode 0x0000), and it belongs to the host stack. Consuming
 *     one satisfies the pending command with a packet that contains no return
 *     parameters, so the caller reads a success it never got.
 *
 *   - any genuinely unrelated reply -- the controller answering an earlier
 *     command late, or a vendor event that happens to use 0x0e -- would be
 *     both consumed (so the real reply is then unmatched) and REMOVED from the
 *     stream the host stack is parsing.
 *
 * Pending is the unbiased opcode of the command actually on the ring; 0 means
 * nothing is outstanding, and then nothing may be consumed.
 */
int AppleBcmBtHciReplyMatchesPending(uint16_t ReplyOpcode,
                                     uint16_t PendingOpcode);

/*
 * The periodic completion-ring poll interval, in milliseconds.
 *
 * 0 disables the timer, which restores the pre-0.16.0.0 behaviour exactly (the
 * rings are then drained only by the MSI DPC and by a synchronous command's
 * own poll slice) and exists so the fix can be A/B'd offline from the hive
 * without a rebuild. The ceiling is the HCI command timeout: a poll slower
 * than that could not deliver a reply before the driver itself gave up, so
 * accepting such a value would be accepting a knob that cannot work.
 */
/*
 * THE DEFAULTS ARE 32 / 512, AND THE FLOOR IS 8. 0.16.0.0 SHIPPED 1 AND THAT
 * WAS A GUEST-WIDE REGRESSION.
 *
 * A periodic KTIMER whose period is below the system clock interval fires on
 * every clock tick -- so "1 ms" is between ~64 Hz and 1000 Hz depending on
 * what else in the guest has raised the timer resolution, and it defeats
 * tickless idle either way. Each tick then took seven WdfSpinLock pairs and
 * five arena stores (both since removed for the idle case, but the tick rate
 * was the larger error).
 *
 * 32 ms is the FALLBACK interval, used while MSI is unproven. It is well
 * inside every HCI timeout that matters -- the shortest thing the Bluetooth
 * stack times is a command at ~1 s -- so it buys the entire benefit the 1 ms
 * tick was reaching for, at 1/30th of the wakeups.
 *
 * 512 ms is the IDLE interval the timer demotes to once an interrupt has
 * actually been observed. At that point the DPC is doing the work and this is
 * only a missed-interrupt safety net.
 *
 * The floor exists so that a future operator override -- or a future edit --
 * cannot re-create the 1 ms tick without deliberately removing this. 0 remains
 * meaningful and un-floored: it disables the timer entirely, which is the A/B
 * control for exactly this regression.
 */
#define APPLE_BCM_BT_POLL_INTERVAL_DEFAULT_MS 32u
#define APPLE_BCM_BT_POLL_IDLE_DEFAULT_MS     512u
#define APPLE_BCM_BT_POLL_INTERVAL_MIN_MS     8u
#define APPLE_BCM_BT_POLL_INTERVAL_MAX_MS     4000u
/*
 * A connected mouse reports every 7.5-15 ms, so the 32 ms poll delivers its
 * movement in clumps. While ACL data keeps arriving the timer runs at this
 * rate instead; the quiet period ends it, so an idle radio still pays only for
 * the slow tick.
 */
#define APPLE_BCM_BT_POLL_TRAFFIC_MS          2u
#define APPLE_BCM_BT_POLL_TRAFFIC_HOLD_MS     1000u
uint32_t AppleBcmBtClampPollIntervalMs(uint32_t Requested, int Present);

/*
 * Microseconds between two performance-counter readings, saturating.
 *
 * Saturating rather than wrapping because every consumer is a "how long did
 * this take" high-water mark, and a wrapped delta reads as a SMALL number --
 * i.e. it would hide exactly the pathology the field exists to catch. A zero
 * or absent frequency yields 0, never a division fault.
 */
uint32_t AppleBcmBtQpcDeltaMicroseconds(uint64_t Start, uint64_t End,
                                        uint64_t Frequency);

int AppleBcmBtHciEventCompletedOpcode(const uint8_t *Event, size_t Length,
                                      uint16_t *Opcode);

#endif
