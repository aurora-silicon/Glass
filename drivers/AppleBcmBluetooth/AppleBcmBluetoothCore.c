/* SPDX-License-Identifier: MIT */
#include "AppleBcmBluetoothCore.h"
#include "AppleBcmBluetoothOtp.h"

#include <string.h>

void
AppleBcmBtBuildContext(APPLE_BCM_BT_CONTEXT *Context,
                       const APPLE_BCM_BT_CONTEXT_ADDRESSES *Addresses,
                       uint16_t ControlTransferEntryCount,
                       uint16_t ControlCompletionEntryCount,
                       uint32_t ScratchSize)
{
    memset(Context, 0, sizeof(*Context));
    Context->Version = APPLE_BCM_BT_CONTEXT_VERSION;
    Context->Size = (uint16_t)sizeof(*Context);
    Context->EnabledCapabilities = APPLE_BCM_BT_CONTEXT_CAPABILITIES;
    Context->PeripheralInfoAddress = Addresses->PeripheralInfo;
    Context->CompletionRingHeadsAddress = Addresses->CompletionHeads;
    Context->TransferRingTailsAddress = Addresses->TransferTails;
    Context->CompletionRingTailsAddress = Addresses->CompletionTails;
    Context->TransferRingHeadsAddress = Addresses->TransferHeads;
    Context->CompletionRingCount = APPLE_BCM_BT_COMPLETION_RING_COUNT;
    Context->TransferRingCount = APPLE_BCM_BT_TRANSFER_RING_COUNT;
    Context->ControlCompletionRingAddress = Addresses->ControlCompletionRing;
    Context->ControlTransferRingAddress = Addresses->ControlTransferRing;
    Context->ControlTransferEntryCount = ControlTransferEntryCount;
    Context->ControlCompletionEntryCount = ControlCompletionEntryCount;
    Context->ControlCompletionDoorbell = UINT16_MAX;
    /*
     * THE CONTROL TRANSFER RING'S STRIDE, AND THE ONLY PLACE FIRMWARE CAN
     * LEARN IT.
     *
     * Every other ring's geometry is negotiated by a control message -- but
     * the control ring is the one that carries those messages, so its own
     * stride has to come from this context structure and nowhere else.
     * hci_bcm4377.c:1667-1669 sets:
     *
     *     ctx->control_xfer_ring_header_size = 0;
     *     ctx->control_xfer_ring_footer_size =
     *         control_h2d_ring.payload_size / 4;   // 0x34 / 4 == 13
     *
     * This was left at the memset's 0, which meant firmware computed a stride
     * of sizeof(entry) == 0x10 while AppleBcmBtSendControl writes entries at
     * 0x10 + 0x34 == 0x44 (AppleBcmBluetooth.c, `stride`). From entry 1
     * onwards the two disagree, so the very first control message -- "create
     * completion ring 1" -- is read from the wrong offset, is never acked, and
     * ring creation times out after RTI has already reached state 2.
     *
     * Every other field this function leaves at 0 is genuinely 0 upstream
     * (BCM4377_DOORBELL_CONTROL is 0 at hci_bcm4377.c:139, both MSI fields and
     * the three other header/footer bytes are explicitly zeroed at :1655-1666).
     * This one is not, and it is the only one.
     */
    Context->ControlTransferHeaderWords = 0;
    Context->ControlTransferFooterWords =
        (uint8_t)(APPLE_BCM_BT_CONTROL_MESSAGE_SIZE / 4u);
    Context->ScratchAddress = Addresses->Scratch;
    Context->ScratchSize = ScratchSize;
}

int
AppleBcmBtClassifySyntheticBars(const uint32_t *Lengths, size_t Count,
                                size_t *Bar0Index, size_t *Bar2Index)
{
    size_t index;
    size_t bar0 = SIZE_MAX;
    size_t bar2 = SIZE_MAX;

    if (Lengths == NULL || Bar0Index == NULL || Bar2Index == NULL || Count != 2)
        return 0;

    for (index = 0; index < Count; index++) {
        if (Lengths[index] == APPLE_BCM_BT_SYNTHETIC_BAR0_SIZE) {
            if (bar0 != SIZE_MAX)
                return 0;
            bar0 = index;
        } else if (Lengths[index] == APPLE_BCM_BT_SYNTHETIC_BAR2_SIZE) {
            if (bar2 != SIZE_MAX)
                return 0;
            bar2 = index;
        } else {
            return 0;
        }
    }

    if (bar0 == SIZE_MAX || bar2 == SIZE_MAX)
        return 0;
    *Bar0Index = bar0;
    *Bar2Index = bar2;
    return 1;
}

uint32_t
AppleBcmBtEncodeDoorbell(uint8_t Doorbell, uint16_t Value)
{
    return ((uint32_t)Value << 16) | ((uint32_t)Doorbell << 8) |
           APPLE_BCM_BT_DOORBELL_RING;
}

uint16_t
AppleBcmBtEncodeMessageId(uint8_t Generation, uint8_t Id)
{
    return (uint16_t)(((uint16_t)Generation << 8) | Id);
}

int
AppleBcmBtDecodeMessageId(uint16_t Raw, uint8_t ExpectedGeneration,
                          uint16_t EntryCount, uint8_t *Id)
{
    uint8_t generation = (uint8_t)(Raw >> 8);
    uint8_t id = (uint8_t)Raw;

    if (generation != ExpectedGeneration || id >= EntryCount)
        return 0;
    if (Id != NULL)
        *Id = id;
    return 1;
}

void
AppleBcmBtBuildTransfer(APPLE_BCM_BT_TRANSFER_ENTRY *Entry,
                        uint16_t RawMessageId, uint64_t PayloadAddress,
                        uint16_t Length, int PayloadMapped)
{
    memset(Entry, 0, sizeof(*Entry));
    Entry->Flags = PayloadMapped ? APPLE_BCM_BT_XFER_PAYLOAD_MAPPED :
                                   APPLE_BCM_BT_XFER_PAYLOAD_IN_FOOTER;
    Entry->Length = Length;
    Entry->Payload = PayloadAddress;
    Entry->MessageId = RawMessageId;
}

int
AppleBcmBtValidateCompletion(const APPLE_BCM_BT_COMPLETION_ENTRY *Completion,
                             uint16_t ExpectedRing,
                             uint8_t ExpectedGeneration,
                             uint16_t EntryCount, uint8_t *MessageId)
{
    if (Completion == NULL || Completion->RingId != ExpectedRing)
        return 0;
    return AppleBcmBtDecodeMessageId(Completion->MessageId,
                                     ExpectedGeneration, EntryCount,
                                     MessageId);
}

void
AppleBcmBtBuildCreateCompletion(APPLE_BCM_BT_CREATE_COMPLETION *Message,
                                uint16_t RingId, uint64_t RingAddress,
                                uint16_t EntryCount, uint16_t FooterBytes)
{
    memset(Message, 0, sizeof(*Message));
    Message->MessageType = APPLE_BCM_BT_CONTROL_CREATE_COMPLETION;
    Message->FooterWords = (uint8_t)(FooterBytes / 4);
    Message->RingId = RingId;
    Message->RingIdAgain = RingId;
    Message->RingAddress = RingAddress;
    Message->EntryCount = EntryCount;
    Message->Unknown = UINT32_MAX;
    Message->InterruptModerationBytes = UINT32_MAX;
}

void
AppleBcmBtBuildCreateTransfer(APPLE_BCM_BT_CREATE_TRANSFER *Message,
                              uint16_t RingId, uint64_t RingAddress,
                              uint16_t EntryCount,
                              uint16_t CompletionRingId, uint16_t Doorbell,
                              uint16_t FooterBytes, int VirtualRing,
                              int SyncRing)
{
    memset(Message, 0, sizeof(*Message));
    Message->MessageType = APPLE_BCM_BT_CONTROL_CREATE_TRANSFER;
    Message->FooterWords = (uint8_t)(FooterBytes / 4);
    Message->RingId = RingId;
    Message->RingIdAgain = RingId;
    Message->RingAddress = RingAddress;
    Message->EntryCount = EntryCount;
    Message->CompletionRingId = CompletionRingId;
    Message->Doorbell = Doorbell;
    /*
     * BOTH flags, exactly as bcm4377_create_transfer_ring composes them
     * (hci_bcm4377.c:1043-1046). SYNC was dropped here until 0.21.0.0: the
     * ring table said the two SCO rings were sync rings and the create-ring
     * message never said so, which is a divergence this driver could not see
     * because both halves lived in different files.
     */
    Message->Flags =
        (uint16_t)((VirtualRing ? APPLE_BCM_BT_TRANSFER_VIRTUAL : 0u) |
                   (SyncRing ? APPLE_BCM_BT_TRANSFER_SYNC : 0u));
}

/*
 * The two destroy messages, exactly as bcm4377_destroy_transfer_ring
 * (hci_bcm4377.c:1110-1112) and bcm4377_destroy_completion_ring (:1020-1022)
 * compose them: memset to zero, msg_type, ring_id, nothing else.
 */
void
AppleBcmBtBuildDestroyTransfer(APPLE_BCM_BT_DESTROY_RING *Message,
                               uint16_t RingId)
{
    memset(Message, 0, sizeof(*Message));
    Message->MessageType = APPLE_BCM_BT_CONTROL_DESTROY_TRANSFER;
    Message->RingId = RingId;
}

void
AppleBcmBtBuildDestroyCompletion(APPLE_BCM_BT_DESTROY_RING *Message,
                                 uint16_t RingId)
{
    memset(Message, 0, sizeof(*Message));
    Message->MessageType = APPLE_BCM_BT_CONTROL_DESTROY_COMPLETION;
    Message->RingId = RingId;
}

int
AppleBcmBtClassifyPhysicalBars(size_t Count, size_t *Bar0Index,
                               size_t *Bar2Index)
{
    if (Bar0Index == NULL || Bar2Index == NULL || Count != 2)
        return 0;
    *Bar0Index = 0;
    *Bar2Index = 1;
    return 1;
}

/*
 * Highest byte offsets this driver reads or writes in each aperture. Kept next
 * to the coverage check so the two cannot drift; the BAR2 figure is the
 * variant-relative part only, and the caller adds Bar2Offset.
 */
#define APPLE_BCM_BT_BAR0_HIGHEST_TOUCHED 0x423cu /* OTP 0x415c + 0xe0 */
#define APPLE_BCM_BT_BAR2_HIGHEST_TOUCHED 0x2004a0u /* RTI_WINDOW_SIZE + 4 */

int
AppleBcmBtValidateBarCoverage(uint32_t Bar0Length, uint32_t Bar2Length,
                              uint32_t Bar2Offset)
{
    uint64_t bar2Required =
        (uint64_t)Bar2Offset + APPLE_BCM_BT_BAR2_HIGHEST_TOUCHED;

    if (Bar0Length < APPLE_BCM_BT_BAR0_HIGHEST_TOUCHED)
        return 0;
    if ((uint64_t)Bar2Length < bar2Required)
        return 0;
    return 1;
}

int
AppleBcmBtVariantValidateBarCoverage(const APPLE_BCM_BT_VARIANT *Variant,
                                     uint32_t Bar0Length, uint32_t Bar2Length)
{
    uint64_t bar0Required;
    uint64_t bar2Required;

    if (Variant == NULL)
        return 0;
    bar0Required = (uint64_t)Variant->OtpOffset + APPLE_BCM_BT_OTP_SIZE;
    if (bar0Required < 0x59cu)
        bar0Required = 0x59cu;
    bar2Required =
        (uint64_t)Variant->Bar2Offset + APPLE_BCM_BT_BAR2_HIGHEST_TOUCHED;
    if ((uint64_t)Bar0Length < bar0Required)
        return 0;
    if ((uint64_t)Bar2Length < bar2Required)
        return 0;
    return 1;
}

int
AppleBcmBtPlanBarAccess(uint32_t MappedLength, uint32_t Offset,
                        uint32_t AccessLength)
{
    if (AccessLength == 0u)
        return 0;
    if (AccessLength > MappedLength)
        return 0;
    /* Subtraction, never addition: `Offset + AccessLength` wraps for a large
     * Offset and would let the caller issue the very access this refuses. */
    if (Offset > MappedLength - AccessLength)
        return 0;
    return 1;
}

int
AppleBcmBtPlanBar2Access(uint32_t MappedLength, uint32_t Bar2Offset,
                         uint32_t RegisterOffset, uint32_t AccessLength,
                         uint32_t *EffectiveOffset)
{
    uint64_t effective = (uint64_t)Bar2Offset + (uint64_t)RegisterOffset;

    if (effective > 0xffffffffull)
        return 0;
    if (!AppleBcmBtPlanBarAccess(MappedLength, (uint32_t)effective,
                                 AccessLength))
        return 0;
    if (EffectiveOffset != NULL)
        *EffectiveOffset = (uint32_t)effective;
    return 1;
}

/*
 * hci_bcm4377.c bcm4377_hw_variants[] and bcm4377_devid_table[] for the
 * supported Apple Silicon Broadcom Bluetooth variants (BCM4378 M1, BCM4387 M2,
 * BCM4388 M2/M3/M4). Unknown IDs still fail closed with NULL.
 */
static const APPLE_BCM_BT_VARIANT AppleBcmBtVariantTable[] = {
    {
        APPLE_BCM4378_BT_DEVICE_ID,
        /* ChipId */ 0x4378u,
        /* OtpOffset */ 0x4120u,
        /* Bar2Offset */ 0u,
        /* Bar0Window1 */ 0x18002000u,
        /* Bar0Window2 */ 0x1810a000u,
        /* Core2Window1 */ 0x18011000u,
        /* Core2Window2 */ 0x18107000u,
        /* Bar2Window */ 0x19000000u,
        /* HasCore2Window2 */ 1u,
        /* ClearSubsysCtrlBit19 */ 0u,
        /* CalibrationMode */ (uint8_t)AppleBcmBtCalB1B3,
        /* BrokenLeCoded */ 1u,
        /* BrokenMwsTransportConfig */ 1u,
        /* BrokenLeExtAdvPhy */ 0u,
        /* ManifestPciId */ "14e4:5f69",
    },
    {
        APPLE_BCM4387_BT_DEVICE_ID,
        /* ChipId */ 0x4387u,
        /* OtpOffset */ 0x413cu,
        /* Bar2Offset */ 0u,
        /* Bar0Window1 */ 0x18002000u,
        /* Bar0Window2 */ 0x18109000u,
        /* Core2Window1 */ 0x18011000u,
        /* Core2Window2 */ 0x18106000u,
        /* Bar2Window */ 0x19000000u,
        /* HasCore2Window2 */ 1u,
        /* ClearSubsysCtrlBit19 */ 1u,
        /* CalibrationMode */ (uint8_t)AppleBcmBtCalC2,
        /* BrokenLeCoded */ 1u,
        /* BrokenMwsTransportConfig */ 1u,
        /* BrokenLeExtAdvPhy */ 1u,
        /* ManifestPciId */ "14e4:5f71",
    },
    {
        APPLE_BCM4388_BT_DEVICE_ID,
        /* ChipId */ 0x4388u,
        /* OtpOffset */ 0x415cu,
        /* Bar2Offset */ 0x200000u,
        /* Bar0Window1 */ 0x18002000u,
        /* Bar0Window2 */ 0x18109000u,
        /* Core2Window1 */ 0x18011000u,
        /* Core2Window2 */ 0x18106000u,
        /* Bar2Window */ 0x19000000u,
        /* HasCore2Window2 */ 1u,
        /* ClearSubsysCtrlBit19 */ 0u,
        /* CalibrationMode */ (uint8_t)AppleBcmBtCalAlwaysBf,
        /* BrokenLeCoded */ 1u,
        /* BrokenMwsTransportConfig */ 1u,
        /* BrokenLeExtAdvPhy */ 1u,
        /* ManifestPciId */ "14e4:5f72",
    },
};

const APPLE_BCM_BT_VARIANT *
AppleBcmBtGetVariant(uint16_t PciDeviceId)
{
    size_t index;

    for (index = 0;
         index < sizeof(AppleBcmBtVariantTable) /
                     sizeof(AppleBcmBtVariantTable[0]);
         index++) {
        if (AppleBcmBtVariantTable[index].PciDeviceId == PciDeviceId)
            return &AppleBcmBtVariantTable[index];
    }
    return NULL;
}

int
AppleBcmBtVariantGetBypassDefaults(const APPLE_BCM_BT_VARIANT *Variant,
                                   uint64_t *DartBaseOut, uint32_t *SidOut,
                                   uint32_t *PteFormatOut)
{
    if (Variant == NULL || DartBaseOut == NULL || SidOut == NULL ||
        PteFormatOut == NULL)
        return 0;

    switch (Variant->ChipId) {
    case 0x4378u:
        /* T8103 (M1): dart-apcie0 at 0x681008000 (T8020 36-bit PTEs).
         * Aura maps PCI 01:00.0 (Wi-Fi) to SID 0 and 01:00.1 (BT) to SID 1. */
        *DartBaseOut = UINT64_C(0x0000000681008000);
        *SidOut = 1u;
        *PteFormatOut = 0u; /* APPLE_BCM_DART_BYPASS_PTE_T8020 */
        return 1;
    case 0x4387u:
        /* T6000/T6001 (M1 Pro/Max): dart-apcie0 at 0x581008000 (T6000 42-bit PTEs),
         * shared SID 1. */
        *DartBaseOut = UINT64_C(0x0000000581008000);
        *SidOut = 1u;
        *PteFormatOut = 1u; /* APPLE_BCM_DART_BYPASS_PTE_T6000 */
        return 1;
    default:
        return 0;
    }
}

uint16_t
AppleBcmBtDeviceIdFromConfigDword(uint32_t IdentityDword)
{
    return (uint16_t)(IdentityDword >> 16);
}

int
AppleBcmBtSteppingFromChipId(uint32_t ChipCommonId, char *SteppingLetter)
{
    uint32_t chip = ChipCommonId & 0x0000ffffu;
    uint32_t revision = (ChipCommonId & 0x000f0000u) >> 16;

    if (SteppingLetter == NULL || chip != 0x4388u)
        return 0;
    *SteppingLetter = revision >= 4u ? 'C' : 'B';
    return 1;
}

int
AppleBcmBtSteppingAgreesWithSilicon(const char *OtpStepping,
                                    char SiliconLetter)
{
    char otpLetter;
    char siliconUpper;

    if (OtpStepping == NULL || OtpStepping[0] == '\0')
        return 0;
    /* Compare only the letter; the trailing digit ("c0" vs "c") is not part of
     * the revision-class decision. */
    otpLetter = (char)(OtpStepping[0] & ~0x20);
    siliconUpper = (char)(SiliconLetter & ~0x20);
    return otpLetter == siliconUpper ? 1 : 0;
}

int
AppleBcmBtVariantGetConfigWindows(const APPLE_BCM_BT_VARIANT *Variant,
                                  APPLE_BCM_BT_CONFIG_WINDOWS *Windows)
{
    if (Variant == NULL || Windows == NULL)
        return 0;
    Windows->Bar0Window1 = Variant->Bar0Window1;
    Windows->Bar0Window2 = Variant->Bar0Window2;
    Windows->Core2Window1 = Variant->Core2Window1;
    Windows->Core2Window2 = Variant->Core2Window2;
    Windows->Bar2Window = Variant->Bar2Window;
    return 1;
}

void
AppleBcmBt4388GetConfigWindows(APPLE_BCM_BT_CONFIG_WINDOWS *Windows)
{
    const APPLE_BCM_BT_VARIANT *v =
        AppleBcmBtGetVariant(APPLE_BCM4388_BT_DEVICE_ID);

    if (Windows == NULL || v == NULL)
        return;
    (void)AppleBcmBtVariantGetConfigWindows(v, Windows);
}

uint32_t
AppleBcmBtVariantApplySubsystemControl(const APPLE_BCM_BT_VARIANT *Variant,
                                       uint32_t CurrentValue)
{
    uint32_t value = CurrentValue | (1u << 16);

    if (Variant != NULL && Variant->ClearSubsysCtrlBit19 != 0u)
        value &= ~(1u << 19);
    return value;
}

uint32_t
AppleBcmBt4388ApplySubsystemControl(uint32_t CurrentValue)
{
    return AppleBcmBtVariantApplySubsystemControl(
        AppleBcmBtGetVariant(APPLE_BCM4388_BT_DEVICE_ID), CurrentValue);
}

static int
AppleBcmBtAsciiCaseEq(const char *A, const char *B)
{
    size_t i;

    if (A == NULL || B == NULL)
        return 0;
    for (i = 0; A[i] != '\0' && B[i] != '\0'; i++) {
        char ca = A[i];
        char cb = B[i];

        if (ca >= 'A' && ca <= 'Z')
            ca = (char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z')
            cb = (char)(cb - 'A' + 'a');
        if (ca != cb)
            return 0;
    }
    return A[i] == B[i];
}

int
AppleBcmBtVariantUsesBeamformingCalibration(
    const APPLE_BCM_BT_VARIANT *Variant, const char *Stepping)
{
    if (Variant == NULL)
        return 0;
    switch (Variant->CalibrationMode) {
    case AppleBcmBtCalAlwaysBf:
        return 1;
    case AppleBcmBtCalB1B3:
        return (Stepping != NULL &&
                (AppleBcmBtAsciiCaseEq(Stepping, "b1") ||
                 AppleBcmBtAsciiCaseEq(Stepping, "b3")))
                   ? 1
                   : 0;
    case AppleBcmBtCalC2:
        return (Stepping != NULL && AppleBcmBtAsciiCaseEq(Stepping, "c2")) ? 1
                                                                           : 0;
    default:
        return 0;
    }
}

int
AppleBcmBtCommandEnablesMemoryDecode(uint32_t CommandDword)
{
    return (CommandDword & APPLE_BCM_BT_CMD_MEMORY_SPACE) != 0u ? 1 : 0;
}

uint32_t
AppleBcmBtCommandWithMemoryDecode(uint32_t CommandDword)
{
    uint32_t command = CommandDword & 0xffffu;

    command |= APPLE_BCM_BT_CMD_MEMORY_SPACE;
    command |= APPLE_BCM_BT_CMD_BUS_MASTER;
    command |= APPLE_BCM_BT_CMD_INTX_DISABLE;
    /* High half is STATUS, write-1-to-clear. Zero it so a repair of COMMAND
     * never has the side effect of clearing error status the platform may
     * still want to report. */
    return command;
}

int
AppleBcmBtConfigReadIsAllOnes(uint32_t Value)
{
    return Value == 0xffffffffu ? 1 : 0;
}

static const APPLE_BCM_BT_TRANSFER_RING_CONFIG AppleBcmBtTransferRingTable[] = {
    { AppleBcmBtControlH2D, 0 /* CONTROL */, 0 /* ack ring 0 */, 0, 0, 0,
      APPLE_BCM_BT_CONTROL_ENTRIES, (uint16_t)APPLE_BCM_BT_CONTROL_MESSAGE_SIZE,
      0, APPLE_BCM_BT_CONTROL_XFER_OFFSET },
    { AppleBcmBtHciH2D, 1 /* HCI_H2D */, 1 /* hci/acl ack */, 0, 0, 0,
      APPLE_BCM_BT_HCI_ENTRIES, (uint16_t)APPLE_BCM_BT_HCI_FOOTER_SIZE, 0,
      APPLE_BCM_BT_HCI_XFER_OFFSET },
    { AppleBcmBtHciD2H, 2 /* HCI_D2H */, 2 /* hci/acl event */, 1, 0, 0,
      APPLE_BCM_BT_HCI_ENTRIES, 0, 0, 0 },
    { AppleBcmBtScoH2D, 6 /* SCO doorbell */, 3 /* sco ack */, 0, 1, 0,
      APPLE_BCM_BT_SCO_ENTRIES, (uint16_t)APPLE_BCM_BT_SCO_FOOTER_SIZE, 0,
      APPLE_BCM_BT_SCO_XFER_OFFSET },
    { AppleBcmBtScoD2H, 6 /* SCO doorbell */, 4 /* sco event */, 1, 1, 0,
      APPLE_BCM_BT_SCO_ENTRIES, 0, 0, 0 },
    { AppleBcmBtAclH2D, 3 /* ACL_H2D */, 1 /* hci/acl ack */, 0, 0, 0,
      APPLE_BCM_BT_ACL_ENTRIES, 0,
      (uint16_t)APPLE_BCM_BT_ACL_MAPPED_PAYLOAD_SIZE,
      APPLE_BCM_BT_ACL_H2D_OFFSET },
    { AppleBcmBtAclD2H, 4 /* ACL_D2H */, 2 /* hci/acl event */, 0, 0, 1,
      APPLE_BCM_BT_ACL_ENTRIES, 0,
      (uint16_t)APPLE_BCM_BT_ACL_MAPPED_PAYLOAD_SIZE,
      APPLE_BCM_BT_ACL_D2H_OFFSET },
};

static const APPLE_BCM_BT_COMPLETION_RING_CONFIG AppleBcmBtCompletionRingTable[] = {
    { 0, APPLE_BCM_BT_CONTROL_ACK_ENTRIES, 0, APPLE_BCM_BT_CONTROL_ACK_OFFSET },
    { 1, APPLE_BCM_BT_HCI_COMPLETION_ENTRIES, 0, APPLE_BCM_BT_HCI_ACK_OFFSET },
    { 2, APPLE_BCM_BT_HCI_COMPLETION_ENTRIES,
      (uint16_t)APPLE_BCM_BT_HCI_FOOTER_SIZE, APPLE_BCM_BT_HCI_EVENT_OFFSET },
    { 3, APPLE_BCM_BT_SCO_COMPLETION_ENTRIES, 0, APPLE_BCM_BT_SCO_ACK_OFFSET },
    { 4, APPLE_BCM_BT_SCO_COMPLETION_ENTRIES,
      (uint16_t)APPLE_BCM_BT_SCO_FOOTER_SIZE, APPLE_BCM_BT_SCO_EVENT_OFFSET },
};

const APPLE_BCM_BT_TRANSFER_RING_CONFIG *
AppleBcmBtGetTransferRingConfig(uint8_t RingId)
{
    size_t index;

    for (index = 0;
         index < sizeof(AppleBcmBtTransferRingTable) /
                     sizeof(AppleBcmBtTransferRingTable[0]);
         index++) {
        if (AppleBcmBtTransferRingTable[index].RingId == RingId)
            return &AppleBcmBtTransferRingTable[index];
    }
    return NULL;
}

const APPLE_BCM_BT_COMPLETION_RING_CONFIG *
AppleBcmBtGetCompletionRingConfig(uint8_t RingId)
{
    size_t index;

    for (index = 0;
         index < sizeof(AppleBcmBtCompletionRingTable) /
                     sizeof(AppleBcmBtCompletionRingTable[0]);
         index++) {
        if (AppleBcmBtCompletionRingTable[index].RingId == RingId)
            return &AppleBcmBtCompletionRingTable[index];
    }
    return NULL;
}

size_t
AppleBcmBtChunkCount(size_t DataLength, size_t ChunkSize)
{
    if (ChunkSize == 0)
        return 0;
    return (DataLength + ChunkSize - 1) / ChunkSize;
}

static size_t
AppleBcmBtBuildVendorCommand(uint8_t *CommandOut, size_t CommandOutSize,
                             uint16_t Opcode, const uint8_t *LeadingByte,
                             uint16_t BlocksLeft, const uint8_t *ChunkData,
                             size_t ChunkLength, size_t ChunkCapacity)
{
    size_t headerSize = 3;
    size_t paramLength = (LeadingByte != NULL ? 1u : 0u) + 2u + ChunkCapacity;
    size_t offset;

    if (CommandOut == NULL || (ChunkData == NULL && ChunkLength != 0))
        return 0;
    if (ChunkLength > ChunkCapacity)
        return 0;
    if (CommandOutSize < headerSize + paramLength)
        return 0;

    CommandOut[0] = (uint8_t)Opcode;
    CommandOut[1] = (uint8_t)(Opcode >> 8);
    CommandOut[2] = (uint8_t)paramLength;
    offset = headerSize;

    if (LeadingByte != NULL)
        CommandOut[offset++] = *LeadingByte;
    CommandOut[offset++] = (uint8_t)BlocksLeft;
    CommandOut[offset++] = (uint8_t)(BlocksLeft >> 8);

    if (ChunkLength != 0)
        memcpy(&CommandOut[offset], ChunkData, ChunkLength);
    if (ChunkCapacity > ChunkLength)
        memset(&CommandOut[offset + ChunkLength], 0,
               ChunkCapacity - ChunkLength);

    return headerSize + paramLength;
}

size_t
AppleBcmBtBuildCalibrationCommand(uint8_t *CommandOut, size_t CommandOutSize,
                                  const uint8_t *ChunkData, size_t ChunkLength,
                                  uint16_t BlocksLeft)
{
    uint8_t leading = APPLE_BCM_BT_CALIBRATION_LEADING_BYTE;

    return AppleBcmBtBuildVendorCommand(
        CommandOut, CommandOutSize, (uint16_t)APPLE_BCM_BT_HCI_OP_CALIBRATION,
        &leading, BlocksLeft, ChunkData, ChunkLength,
        APPLE_BCM_BT_CALIBRATION_CHUNK_SIZE);
}

size_t
AppleBcmBtBuildPtbCommand(uint8_t *CommandOut, size_t CommandOutSize,
                          const uint8_t *ChunkData, size_t ChunkLength,
                          uint16_t BlocksLeft)
{
    return AppleBcmBtBuildVendorCommand(
        CommandOut, CommandOutSize, (uint16_t)APPLE_BCM_BT_HCI_OP_PTB, NULL,
        BlocksLeft, ChunkData, ChunkLength, APPLE_BCM_BT_PTB_CHUNK_SIZE);
}

/* ------------------------------------------------------------------ *
 * BTHX -- the Windows Bluetooth transport DDI
 * ------------------------------------------------------------------ */

uint32_t
AppleBcmBtBthxControlCode(uint32_t Function)
{
    return (APPLE_BCM_BT_BTHX_DEVICE_TYPE << 16) |
           (APPLE_BCM_BT_BTHX_ACCESS_ANY << 14) |
           ((Function & 0xfffu) << 2) | APPLE_BCM_BT_BTHX_METHOD_NEITHER;
}

uint8_t
AppleBcmBtClassifyBthxControlCode(uint32_t ControlCode)
{
    switch (ControlCode) {
    case APPLE_BCM_BT_IOCTL_BTHX_GET_VERSION:
        return AppleBcmBtBthxRequestGetVersion;
    case APPLE_BCM_BT_IOCTL_BTHX_SET_VERSION:
        return AppleBcmBtBthxRequestSetVersion;
    case APPLE_BCM_BT_IOCTL_BTHX_QUERY_CAPABILITIES:
        return AppleBcmBtBthxRequestQueryCapabilities;
    case APPLE_BCM_BT_IOCTL_BTHX_WRITE_HCI:
        return AppleBcmBtBthxRequestWriteHci;
    case APPLE_BCM_BT_IOCTL_BTHX_READ_HCI:
        return AppleBcmBtBthxRequestReadHci;
    default:
        return AppleBcmBtBthxRequestUnknown;
    }
}

uint8_t
AppleBcmBtValidateBthxRequest(uint8_t Request, size_t InputLength,
                              size_t OutputLength)
{
    switch (Request) {
    case AppleBcmBtBthxRequestGetVersion:
        return OutputLength >= APPLE_BCM_BT_BTHX_VERSION_SIZE
                   ? (uint8_t)AppleBcmBtBthxCheckOk
                   : (uint8_t)AppleBcmBtBthxCheckOutputTooSmall;
    case AppleBcmBtBthxRequestSetVersion:
        return InputLength >= APPLE_BCM_BT_BTHX_VERSION_SIZE
                   ? (uint8_t)AppleBcmBtBthxCheckOk
                   : (uint8_t)AppleBcmBtBthxCheckInputTooSmall;
    case AppleBcmBtBthxRequestQueryCapabilities:
        return OutputLength >= APPLE_BCM_BT_BTHX_CAPABILITIES_SIZE
                   ? (uint8_t)AppleBcmBtBthxCheckOk
                   : (uint8_t)AppleBcmBtBthxCheckOutputTooSmall;
    case AppleBcmBtBthxRequestWriteHci:
        if (InputLength < APPLE_BCM_BT_BTHX_CONTEXT_HEADER_SIZE)
            return AppleBcmBtBthxCheckInputTooSmall;
        return OutputLength >= APPLE_BCM_BT_BTHX_WRITE_RESULT_SIZE
                   ? (uint8_t)AppleBcmBtBthxCheckOk
                   : (uint8_t)AppleBcmBtBthxCheckOutputTooSmall;
    case AppleBcmBtBthxRequestReadHci:
        if (InputLength < APPLE_BCM_BT_BTHX_PACKET_TYPE_SIZE)
            return AppleBcmBtBthxCheckInputTooSmall;
        return OutputLength >= APPLE_BCM_BT_BTHX_CONTEXT_HEADER_SIZE
                   ? (uint8_t)AppleBcmBtBthxCheckOk
                   : (uint8_t)AppleBcmBtBthxCheckOutputTooSmall;
    default:
        return AppleBcmBtBthxCheckUnknownCode;
    }
}

uint8_t
AppleBcmBtValidateBthxWritePayload(uint32_t PacketType, uint32_t DataLen,
                                   size_t InputLength)
{
    size_t available;

    if (PacketType != APPLE_BCM_BT_HCI_PACKET_COMMAND &&
        PacketType != APPLE_BCM_BT_HCI_PACKET_ACL_DATA)
        return AppleBcmBtBthxCheckPacketTypeInvalid;
    if (InputLength < APPLE_BCM_BT_BTHX_CONTEXT_HEADER_SIZE)
        return AppleBcmBtBthxCheckInputTooSmall;
    /* Subtraction, never addition: DataLen is the one field in the request the
     * transport does not choose, and 5 + DataLen is exactly the shape that
     * wraps. */
    available = InputLength - APPLE_BCM_BT_BTHX_CONTEXT_HEADER_SIZE;
    if ((size_t)DataLen > available)
        return AppleBcmBtBthxCheckDataLenOverrun;
    /* An HCI command is opcode LE16 + parameter length; an ACL packet is
     * handle/flags LE16 + length LE16. Anything shorter cannot be parsed and
     * must not reach the ring. */
    if (PacketType == APPLE_BCM_BT_HCI_PACKET_COMMAND && DataLen < 3u)
        return AppleBcmBtBthxCheckDataLenTooShort;
    if (PacketType == APPLE_BCM_BT_HCI_PACKET_ACL_DATA &&
        DataLen < APPLE_BCM_BT_ACL_HDR_SIZE)
        return AppleBcmBtBthxCheckDataLenTooShort;
    return AppleBcmBtBthxCheckOk;
}

uint8_t
AppleBcmBtValidateBthxReadPacketType(uint32_t PacketType)
{
    if (PacketType != APPLE_BCM_BT_HCI_PACKET_EVENT &&
        PacketType != APPLE_BCM_BT_HCI_PACKET_ACL_DATA)
        return AppleBcmBtBthxCheckPacketTypeInvalid;
    return AppleBcmBtBthxCheckOk;
}

int
AppleBcmBtValidateHciCommandFrame(const uint8_t *Data, size_t Length)
{
    if (Data == NULL || Length < APPLE_BCM_BT_HCI_COMMAND_HEADER_SIZE ||
        Length > APPLE_BCM_BT_HCI_MAX_COMMAND_TRANSFER)
        return 0;
    return (size_t)Data[2] ==
                   Length - APPLE_BCM_BT_HCI_COMMAND_HEADER_SIZE
               ? 1
               : 0;
}

int
AppleBcmBtValidateHciEventFrame(const uint8_t *Data, size_t Length)
{
    if (Data == NULL || Length < APPLE_BCM_BT_HCI_EVENT_HEADER_SIZE ||
        Length > APPLE_BCM_BT_HCI_MAX_EVENT_TRANSFER)
        return 0;
    return (size_t)Data[1] == Length - APPLE_BCM_BT_HCI_EVENT_HEADER_SIZE
               ? 1
               : 0;
}

/*
 * THE BCM4388 STUFFS PRIVATE FLAGS INTO RESERVED PHY BITS OF EVERY LE EXTENDED
 * ADVERTISING REPORT, AND LINUX HAS A CORE QUIRK FOR IT.
 *
 * hci_bcm4377.c:2521 sets `.broken_le_ext_adv_report_phy = true` for BCM4388
 * (and :2507 for BCM4387). :502-505 states what it means: "this chip stuffs
 * flags inside reserved bits of Primary/Secondary_PHY inside LE Extended
 * Advertising Report events which have to be ignored". :2397-2398 turns it
 * into HCI_QUIRK_FIXUP_LE_EXT_ADV_REPORT_PHY, whose own documentation
 * (include/net/bluetooth/hci.h:352-360) says the reserved bits "are discarded
 * ... required for some Apple/Broadcom controllers which abuse these reserved
 * bits for unrelated flags", and net/bluetooth/hci_event.c:6524-6528 performs
 * the discard:
 *
 *     info->primary_phy   &= 0x1f;
 *     info->secondary_phy &= 0x1f;
 *
 * WHY THIS DRIVER HAS TO DO IT AND LINUX'S TRANSPORT DOES NOT. On Linux the
 * fix lives in the HCI core because the core has a quirk mechanism. Windows
 * has none: BthPort cannot be told a controller is out of spec, so the
 * transport is the ONLY layer that sees the raw event and can normalise it.
 *
 * WHY IT IS SAFE. Bits 5-7 of Primary_PHY and Secondary_PHY are RESERVED by
 * the Bluetooth core specification. A conforming consumer must ignore them, so
 * clearing them cannot change the meaning of a report for anything that is
 * reading it correctly -- it can only stop a consumer that is NOT ignoring
 * them from seeing values the spec does not define.
 *
 * WHY IT IS INTERESTING HERE. An LE Extended Advertising Report is produced by
 * LE extended scanning and by nothing else, and on Windows the surface that
 * starts LE extended scanning is the Settings "Add a device" modal -- the one
 * surface that fails on this machine while ordinary pairing works. This is
 * therefore a HYPOTHESIS about that failure, not a demonstration of it: the
 * erratum is proven from the reference for this exact part, but nothing here
 * establishes what BthPort does when it sees a reserved bit set. The caller
 * counts reports seen and reports actually carrying reserved bits, so the next
 * capture answers both questions from the record.
 *
 * Returns the number of reports whose PHY bytes were modified. Operates in
 * place on a caller-owned COPY of the frame; it must never be pointed at the
 * DART arena.
 */
uint32_t
AppleBcmBtFixupLeExtAdvReportPhy(uint8_t *Data, size_t Length,
                                 uint32_t *ReportsSeen)
{
    size_t offset;
    uint8_t remaining;
    uint32_t fixed = 0;

    if (ReportsSeen != NULL)
        *ReportsSeen = 0;
    /* LE Meta (0x3e) / subevent LE Extended Advertising Report (0x0d), with a
     * self-consistent parameter length and a report count. */
    if (Data == NULL || Length < 4u)
        return 0;
    if (Data[0] != APPLE_BCM_BT_HCI_EVENT_LE_META ||
        Data[2] != APPLE_BCM_BT_HCI_LE_EXT_ADV_REPORT)
        return 0;
    if ((size_t)Data[1] != Length - APPLE_BCM_BT_HCI_EVENT_HEADER_SIZE)
        return 0;

    remaining = Data[3];
    offset = 4u;
    while (remaining != 0) {
        uint8_t dataLength;

        /* The fixed part of one report is 24 bytes; struct
         * hci_ev_le_ext_adv_info, include/net/bluetooth/hci.h:3001-3015. A
         * report that does not fit ends the walk rather than reading past the
         * frame -- a truncated burst is still worth the reports that DID fit. */
        if (offset + APPLE_BCM_BT_LE_EXT_ADV_REPORT_FIXED > Length)
            break;
        dataLength = Data[offset + 23u];
        if (offset + APPLE_BCM_BT_LE_EXT_ADV_REPORT_FIXED + (size_t)dataLength >
            Length)
            break;

        if (ReportsSeen != NULL)
            (*ReportsSeen)++;
        if (((Data[offset + 9u] | Data[offset + 10u]) &
             (uint8_t)~APPLE_BCM_BT_LE_PHY_MASK) != 0) {
            Data[offset + 9u] &= APPLE_BCM_BT_LE_PHY_MASK;
            Data[offset + 10u] &= APPLE_BCM_BT_LE_PHY_MASK;
            fixed++;
        }

        offset += APPLE_BCM_BT_LE_EXT_ADV_REPORT_FIXED + (size_t)dataLength;
        remaining--;
    }
    return fixed;
}

/*
 * Common gate for the two capability-claim strips below: is this frame a
 * SUCCESSFUL Command Complete for `Opcode`, long enough to carry `ParamBytes`
 * of return parameters after the status byte, with a self-consistent embedded
 * length? Anything else must pass through byte-for-byte untouched -- the
 * opcode is matched explicitly (both bytes) so no other Command Complete can
 * ever be modified, and a failed reply (status != 0) is left alone because its
 * return parameters are not valid data to edit.
 */
static int
AppleBcmBtIsSuccessfulCommandComplete(const uint8_t *Data, size_t Length,
                                      uint16_t Opcode, size_t ParamBytes)
{
    if (Data == NULL || Length < 6u + ParamBytes)
        return 0;
    if (Data[0] != APPLE_BCM_BT_HCI_EVT_COMMAND_COMPLETE)
        return 0;
    /* The embedded parameter length must describe exactly the bytes present
     * -- the same rule every publishable event already satisfies. */
    if ((size_t)Data[1] != Length - APPLE_BCM_BT_HCI_EVENT_HEADER_SIZE)
        return 0;
    /* Opcode LE16 at [3..4], matched explicitly on both bytes. */
    if (Data[3] != (uint8_t)(Opcode & 0xffu) ||
        Data[4] != (uint8_t)(Opcode >> 8))
        return 0;
    /* Status at [5]: only a SUCCESSFUL reply carries meaningful params. */
    if (Data[5] != 0x00u)
        return 0;
    return 1;
}

/*
 * THE BCM4388 FALSELY CLAIMS LE CODED PHY, AND LINUX HAS A CORE QUIRK FOR IT.
 *
 * hci_bcm4377.c:2521 sets `.broken_le_coded = true` for BCM4388 (:2506 for
 * BCM4387, :2492 for BCM4378) and :2395-2396 raises HCI_QUIRK_BROKEN_LE_CODED,
 * documented at include/net/bluetooth/hci.h:333-341: "When this quirk is set,
 * LE Coded PHY shall not be used ... erroneously claim to support it but it
 * causes problems with extended scanning". The commit that applied it to this
 * silicon family (41e9cdea9c4a, "Bluetooth: hci_bcm4377: Mark bcm4378/bcm4387
 * as BROKEN_LE_CODED") measured the failure: "claim to support LE Coded PHY
 * but fail to pair (reliably) with BLE devices if it is enabled ... pairing
 * appears to be completely broken".
 *
 * EFFECT IN THE LINUX CORE. le_coded_capable(dev) is `(dev->le_features[1] &
 * HCI_LE_PHY_CODED) && !quirk` (hci_core.h:1984-1986, HCI_LE_PHY_CODED 0x08 at
 * hci.h:643), so the quirked host never adds Coded to the default PHYs
 * (hci_sync.c:4931-4936) and never sets LE_SCAN_PHY_CODED in
 * LE_Set_Extended_Scan_Parameters (hci_sync.c:2996-3001). The controller is
 * never asked to scan on the PHY it cannot deliver.
 *
 * WHY THE TRANSPORT DOES IT HERE. Windows has no quirk mechanism: BthPort
 * selects extended-scan PHYs from the controller's own LE feature claims, and
 * the claim travels in exactly one standard place -- the Command Complete for
 * LE_Read_Local_Supported_Features (0x2003). Clearing the bit there produces
 * the identical host behavior the reference produces. A host that never
 * intended to use Coded PHY reads a byte it would have ignored; a host that
 * did is stopped from driving the exact configuration upstream calls broken.
 *
 * WHY IT IS INTERESTING HERE. The Settings "Add a device" modal is the only
 * Windows surface that starts LE EXTENDED scanning -- the precise surface this
 * quirk exists for -- and it is the one surface still failing after 0.21.0.0
 * proved the report frames themselves arrive clean. Every working surface
 * (Control-Center pairing: classic ACL + plain HCI events) never touches Coded
 * PHY.
 *
 * Frame layout, from the event code (same base as every validator above):
 * [0]=0x0e [1]=plen [2]=num_pkts [3..4]=opcode LE [5]=status
 * [6..13]=LE_Features[0..7]; byte 1 at [7], bit 0x08 = LE Coded PHY (spec bit
 * 11). Operates in place on a caller-owned COPY; never point it at the DART
 * arena.
 */
int
AppleBcmBtMaskLeCodedPhyClaim(uint8_t *Data, size_t Length,
                              uint32_t *RepliesSeen)
{
    size_t codedByte =
        APPLE_BCM_BT_LE_FEATURES_OFFSET + APPLE_BCM_BT_LE_FEATURE_CODED_PHY_BYTE;

    if (RepliesSeen != NULL)
        *RepliesSeen = 0;
    if (!AppleBcmBtIsSuccessfulCommandComplete(
            Data, Length, APPLE_BCM_BT_HCI_OP_LE_READ_LOCAL_FEATURES,
            8u /* LE_Features */))
        return 0;
    if (RepliesSeen != NULL)
        *RepliesSeen = 1;
    if ((Data[codedByte] & APPLE_BCM_BT_LE_FEATURE_CODED_PHY_MASK) == 0)
        return 0;
    Data[codedByte] &= (uint8_t)~APPLE_BCM_BT_LE_FEATURE_CODED_PHY_MASK;
    return 1;
}

/*
 * THE BCM4388 ALSO CLAIMS A BROKEN MWS TRANSPORT CONFIG IMPLEMENTATION.
 *
 * hci_bcm4377.c:2520 sets `.broken_mws_transport_config = true` for BCM4388;
 * :2391-2392 raises HCI_QUIRK_BROKEN_MWS_TRANSPORT_CONFIG, and the core's
 * mws_transport_config_capable() -- `(dev->commands[30] & 0x08) && !quirk`
 * (hci_core.h:2080) -- then skips HCI_OP_GET_MWS_TRANSPORT_CONFIG during init
 * (hci_sync.c:4810-4817). The claim the quirk suppresses reaches the host in
 * the Command Complete for Read_Local_Supported_Commands (0x1002): octet 30
 * bit 0x08 of the 64-octet Supported_Commands mask. BthPort reads that reply
 * during its own init, so this IS a Windows-visible surface, and the analogous
 * strip is to clear the bit there. A host that never issues the MWS command is
 * unaffected; one that would have is spared a reply from an implementation the
 * vendor marks broken. Not the modal's bug -- init demonstrably survives --
 * ported for parity and counted so the record can say whether it ever fires.
 *
 * Frame layout: [0]=0x0e [1]=plen(0x44) [2]=num_pkts [3]=0x02 [4]=0x10
 * [5]=status [6..69]=Supported_Commands[0..63]; octet 30 at [36], bit 0x08.
 */
int
AppleBcmBtMaskMwsTransportConfigClaim(uint8_t *Data, size_t Length,
                                      uint32_t *RepliesSeen)
{
    size_t mwsByte = APPLE_BCM_BT_LE_FEATURES_OFFSET +
                     APPLE_BCM_BT_SUPPORTED_COMMANDS_MWS_OCTET;

    if (RepliesSeen != NULL)
        *RepliesSeen = 0;
    if (!AppleBcmBtIsSuccessfulCommandComplete(
            Data, Length, APPLE_BCM_BT_HCI_OP_READ_LOCAL_COMMANDS,
            APPLE_BCM_BT_SUPPORTED_COMMANDS_OCTETS))
        return 0;
    if (RepliesSeen != NULL)
        *RepliesSeen = 1;
    if ((Data[mwsByte] & APPLE_BCM_BT_SUPPORTED_COMMANDS_MWS_MASK) == 0)
        return 0;
    Data[mwsByte] &= (uint8_t)~APPLE_BCM_BT_SUPPORTED_COMMANDS_MWS_MASK;
    return 1;
}

int
AppleBcmBtClassifyLeScanOpcode(uint16_t Opcode)
{
    switch (Opcode) {
    case APPLE_BCM_BT_HCI_OP_LE_SET_EXT_SCAN_PARAMS:
        return (int)AppleBcmBtLeScanOpcodeExtParams;
    case APPLE_BCM_BT_HCI_OP_LE_SET_EXT_SCAN_ENABLE:
        return (int)AppleBcmBtLeScanOpcodeExtEnable;
    case APPLE_BCM_BT_HCI_OP_LE_SET_SCAN_PARAM:
        return (int)AppleBcmBtLeScanOpcodeLegacyParams;
    case APPLE_BCM_BT_HCI_OP_LE_SET_SCAN_ENABLE:
        return (int)AppleBcmBtLeScanOpcodeLegacyEnable;
    default:
        return (int)AppleBcmBtLeScanOpcodeNone;
    }
}

/*
 * Opcode AND status, from either reply shape. The layouts diverge after the
 * event header and both are pinned by the same spec section every other
 * validator here cites:
 *
 *   Command Complete: [0]=0x0e [1]=plen [2]=num_pkts [3..4]=opcode [5]=status
 *   Command Status:   [0]=0x0f [1]=plen [2]=status [3]=num_pkts [4..5]=opcode
 *
 * Six bytes are required either way, which is also what
 * AppleBcmBtHciEventCompletedOpcode requires for a Command Status -- a
 * five-byte Command Complete would let that helper name an opcode this one
 * cannot supply a status for, so the two disagree only on a frame the
 * publishable-event rule already rejects (embedded length never matches).
 */
int
AppleBcmBtHciCommandCompleteStatus(const uint8_t *Event, size_t Length,
                                   uint16_t *Opcode, uint8_t *Status)
{
    if (Event == NULL || Opcode == NULL || Status == NULL || Length < 6u)
        return 0;
    if (Event[0] == APPLE_BCM_BT_HCI_EVT_COMMAND_COMPLETE) {
        *Opcode = (uint16_t)((uint16_t)Event[3] | ((uint16_t)Event[4] << 8));
        *Status = Event[5];
        return 1;
    }
    if (Event[0] == APPLE_BCM_BT_HCI_EVT_COMMAND_STATUS) {
        *Opcode = (uint16_t)((uint16_t)Event[4] | ((uint16_t)Event[5] << 8));
        *Status = Event[2];
        return 1;
    }
    return 0;
}

uint8_t
AppleBcmBtLatencyBucket(uint32_t Microseconds)
{
    uint32_t milliseconds = Microseconds / 1000u;
    uint8_t bucket = 0;

    /* <1 ms is bucket 0; every doubling after that is the next bucket, and
     * everything at or above 64 ms saturates in the last one. */
    while (milliseconds != 0 && bucket < APPLE_BCM_BT_LATENCY_BUCKETS - 1u) {
        milliseconds >>= 1;
        bucket++;
    }
    return bucket;
}

/*
 * THE RULE FOR PUBLISHING AN INBOUND COMPLETION TO BthPort AS AN HCI EVENT.
 *
 * THE PAYLOAD-LOCATION FLAG IS DELIBERATELY NOT CONSULTED HERE, AND THAT IS A
 * CORRECTION TO THIS FUNCTION'S FIRST VERSION.
 *
 * bcm4377_handle_event (hci_bcm4377.c:670-683) re-points the payload at the
 * mapped pool ONLY when `ring->d2h_buffers_only && (flags & PAYLOAD_MAPPED)`.
 * d2h_buffers_only is set on exactly one ring, acl_d2h (hci_bcm4377.c:1777);
 * hci_d2h (:1735-1739) and sco_d2h (:1748-1753) do not set it. So on the event
 * ring the reference IGNORES the flag entirely and always takes the payload
 * from the completion footer.
 *
 * 0.21.0.0's first draft REFUSED a ring-2 event whose PAYLOAD_MAPPED bit was
 * set. That was wrong in the dangerous direction: if the controller ever sets
 * that bit on the event ring -- spuriously, or carrying a meaning we do not
 * know -- the reference still delivers the frame correctly from the footer,
 * while we would have DROPPED it, and a dropped Command Complete is a BthMini
 * command timeout and a dead radio. Refusing is not the conservative choice
 * when the payload is demonstrably in the footer either way.
 *
 * The flag is now an OBSERVATION rather than a verdict: the drain counts it
 * into EventPayloadMappedCount and delivers the footer regardless, exactly as
 * the reference does. If that counter is ever nonzero then the event ring does
 * map payloads on this part and the drain needs a pool -- but that will have
 * been MEASURED rather than guessed at, and no frame is lost proving it.
 *
 * The three predicates that remain, in the order a completion fails them:
 *
 *   1. The completion must name the transfer ring the caller expects.
 *      Completion ring 2 carries BOTH hci_d2h and acl_d2h
 *      (hci_bcm4377.c:1710-1712), so "which ring reported" is a real question
 *      there and the caller must not assume it. The reference makes the same
 *      check as a ring-membership mask at hci_bcm4377.c:757.
 *   2. The payload must fit the footer it is claimed to be in.
 *   3. It must be a well-formed HCI event -- its embedded parameter-length
 *      byte must equal its length.
 *
 * PREDICATE 3 IS A DELIBERATE DIVERGENCE, NOT AN OVERSIGHT ON EITHER SIDE. The
 * reference validates nothing: hci_bcm4377.c:685-692 allocates an skb and
 * hands the bytes straight to hci_recv_frame. Windows' BthPort is markedly
 * less forgiving than Linux's HCI core, and 0.18.0.0 added exact
 * embedded-length checks on the strength of a measured failure. It stays.
 */
int
AppleBcmBtEventCompletionIsPublishable(uint8_t ExpectedTransferRing,
                                       uint8_t TransferRingId, size_t Length,
                                       size_t FooterSize, const uint8_t *Data)
{
    if (TransferRingId != ExpectedTransferRing)
        return 0;
    if (Length > FooterSize)
        return 0;
    return AppleBcmBtValidateHciEventFrame(Data, Length);
}

int
AppleBcmBtValidateHciAclFrame(const uint8_t *Data, size_t Length)
{
    uint16_t payloadLength;

    if (Data == NULL || Length < APPLE_BCM_BT_ACL_HDR_SIZE ||
        Length > APPLE_BCM_BT_HCI_MAX_ACL_TRANSFER)
        return 0;
    payloadLength = (uint16_t)((uint16_t)Data[2] |
                               ((uint16_t)Data[3] << 8));
    return (size_t)payloadLength == Length - APPLE_BCM_BT_ACL_HDR_SIZE ? 1
                                                                        : 0;
}

uint32_t
AppleBcmBtBthxWriteBytes(uint32_t DataLen)
{
    return DataLen;
}

size_t
AppleBcmBtBthxWriteInformation(void)
{
    return APPLE_BCM_BT_BTHX_WRITE_RESULT_SIZE;
}

uint32_t
AppleBcmBtBthxMaxAclTransferInSize(void)
{
    /* The smaller of "what this transport can deliver" and "what the Bluetooth
     * protocol can produce". See the header for why overshooting either way is
     * a measured failure and not a style question. */
    return APPLE_BCM_BT_ACL_MAPPED_PAYLOAD_SIZE <
                   APPLE_BCM_BT_HCI_MAX_ACL_TRANSFER
               ? (uint32_t)APPLE_BCM_BT_ACL_MAPPED_PAYLOAD_SIZE
               : (uint32_t)APPLE_BCM_BT_HCI_MAX_ACL_TRANSFER;
}

uint32_t
AppleBcmBtBthxClampAclTransferInSize(uint32_t Requested, uint32_t Capacity)
{
    uint32_t ceiling = Capacity < APPLE_BCM_BT_HCI_MAX_ACL_TRANSFER
                           ? Capacity
                           : (uint32_t)APPLE_BCM_BT_HCI_MAX_ACL_TRANSFER;

    /* A zero ceiling would mean the transport can deliver nothing, which is not
     * a state this driver can declare; fall back to the compiled default rather
     * than publish 0 and have BthMini size a zero-length buffer. */
    if (ceiling == 0)
        return AppleBcmBtBthxMaxAclTransferInSize();
    if (Requested == 0 || Requested > ceiling)
        return ceiling;
    /*
     * An override must still clear bthmini's own floor. Below 259 bytes
     * Fdo::EvtDevicePrepareHardware refuses the transport outright with
     * STATUS_DEVICE_CONFIGURATION_ERROR, so accepting such a value would let
     * the operator-override mechanism -- which exists to make a hypothesis
     * testable -- manufacture the very failure it is meant to investigate.
     */
    if (Requested < APPLE_BCM_BT_BTHMINI_MIN_ACL_TRANSFER_IN)
        return ceiling;
    return Requested;
}

/*
 * bthmini's acceptance test, restated. See the header for the disassembly it
 * is transcribed from; the order below is bthmini's order, so the field this
 * returns is the field the inbox stack would actually have stopped on.
 */
uint8_t
AppleBcmBtBthxCapabilitiesGate(uint32_t MaxAclTransferInSize,
                               uint32_t ScoSupport, uint32_t MaxScoChannels)
{
    if (MaxAclTransferInSize < APPLE_BCM_BT_BTHMINI_MIN_ACL_TRANSFER_IN)
        return (uint8_t)AppleBcmBtBthxCapsGateAclTransferInTooSmall;
    if (ScoSupport != APPLE_BCM_BT_BTHMINI_SCO_SUPPORT)
        return (uint8_t)AppleBcmBtBthxCapsGateScoSupportNotBypass;
    if (MaxScoChannels != APPLE_BCM_BT_BTHMINI_MAX_SCO_CHANNELS)
        return (uint8_t)AppleBcmBtBthxCapsGateScoChannelsNotOne;
    return (uint8_t)AppleBcmBtBthxCapsGateOk;
}

uint8_t
AppleBcmBtBthxCapabilitiesGateMask(uint32_t MaxAclTransferInSize,
                                   uint32_t ScoSupport, uint32_t MaxScoChannels)
{
    uint8_t mask = 0;

    if (MaxAclTransferInSize < APPLE_BCM_BT_BTHMINI_MIN_ACL_TRANSFER_IN)
        mask |= (uint8_t)APPLE_BCM_BT_BTHX_CAPS_GATE_ACL_BIT;
    if (ScoSupport != APPLE_BCM_BT_BTHMINI_SCO_SUPPORT)
        mask |= (uint8_t)APPLE_BCM_BT_BTHX_CAPS_GATE_SCO_BIT;
    if (MaxScoChannels != APPLE_BCM_BT_BTHMINI_MAX_SCO_CHANNELS)
        mask |= (uint8_t)APPLE_BCM_BT_BTHX_CAPS_GATE_CHANNELS_BIT;
    return mask;
}

const char *
AppleBcmBtBarRefusalName(uint8_t Reason)
{
    switch (Reason) {
    case AppleBcmBtBarRefusalNone:
        return "none";
    case AppleBcmBtBarRefusalNotMapped:
        return "not-mapped";
    case AppleBcmBtBarRefusalOutOfAperture:
        return "out-of-aperture";
    case AppleBcmBtBarRefusalWindowNotProgrammed:
        return "window-not-programmed";
    default:
        return "unknown";
    }
}

const char *
AppleBcmBtBthxCapsGateFieldName(uint8_t Field)
{
    switch (Field) {
    case AppleBcmBtBthxCapsGateOk:
        return "accepted";
    case AppleBcmBtBthxCapsGateAclTransferInTooSmall:
        return "MaxAclTransferInSize";
    case AppleBcmBtBthxCapsGateScoSupportNotBypass:
        return "ScoSupport";
    case AppleBcmBtBthxCapsGateScoChannelsNotOne:
        return "MaxScoChannels";
    default:
        return "unknown";
    }
}

uint8_t
AppleBcmBtClassifyStartPath(uint32_t WindowMask, uint32_t Bootstage,
                            uint32_t RtiStatus)
{
    /*
     * ALL FIVE, not a majority. Four out of five would mean either a cold part
     * that happens to share four values or a previous instance that died
     * mid-programming -- and the second of those is a device whose windows
     * point somewhere this driver never chose, which is exactly the state in
     * which a BAR read aborts. Anything short of unanimous is treated as cold,
     * which is the conservative answer: the cold path resets first and touches
     * no BAR until it has programmed every window itself.
     */
    if (WindowMask != APPLE_BCM_BT_CONFIG_WINDOW_ALL)
        return (uint8_t)AppleBcmBtStartPathCold;
    if (Bootstage == APPLE_BCM_BT_CORE_BOOTSTAGE_BOOTED &&
        RtiStatus == APPLE_BCM_BT_CORE_RTI_STATE_TWO)
        return (uint8_t)AppleBcmBtStartPathWarmRunning;
    return (uint8_t)AppleBcmBtStartPathWarmUnconfirmed;
}

const char *
AppleBcmBtStartPathName(uint8_t Path)
{
    switch (Path) {
    case AppleBcmBtStartPathNotProbed:
        return "not-probed";
    case AppleBcmBtStartPathCold:
        return "cold";
    case AppleBcmBtStartPathWarmRunning:
        return "warm-running";
    case AppleBcmBtStartPathWarmUnconfirmed:
        return "warm-unconfirmed";
    default:
        return "unknown";
    }
}

int
AppleBcmBtHciCommandOpcode(const uint8_t *Command, size_t Length,
                           uint16_t *Opcode)
{
    /* Opcode (2) + parameter length (1). Anything shorter is not a command. */
    if (Command == NULL || Opcode == NULL || Length < 3u)
        return 0;
    *Opcode = (uint16_t)((uint16_t)Command[0] | ((uint16_t)Command[1] << 8));
    return 1;
}

int
AppleBcmBtHciEventCompletedOpcode(const uint8_t *Event, size_t Length,
                                  uint16_t *Opcode)
{
    if (Event == NULL || Opcode == NULL || Length < 2u)
        return 0;
    if (Event[0] == APPLE_BCM_BT_HCI_EVT_COMMAND_COMPLETE) {
        /* code, plen, num_allowed, opcode_lo, opcode_hi */
        if (Length < 5u)
            return 0;
        *Opcode = (uint16_t)((uint16_t)Event[3] | ((uint16_t)Event[4] << 8));
        return 1;
    }
    if (Event[0] == APPLE_BCM_BT_HCI_EVT_COMMAND_STATUS) {
        /* code, plen, status, num_allowed, opcode_lo, opcode_hi */
        if (Length < 6u)
            return 0;
        *Opcode = (uint16_t)((uint16_t)Event[4] | ((uint16_t)Event[5] << 8));
        return 1;
    }
    return 0;
}

size_t
AppleBcmBtBthxReadInformation(size_t FrameLength)
{
    return APPLE_BCM_BT_BTHX_CONTEXT_HEADER_SIZE + FrameLength;
}

int
AppleBcmBtHciReplyMatchesPending(uint16_t ReplyOpcode, uint16_t PendingOpcode)
{
    /* Nothing outstanding: nothing may be consumed. */
    if (PendingOpcode == 0u)
        return 0;
    /* The credit-grant NOP belongs to the host stack, never to a waiter. It is
     * checked before the equality test so that a driver bug which somehow left
     * PendingOpcode at 0x0000 still cannot swallow one. */
    if (ReplyOpcode == 0u)
        return 0;
    return ReplyOpcode == PendingOpcode ? 1 : 0;
}

uint32_t
AppleBcmBtClampPollIntervalMs(uint32_t Requested, int Present)
{
    if (!Present)
        return APPLE_BCM_BT_POLL_INTERVAL_DEFAULT_MS;
    /* 0 is a MEANINGFUL value here -- "disable" -- and must survive the clamp
     * rather than being read as "unset" and replaced by the default; that is
     * the whole point of the separate Present flag. Since 0.19.0.0 only the
     * IDLE knob's caller still accepts the 0 this returns ("never demote once
     * MSI proves itself"). The ACTIVE knob's caller REFUSES it and runs at
     * the default: with the 0.18.0.0 write contract, a disabled timer on a
     * platform without MSI delivery leaves a host command's reply with no
     * drain source at all, and on 2026-08-03 a stale 0 override did exactly
     * that to a live radio (see AppleBcmBtCreatePollTimer). The distinction
     * lives at the callers because only they know which knob this is. */
    if (Requested == 0u)
        return 0u;
    /*
     * FLOORED, not just capped. 0.16.0.0 ran a 1 ms periodic timer and the
     * whole guest paid for it; nothing below the floor is a supportable
     * interval on this platform, and an operator asking for one has almost
     * certainly mistaken this for a latency budget rather than a poll rate.
     */
    if (Requested < APPLE_BCM_BT_POLL_INTERVAL_MIN_MS)
        return APPLE_BCM_BT_POLL_INTERVAL_MIN_MS;
    if (Requested > APPLE_BCM_BT_POLL_INTERVAL_MAX_MS)
        return APPLE_BCM_BT_POLL_INTERVAL_MAX_MS;
    return Requested;
}

uint32_t
AppleBcmBtQpcDeltaMicroseconds(uint64_t Start, uint64_t End, uint64_t Frequency)
{
    uint64_t ticks;
    uint64_t micros;

    if (Frequency == 0u || End <= Start)
        return 0u;
    ticks = End - Start;
    /*
     * Scale before dividing, but only when it cannot overflow. At the ARM
     * generic timer's 24 MHz this branch covers a delta of ~768 seconds, which
     * is far beyond any latency worth recording; past that the divide-first
     * form loses sub-second precision that no longer matters.
     */
    if (ticks <= 0xffffffffffffffffull / 1000000ull)
        micros = (ticks * 1000000ull) / Frequency;
    else
        micros = (ticks / Frequency) * 1000000ull;
    return micros > 0xffffffffull ? 0xffffffffu : (uint32_t)micros;
}

/*
 * The control codes, re-derived. If CTL_CODE's own arithmetic and the five
 * literals ever disagree, this is a build failure rather than five requests
 * that silently classify as Unknown and get refused.
 */
_Static_assert(APPLE_BCM_BT_IOCTL_BTHX_GET_VERSION ==
                   ((APPLE_BCM_BT_BTHX_DEVICE_TYPE << 16) |
                    ((APPLE_BCM_BT_BTHX_FUNCTION_BASE + 0u) << 2) |
                    APPLE_BCM_BT_BTHX_METHOD_NEITHER),
               "IOCTL_BTHX_GET_VERSION literal disagrees with CTL_CODE");
_Static_assert(APPLE_BCM_BT_IOCTL_BTHX_SET_VERSION ==
                   ((APPLE_BCM_BT_BTHX_DEVICE_TYPE << 16) |
                    ((APPLE_BCM_BT_BTHX_FUNCTION_BASE + 1u) << 2) |
                    APPLE_BCM_BT_BTHX_METHOD_NEITHER),
               "IOCTL_BTHX_SET_VERSION literal disagrees with CTL_CODE");
_Static_assert(APPLE_BCM_BT_IOCTL_BTHX_QUERY_CAPABILITIES ==
                   ((APPLE_BCM_BT_BTHX_DEVICE_TYPE << 16) |
                    ((APPLE_BCM_BT_BTHX_FUNCTION_BASE + 2u) << 2) |
                    APPLE_BCM_BT_BTHX_METHOD_NEITHER),
               "IOCTL_BTHX_QUERY_CAPABILITIES literal disagrees with CTL_CODE");
_Static_assert(APPLE_BCM_BT_IOCTL_BTHX_WRITE_HCI ==
                   ((APPLE_BCM_BT_BTHX_DEVICE_TYPE << 16) |
                    ((APPLE_BCM_BT_BTHX_FUNCTION_BASE + 3u) << 2) |
                    APPLE_BCM_BT_BTHX_METHOD_NEITHER),
               "IOCTL_BTHX_WRITE_HCI literal disagrees with CTL_CODE");
_Static_assert(APPLE_BCM_BT_IOCTL_BTHX_READ_HCI ==
                   ((APPLE_BCM_BT_BTHX_DEVICE_TYPE << 16) |
                    ((APPLE_BCM_BT_BTHX_FUNCTION_BASE + 4u) << 2) |
                    APPLE_BCM_BT_BTHX_METHOD_NEITHER),
               "IOCTL_BTHX_READ_HCI literal disagrees with CTL_CODE");

_Static_assert(sizeof(APPLE_BCM_BT_TRANSFER_ENTRY) == 0x10,
               "Broadcom Bluetooth transfer entry ABI changed");
_Static_assert(sizeof(APPLE_BCM_BT_COMPLETION_ENTRY) == 0x10,
               "Broadcom Bluetooth completion entry ABI changed");
_Static_assert(sizeof(APPLE_BCM_BT_CREATE_COMPLETION) == 0x34,
               "Broadcom Bluetooth create-completion ABI changed");
_Static_assert(sizeof(APPLE_BCM_BT_CREATE_TRANSFER) == 0x34,
               "Broadcom Bluetooth create-transfer ABI changed");
_Static_assert(sizeof(APPLE_BCM_BT_DESTROY_RING) == 0x34,
               "Broadcom Bluetooth destroy-ring ABI changed "
               "(hci_bcm4377.c:240-241, :292-293 pin both to "
               "BCM4377_CONTROL_MSG_SIZE)");
_Static_assert(sizeof(APPLE_BCM_BT_CONTEXT) == 0x68,
               "Broadcom Bluetooth context ABI changed");
_Static_assert(sizeof(APPLE_BCM_BT_RING_STATE) == 0x3c,
               "Broadcom Bluetooth ring-state ABI changed");
