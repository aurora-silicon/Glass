/* SPDX-License-Identifier: MIT */
/*
 * AppleUsb4.sys - Multi-SoC Apple Silicon USB4 / Thunderbolt 4
 * ACIO Host Router, ASC v4 RTKit, DART v2.x, and Connection Manager Driver.
 *
 * Binds \_SB.USB4 (ACPI\AURA8159, ACPI\AURA6039, etc.) published dynamically by Mu.
 * Zero proprietary tunables or blobs are compiled in: every ACIO, NHI, DART,
 * PCIe-adapter, router-AP-FW, and router DROM payload is loaded at runtime from
 * Mu's CRC32-verified 'AUCT' EfiReservedMemoryType handoff table extracted from
 * live iBoot ADT.
 *
 * Cooperates with AppleTypeC.sys (\Device\AppleTypeC) for Ace3 USB4/TBT cable
 * detection and PIPEHANDLER routing for tunneled USB3.
 */

#include "AppleUsb4.h"
#include "../../common/adt/AppleAdtWin.h"
#include "AppleUsb4IdentityCore.h"
#include "AppleUsb4ProfileCore.h"

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(APPLE_USB4_HW_DESC_FLAG_ACIO_V1 == AURA_USBC_HW_DESC_FLAG_ACIO_V1,
               "APPLE_USB4_HW_DESC_FLAG_ACIO_V1 must match AURA_USBC_HW_DESC_FLAG_ACIO_V1");
#endif

#define USB4_LOG(_lvl, _fmt, ...) \
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, (_lvl), "AppleUsb4: " _fmt, ##__VA_ARGS__)

/* {6fe69556-704a-47a0-8f24-c28d936fda47} GUID_CONSOLE_DISPLAY_STATE */
static const GUID kUsb4GuidConsoleDisplayState = {
    0x6fe69556, 0x704a, 0x47a0,
    { 0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47 }
};

static NTSTATUS
AppleUsb4DisplayStateCallback(
    _In_ LPCGUID SettingGuid,
    _In_reads_bytes_(ValueLength) PVOID Value,
    _In_ ULONG ValueLength,
    _Inout_opt_ PVOID Context
    )
{
    PAPPLE_USB4_DEVICE_CONTEXT ctx = (PAPPLE_USB4_DEVICE_CONTEXT)Context;
    ULONG state;
    LONG off;
    LONG prev;

    if (ctx == NULL || SettingGuid == NULL || Value == NULL || ValueLength < sizeof(ULONG))
        return STATUS_SUCCESS;
    if (!RtlEqualMemory(SettingGuid, &kUsb4GuidConsoleDisplayState, sizeof(GUID)))
        return STATUS_SUCCESS;

    state = *(const ULONG *)Value;
    off = (state == 0u) ? 1 : 0;
    prev = InterlockedExchange(&ctx->DisplayOff, off);
    if (off != 0) {
        if (ctx->PollTimer != NULL)
            WdfTimerStop(ctx->PollTimer, FALSE);
    } else if (prev != 0 && !ctx->Stopping && ctx->PollTimer != NULL) {
        WdfTimerStart(ctx->PollTimer, WDF_REL_TIMEOUT_IN_MS(APPLE_USB4_POLL_FAST_MS));
    }
    return STATUS_SUCCESS;
}

/* -------------------------------------------------------------------------
 * T8142 Hardware Register Definitions
 * ------------------------------------------------------------------------- */

/* PMGR power state register bits */
#define PMGR_PS_TARGET_MASK         0x0Fu
#define PMGR_PS_ACTUAL_SHIFT        4u
#define PMGR_PS_ACTUAL_MASK         0xF0u
#define PMGR_PS_ACTIVE              0x0Fu
#define PMGR_PS_OFF                 0x00u

/* T8142 CIO Reset (0x380780000) & T6031 CIO Reset (0x292818000, t6000-cio-reset) */
#define T8142_CIO_RESET_CTRL        0x30u
#define T8142_CIO_INIT_REQ(p)       (1u << (2u * (p)))
#define T8142_CIO_INIT_BUSY(p)      (1u << (2u * (p) + 1u))
#define T8142_CIO_BUSY_MASK         0xAAu

#define T6030_CIO_RESET_CTRL        0x08u
#define T6031_CIO_RESET_CTRL        0x2028u
#define T6031_CIO_INIT_REQ(p)       (1u << (p))
#define T6031_CIO_INIT_BUSY(p)      (1u << (16u + (p)))

#define T6050_CIO_RESET_CTRL        0x60u
#define T6050_CIO_RESET_TIMEOUT_US  192000u

/* T6050 PMGR offsets relative to PmgrCioBase (0x280600248) and PmgrCioSubBase (0x280600338) */
static const ULONG kT6050PmgrCioAussBaseOff = 0x00u; /* AUSS */
static const ULONG kT6050PmgrCioOff[4]      = { 0x38u, 0x48u, 0xA0u, 0xB0u }; /* ATC0..3_CIO */
static const ULONG kT6050PmgrPcieOff[4]     = { 0x40u, 0x50u, 0xA8u, 0xB8u }; /* ATC0..3_PCIE */
static const ULONG kT6050PmgrCioPcieOff[4]  = { 0x00u, 0x18u, 0xC0u, 0xD8u }; /* ATC0..3_CIO_PCIE */
static const ULONG kT6050PmgrCioUsbOff[4]   = { 0x08u, 0x20u, 0xC8u, 0xE0u }; /* ATC0..3_CIO_USB */
static const ULONG kT6050PmgrCioAussOff[4]  = { 0x10u, 0x28u, 0xD0u, 0xE8u }; /* ATC0..3_CIO_AUSS */

/* ACIO RC & MxWrap CPU wrapper */
#define ACIO_M3_CTRL                0x0Cu
#define ACIO_M3_CTRL_START          (1u << 1)
#define ACIO_LSTX_CTRL_LEVEL        (1u << 0)
#define ACIO_LSTX_CTRL_ENABLE       (1u << 1)
#define ACIO_M3_STAT                0xA8u
#define ACIO_M3_STAT_STATE_MASK     0x7F000000u
#define ACIO_M3_STAT_READY          0x01000000u
#define ACIO_M3_STAT_CODE_VALID     (1u << 31)
#define ACIO_M3_STAT_CODE_MASK      0x00FFFFFFu

#define APPLE_MXWRAP_CPU_CTRL       0x28u
#define APPLE_MXWRAP_CPU_CTRL_RUN   (1u << 4)
#define APPLE_MXWRAP_CPU_STATUS     0x44u

#define APCIEC_INTR2AXI_CTRL        0x00u
#define APCIEC_INTR2AXI_ENABLE      (1u << 0)
#define T6050_APCIEC_INTR2AXI_CTRL  0x80u

/* Tunneled PCIe-C Port0 registers (T6050 moves TUNCTRL/TUNSTAT up by 0x700) */
#define APCIEC_PORT_LTSSMCTL            0x080u
#define APCIEC_PORT_LTSSMCTL_START      (1u << 0)
#define APCIEC_PORT_INTSTAT             0x100u
#define APCIEC_PORT_INT_LINK_UP         (1u << 12)
#define APCIEC_PORT_INT_LINK_DOWN       (1u << 14)
#define APCIEC_PORT_INT_TUNNEL_ERR      (1u << 31)
#define APCIEC_PORT_INTMSK              0x104u
#define APCIEC_PORT_MSICFG              0x124u
#define APCIEC_PORT_MSICFG_EN           (1u << 0)
#define APCIEC_PORT_MSICFG_L2NUM_SHIFT  4u
#define APCIEC_PORT_MSIBASE             0x128u
/* T6050 apciec (PCIe-C) uses 64-bit PORT_MSIADDR at 0x168 (LO) / 0x16C (HI),
 * verified on live J714s hardware (0x16C retains only upper address bits). */
#define APCIEC_PORT_MSIADDR             0x168u
#define APCIEC_PORT_MSIADDR_HI          0x16Cu
#define APCIEC_PORT_LINKSTS             0x208u
#define APCIEC_PORT_LINKSTS_UP          (1u << 0)
#define APCIEC_PORT_LINKSTS_BUSY        (1u << 2)
#define APCIEC_PORT_LINKCMDSTS          0x210u
#define APCIEC_PORT_MSIMAP              0x3800u
#define APCIEC_PORT_MSIMAP_EN           (1u << 31)
#define T6050_GICV2M_MSI_DOORBELL       0xFFFFF040u
#define T6050_GICV2M_SPI_BASE           208u
#define T6050_GICV2M_SPI_COUNT          32u
#define APCIEC_PORT_APPCLK              0x800u
#define APCIEC_PORT_APPCLK_EN           (1u << 0)
#define APCIEC_PORT_APPCLK_CGDIS        (1u << 8)
#define APCIEC_PORT_STATUS              0x804u
#define APCIEC_PORT_STATUS_READY        (1u << 0)
#define APCIEC_PORT_PERST               0x814u
#define APCIEC_PORT_PERST_OFF           (1u << 0)
#define APCIEC_PORT_T6050_TUNCTRL       0x1088u
#define APCIEC_PORT_TUNCTRL_PERST_ON    (1u << 0)
#define APCIEC_PORT_TUNCTRL_ACK_REQ     (1u << 1)
#define APCIEC_PORT_T6050_TUNSTAT       0x108Cu
#define APCIEC_PORT_TUNSTAT_PERST_ON    (1u << 0)
#define APCIEC_PORT_TUNSTAT_ACK_PEND    (1u << 1)
#define APCIEC_PORT_COUNTER_CTRL        0x4020u
#define APCIEC_PORT_COUNTER_ENABLE      0x3u

/* T6050 PCIe-C Root Port config-space MPS-dependent link timers */
#define APCIEC_RP_DEVCAP                0x074u
#define APCIEC_RP_DEVCTL                0x078u
#define APCIEC_RP_ACK_LATENCY           0x700u
#define APCIEC_RP_FC_TIMER              0x73Cu
#define APCIEC_RP_FC_TIMER_KEEP         0x6000FFFFu
#define APCIEC_RP_FC_TIMER_EN           (1u << 31)

/* Declarative SoC profiles (selected at runtime from AUCT handoff ChipId). */
static const APPLE_USB4_SOC_PROFILE kUsb4ProfileT8142 = {
    .ChipId              = 0x8142u,
    .Name                = "T8142 (Apple M5)",
    .PmgrPortStride      = 0x10u,
    .PmgrCioSubOff       = 0x08u,
    .PmgrPcieSubOff      = 0x00u,
    .PmgrCioUsbSubOff    = 0x08u,
    .PmgrPortSlot        = { 0u, 1u, 2u, 3u },
    .CioResetReg         = T8142_CIO_RESET_CTRL,
    .CioReqStride        = 2u,
    .CioBusyBaseBit      = 1u,
    .CioBusyStride       = 2u,
    .CioPreBusyMask      = T8142_CIO_BUSY_MASK,
    .HasAopGpioInCrs     = FALSE,
    .FallbackAopGpioPa   = 0x0000000390824000ULL,
    .FallbackAopGpioSize = 0x4000u,
    .LstxPins            = { 0x13u, 0x15u, 0x13u, 0x13u },
    .LstxBeforeRtkit     = FALSE,
    .HoldLstxOnStop      = TRUE,
    .StrictFwReadyCheck  = FALSE,
    .HasAcioV1Layout     = FALSE,
};

static const APPLE_USB4_SOC_PROFILE kUsb4ProfileT6030 = {
    .ChipId              = 0x6030u,
    .Name                = "T6030 (Apple M3 Pro)",
    .PmgrPortStride      = 0x10u,
    .PmgrCioSubOff       = 0x08u,
    .PmgrPcieSubOff      = 0x00u,
    .PmgrCioUsbSubOff    = 0x08u,
    .PmgrPortSlot        = { 0u, 1u, 2u, 3u },
    .CioResetReg         = T6030_CIO_RESET_CTRL,
    .CioReqStride        = 1u,
    .CioBusyBaseBit      = 16u,
    .CioBusyStride       = 1u,
    .CioPreBusyMask      = 0u,
    .HasAopGpioInCrs     = TRUE,
    .FallbackAopGpioPa   = 0ULL,
    .FallbackAopGpioSize = 0u,
    .LstxPins            = { 0x19u, 0x1Bu, 0x1Du, 0x19u },
    .LstxBeforeRtkit     = TRUE,
    .HoldLstxOnStop      = FALSE,
    .StrictFwReadyCheck  = TRUE,
    .HasAcioV1Layout     = TRUE,
};

static const APPLE_USB4_SOC_PROFILE kUsb4ProfileT6031 = {
    .ChipId              = 0x6031u,
    .Name                = "T6031 (Apple M3 Max)",
    .PmgrPortStride      = 0x10u,
    .PmgrCioSubOff       = 0x00u,
    .PmgrPcieSubOff      = 0x08u,
    .PmgrCioUsbSubOff    = 0x08u,
    .PmgrPortSlot        = { 0u, 1u, 2u, 3u },
    .CioResetReg         = T6031_CIO_RESET_CTRL,
    .CioReqStride        = 1u,
    .CioBusyBaseBit      = 16u,
    .CioBusyStride       = 1u,
    .CioPreBusyMask      = 0u,
    .HasAopGpioInCrs     = TRUE,
    .FallbackAopGpioPa   = 0ULL,
    .FallbackAopGpioSize = 0u,
    .LstxPins            = { 0x37u, 0x39u, 0x3Bu, 0x37u },
    .LstxBeforeRtkit     = TRUE,
    .HoldLstxOnStop      = FALSE,
    .StrictFwReadyCheck  = TRUE,
    .HasAcioV1Layout     = TRUE,
};

static const APPLE_USB4_SOC_PROFILE kUsb4ProfileT8152 = {
    .ChipId              = 0x8152u,
    .Name                = "T8152 (Apple M6)",
    /* Live T8152 pmgr-child layout (0x20-byte domain stride):
     *   ATC{0,1,3}_{PCIE,CIO}     @ 0x300700F60 + slot*0x40 (+0x00/+0x20)
     *   ATC{0,1,3}_CIO_{PCIE,USB} @ 0x300701300 + slot*0x40 (+0x00/+0x20)
     * Port 3 immediately follows Port 1 (slot 2); Port 2 is absent on J804. */
    .PmgrPortStride      = 0x40u,
    .PmgrCioSubOff       = 0x20u,
    .PmgrPcieSubOff      = 0x00u,
    .PmgrCioUsbSubOff    = 0x20u,
    .PmgrPortSlot        = { 0u, 1u, 0u, 2u },
    .CioResetReg         = T8142_CIO_RESET_CTRL,
    .CioReqStride        = 2u,
    .CioBusyBaseBit      = 1u,
    .CioBusyStride       = 2u,
    .CioPreBusyMask      = T8142_CIO_BUSY_MASK,
    .HasAopGpioInCrs     = TRUE,
    .FallbackAopGpioPa   = 0x0000000310824000ULL,
    .FallbackAopGpioSize = 0x4000u,
    .LstxPins            = { 0x13u, 0x15u, 0x13u, 0x17u },
    .LstxBeforeRtkit     = FALSE,
    .HoldLstxOnStop      = TRUE,
    .StrictFwReadyCheck  = FALSE,
    .HasAcioV1Layout     = FALSE,
};

static const APPLE_USB4_SOC_PROFILE kUsb4ProfileT6050 = {
    .ChipId              = 0x6050u,
    .Name                = "T6050 (Apple M5 Pro)",
    .PmgrPortStride      = 0x10u,
    .PmgrCioSubOff       = 0x08u,
    .PmgrPcieSubOff      = 0x00u,
    .PmgrCioUsbSubOff    = 0x08u,
    .PmgrPortSlot        = { 0u, 1u, 2u, 3u },
    .CioResetReg         = T6050_CIO_RESET_CTRL,
    .CioReqStride        = 2u,
    .CioBusyBaseBit      = 1u,
    .CioBusyStride       = 2u,
    .CioPreBusyMask      = 0u,
    .HasAopGpioInCrs     = TRUE,
    .FallbackAopGpioPa   = 0x0000000290824000ULL,
    .FallbackAopGpioSize = 0x4000u,
    .LstxPins            = { 0x4Du, 0x4Fu, 0x51u, 0x53u },
    .LstxBeforeRtkit     = FALSE,
    .HoldLstxOnStop      = TRUE,
    .StrictFwReadyCheck  = TRUE,
    .HasAcioV1Layout     = FALSE,
    .IsT6050Pmgr         = TRUE,
    .CioResetTwoPhase    = TRUE,
    .CpuRunStore         = TRUE,
    .HoldLstxFromProbe   = TRUE,
};

static const APPLE_USB4_SOC_PROFILE *
AppleUsb4SelectProfile(uint32_t ChipId, const AURA_USBC_ADT_HW_DESC *HwDesc)
{
    switch (AppleUsb4SelectProfileId(ChipId, HwDesc != NULL ? 1 : 0,
                                     HwDesc != NULL ? HwDesc->Flags : 0u)) {
    case AppleUsb4ProfileT8142:
        return &kUsb4ProfileT8142;
    case AppleUsb4ProfileT6050:
        return &kUsb4ProfileT6050;
    case AppleUsb4ProfileT6030:
        return &kUsb4ProfileT6030;
    case AppleUsb4ProfileT8152:
        return &kUsb4ProfileT8152;
    case AppleUsb4ProfileT6031:
        return &kUsb4ProfileT6031;
    case AppleUsb4ProfileNone:
    default:
        return NULL;
    }
}

static BOOLEAN
FindUsb4HandoffHwDesc(
    const uint8_t *HandoffBase,
    const AURA_USBC_HANDOFF_HEADER *Hdr,
    AURA_USBC_ADT_HW_DESC *OutDesc
    )
{
    ULONG secEnd = sizeof(AURA_USBC_HANDOFF_HEADER) +
                   Hdr->SectionCount * sizeof(AURA_USBC_HANDOFF_SECTION);
    if (secEnd > Hdr->UsedBytes) {
        return FALSE;
    }
    const AURA_USBC_HANDOFF_SECTION *secs =
        (const AURA_USBC_HANDOFF_SECTION *)(HandoffBase + sizeof(*Hdr));
    for (uint32_t i = 0; i < Hdr->SectionCount; i++) {
        if (secs[i].SectionId == AURA_USBC_SEC_HW_DESC &&
            (secs[i].Flags & AURA_USBC_SEC_FLAG_RAW) != 0u &&
            secs[i].DataSize >= sizeof(*OutDesc) &&
            secs[i].DataOffset <= Hdr->UsedBytes &&
            secs[i].DataSize <= Hdr->UsedBytes - secs[i].DataOffset) {
            RtlCopyMemory(OutDesc, HandoffBase + secs[i].DataOffset, sizeof(*OutDesc));
            if (OutDesc->Version == AURA_USBC_HW_DESC_VERSION) {
                return TRUE;
            }
        }
    }
    return FALSE;
}

static void
ApplyLiveAdtOverlayUsb4(APPLE_USB4_SOC_PROFILE *Prof)
{
    APPLE_ADT_WIN_MAP full;
    APPLE_ADT_USB_TOPOLOGY topo;

    if (!AppleAdtWinMapLive(&full)) {
        return;
    }
    if (AppleAdtQueryUsbTopology(full.Bytes, full.Size, &topo)) {
        if (topo.AopGpioValid && topo.AopGpioPa != 0ULL && topo.AopGpioSize != 0ULL) {
            Prof->FallbackAopGpioPa   = topo.AopGpioPa;
            Prof->FallbackAopGpioSize = (ULONG)topo.AopGpioSize;
        }
        for (uint32_t p = 0; p < APPLE_USB4_MAX_PORTS; p++) {
            if ((topo.LstxPinValidMask & (1u << p)) != 0u) {
                Prof->LstxPins[p] = topo.LstxPins[p];
            }
        }
    }
    AppleAdtWinUnmap(&full);
}

#define APPLE_GPIO_DATA             (1u << 0)
#define APPLE_GPIO_MODE_MASK        (0xFu << 1)
#define APPLE_GPIO_MODE_OUT         (1u << 1)
#define APPLE_GPIO_PERIPH_MASK      (3u << 5)
#define APPLE_GPIO_PERIPH_FUNC1     (1u << 5)
#define APPLE_GPIO_INPUT_ENABLE     (1u << 9)

/* ASC v4 Mailbox (0x401108000) & ACIO SRAM IOVA */
#define ASC_MBOX_A2I_CONTROL        0x110u
#define ASC_MBOX_I2A_CONTROL        0x114u
#define ASC_MBOX_A2I_SEND0          0x800u
#define ASC_MBOX_A2I_SEND1          0x808u
#define ASC_MBOX_I2A_RECV0          0x830u
#define ASC_MBOX_I2A_RECV1          0x838u
#define ASC_MBOX_CTRL_ENABLE        (1u << 0)
#define ASC_MBOX_CTRL_FULL          (1u << 16)
#define ASC_MBOX_CTRL_EMPTY         (1u << 17)

#define ACIO_SRAM_IOVA_BASE         0x10000000ULL

/* RTKit protocol */
#define RTKIT_EP_MGMT               0u
#define RTKIT_EP_CRASHLOG           1u
#define RTKIT_EP_SYSLOG             2u
#define RTKIT_EP_DEBUG              3u
#define RTKIT_EP_IOREPORT           4u
#define RTKIT_EP_OSLOG              8u

#define RTKIT_MGMT_TYPE(m0)         ((uint32_t)(((m0) >> 52) & 0xFFu))
#define RTKIT_MGMT_PREP(t)          (((uint64_t)(t) & 0xFFULL) << 52)
#define RTKIT_MSG_HELLO             1u
#define RTKIT_MSG_HELLO_ACK         2u
#define RTKIT_MSG_START_EP          5u
#define RTKIT_MSG_IOP_PWR_STATE     6u
#define RTKIT_MSG_IOP_PWR_ACK       7u
#define RTKIT_MSG_EPMAP             8u
#define RTKIT_MSG_AP_PWR_STATE      0xBu
#define RTKIT_EPMAP_DONE            (1ULL << 51)
#define RTKIT_EPMAP_REPLY_MORE      (1ULL << 0)
#define RTKIT_START_EP_FLAG         (1ULL << 1)
#define RTKIT_PWR_OFF               0x000u
#define RTKIT_PWR_ON                0x020u
#define RTKIT_PWR_INIT              0x220u

#define RTKIT_BUF_REQ               1u
#define RTKIT_SYSLOG_LOG            5u
#define RTKIT_SYSLOG_INIT           8u
#define RTKIT_OSLOG_INIT            0x10u
#define RTKIT_OSLOG_ACK             0x30u

/* Apple T8110 / T8142 DART v2.4 (0x401A80000) */
#define DART_PARAMS1                0x000u
#define DART_PARAMS2                0x004u
#define DART_PARAMS2_CTC            (1u << 4)
#define DART_PARAMS3                0x008u
#define DART_PARAMS4                0x00Cu
#define DART_TLB_CMD                0x080u
#define DART_TLB_CMD_BUSY           (1u << 31)
#define DART_TLB_CMD_V2             (1u << 15)
#define DART_TLB_CMD_STT            (1u << 13)
#define DART_TLB_CMD_FLUSH_ALL      0u
#define DART_T8110_ERROR            0x100u
#define DART_T8110_ERROR_FLAG       (1u << 31)
#define DART_PROTECT                0x200u
#define DART_UNPROTECT              0x204u
#define DART_CTC_FLUSH              0x600u
#define DART_TLB_BUSY2              0x604u
#define DART_ENABLE_STREAMS         0xC00u
#define DART_DISABLE_STREAMS        0xC20u
#define DART_TCR(sid)               (0x1000u + 4u * (sid))
#define DART_TCR_TRANSLATE          (1u << 0)
#define DART_TCR_BYPASS_DART        (1u << 1)
#define DART_TCR_BYPASS_DAPF        (1u << 2)
#define DART_TCR_FOUR_LEVEL         (1u << 3)
#define DART_TTBR(sid)              (0x1400u + 4u * (sid))
#define DART_TTBR_VALID             (1u << 0)
#define DART_V24_ERR_IRQ_ENABLE     0x4200u
#define DART_V24_ERR_IRQ_STATUS     0x4204u
#define DART_V24_ERR_SID_ENABLE(i)  (0x4220u + 4u * (i))
#define DART_V2_ERROR_MASK          0x4060u

#define DART2_PTE_VALID             1ULL
#define DART2_PTE_PADDR_MASK        0x0000003FFFFFFC00ULL
#define DART2_PTE_SUBPAGE_END       (0xFFFULL << 40)

/* Type-7 NHI (0x401F00000, NO separate PDF window) */
#define NHI_HOP_COUNT               0x00000u
#define NHI_TX_RING_BASE            0x10000u
#define NHI_RX_RING_BASE            0x80000u
#define NHI_RING_STRIDE             0x04000u
#define NHI_IRQ_STATUS              0xD0000u
#define NHI_IRQ_ENABLE              0xD0010u

#define NHI_RING_DESC_LO            0x00u
#define NHI_RING_DESC_HI            0x04u
#define NHI_RING_PROD_CONS          0x08u
#define NHI_RING_SIZE_REG           0x0Cu
#define NHI_RING_OPTIONS            0x10u
#define NHI_RING_PARAM              0x14u /* TX: credits; RX: SOF[31:16]|EOF[15:0] PDF mask */

#define NHI_OPT_VALID               (1u << 31)
#define NHI_OPT_RAW                 (1u << 30)
#define NHI_OPT_E2E_FLOW_CONTROL    (1u << 28)
#define NHI_RX_OPT_E2E_HOP_SHIFT    12u

#define NHI_DESC_OVERRUN            (1u << 24)
#define NHI_DESC_IRQ_EN             (1u << 23) /* RING_DESC_INTERRUPT (0x8 << 20) */
#define NHI_DESC_REQ_STS            (1u << 22) /* RING_DESC_POSTED    (0x4 << 20) */
#define NHI_DESC_COMPLETED          (1u << 21) /* RING_DESC_COMPLETED (0x2 << 20) */
#define NHI_DESC_CRC_ERR            (1u << 20) /* RING_DESC_CRC_ERROR (0x1 << 20) */
#define NHI_DESC_SOF_SHIFT          16u        /* [19:16] SOF PDF */
#define NHI_DESC_EOF_SHIFT          12u        /* [15:12] EOF PDF */

#define TB_TYPE_NHI                 0x000002u

#define TBIP_DATA_RING_HOP          1u
#define TBIP_LOCAL_TX_HOP           8u
#define TBIP_PDF_FRAME_START        1u
#define TBIP_PDF_FRAME_END          2u
#define TBIP_TYPE_LOGIN             0u
#define TBIP_TYPE_LOGIN_RESPONSE    1u
#define TBIP_TYPE_LOGOUT            2u
#define TBIP_TYPE_STATUS            3u
#define TBNET_E2E                   (1u << 0)
#define TBNET_MATCH_FRAGS_ID        (1u << 1)
#define TBNET_64K_FRAMES            (1u << 2)

#pragma pack(push, 1)
typedef struct _TBIP_FRAME_HEADER {
    uint32_t FrameSize;
    uint16_t FrameIndex;
    uint16_t FrameId;
    uint32_t FrameCount;
} TBIP_FRAME_HEADER;
#pragma pack(pop)

#define USB4_PDF_READ               1u
#define USB4_PDF_WRITE              2u
#define USB4_PDF_ERROR              3u
#define USB4_PDF_NOTIFY             4u
#define USB4_PDF_EVENT              5u
#define USB4_PDF_XDOMAIN_REQ        6u
#define USB4_PDF_XDOMAIN_RESP       7u

/* Apple VSE cable info bits (common/linux/drivers/thunderbolt/apple.c) */
#define APPLE_CABLE_PRESENT         (1u << 0)
#define APPLE_CABLE_FLIPPED         (1u << 1)
#define APPLE_CABLE_ACTIVE          (1u << 2)
#define APPLE_CABLE_BIDIR_LSRX      (1u << 3)
#define APPLE_CABLE_20_GBPS         (1u << 4)
#define APPLE_CABLE_LEGACY          (1u << 9)
#define APPLE_CABLE_TBT2_3          (1u << 10)
#define APPLE_CABLE_GEN4            (1u << 11)

/* USB4 Config Space Registers */
#define ADP_CS_1                    0x01u
#define ADP_CS_2                    0x02u
#define ADP_CS_4                    0x04u
#define ADP_CS_4_LCK                (1u << 31)
#define ADP_CAP_LANE                0x01u
#define ADP_CAP_PCIE                0x04u
#define ADP_CAP_USB3                0x04u

#define TB_TYPE_INACTIVE            0x000000u
#define TB_TYPE_PORT                0x000001u
#define TB_TYPE_NHI                 0x000002u
#define TB_TYPE_PCIE_DOWN           0x100101u
#define TB_TYPE_PCIE_UP             0x100102u
#define TB_TYPE_USB3_DOWN           0x200101u
#define TB_TYPE_USB3_UP             0x200102u

#define LANE_ADP_CS_0               0x00u
#define LANE_ADP_CS_1               0x01u
#define LANE_CS0_SUP_SPEED_SHIFT    16u
#define LANE_CS0_SUP_SPEED_GEN4     0x2u
#define LANE_CS1_TARGET_WIDTH_DUAL  (3u << 4)
#define LANE_CS1_TARGET_WIDTH_MASK  (3u << 4)
#define LANE_CS1_LB                 (1u << 15)
#define LANE_CS1_CUR_SPEED_SHIFT    16u
#define LANE_CS1_CUR_SPEED_MASK     0xFu
#define LANE_CS1_CUR_WIDTH_SHIFT    20u
#define LANE_CS1_CUR_WIDTH_MASK     0x3Fu
#define LANE_CS1_STATE_SHIFT        26u
#define LANE_CS1_STATE_MASK         0xFu /* 2 = CL0 */

/* -------------------------------------------------------------------------
 * MMIO & Timing Helpers
 * ------------------------------------------------------------------------- */

static __inline uint32_t RegRead32(volatile uint8_t *Base, ULONG Off)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Base + Off));
}

static __inline void RegWrite32(volatile uint8_t *Base, ULONG Off, uint32_t Val)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(Base + Off), Val);
}

static __inline uint64_t RegRead64(volatile uint8_t *Base, ULONG Off)
{
    return READ_REGISTER_ULONG64((volatile ULONG64 *)(Base + Off));
}

static __inline void RegWrite64(volatile uint8_t *Base, ULONG Off, uint64_t Val)
{
    WRITE_REGISTER_ULONG64((volatile ULONG64 *)(Base + Off), Val);
}

static void DelayUs(ULONG Us)
{
    if (Us >= 1000 && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        LARGE_INTEGER interval;
        interval.QuadPart = -((LONGLONG)Us * 10LL);
        KeDelayExecutionThread(KernelMode, FALSE, &interval);
    } else {
        KeStallExecutionProcessor(Us);
    }
}

static uint64_t NowUs(void)
{
    LARGE_INTEGER freq, cnt;
    cnt = KeQueryPerformanceCounter(&freq);
    if (freq.QuadPart == 0) {
        return 0;
    }
    return (uint64_t)((cnt.QuadPart * 1000000ULL) / (uint64_t)freq.QuadPart);
}

/* Yielding poll wait: uses short KeStallExecutionProcessor only for the first
 * 500 us of a wait, then sleeps 1 ms via KeDelayExecutionThread at PASSIVE_LEVEL
 * so an unplugged or stalled peer never locks a CPU core at 100% spin. */
static void DelayPollUs(ULONG ShortStepUs, uint64_t StartUs)
{
    if (KeGetCurrentIrql() == PASSIVE_LEVEL &&
        (NowUs() - StartUs) >= 500ULL) {
        LARGE_INTEGER interval;
        interval.QuadPart = -10000LL; /* 1 ms */
        KeDelayExecutionThread(KernelMode, FALSE, &interval);
    } else {
        KeStallExecutionProcessor(ShortStepUs);
    }
}

static BOOLEAN PollReg32(volatile uint8_t *Base, ULONG Off, uint32_t Mask, uint32_t Expect, ULONG TimeoutUs)
{
    ULONG elapsed = 0;
    while (elapsed <= TimeoutUs) {
        if ((RegRead32(Base, Off) & Mask) == Expect) {
            return TRUE;
        }
        ULONG step = (TimeoutUs > 2000 && elapsed >= 500) ? 1000u : 50u;
        DelayUs(step);
        elapsed += step;
    }
    return (RegRead32(Base, Off) & Mask) == Expect;
}

static uint32_t ComputeCrc32(const uint8_t *Data, uint32_t Len)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < Len; i++) {
        crc ^= Data[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc >> 1) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
        }
    }
    return ~crc;
}

/* -------------------------------------------------------------------------
 * 'AUCT' Handoff Validation & Dynamic Tunable Application
 * ------------------------------------------------------------------------- */

static NTSTATUS ValidateHandoff(PAPPLE_USB4_DEVICE_CONTEXT Ctx)
{
    Ctx->HandoffValid = FALSE;
    Ctx->Profile = NULL;

    if (!Ctx->HandoffBase || Ctx->HandoffLen < sizeof(AURA_USBC_HANDOFF_HEADER)) {
        return STATUS_DEVICE_DATA_ERROR;
    }
    const AURA_USBC_HANDOFF_HEADER *hdr = (const AURA_USBC_HANDOFF_HEADER *)Ctx->HandoffBase;
    if (hdr->Magic != AURA_USBC_HANDOFF_MAGIC || hdr->Version != AURA_USBC_HANDOFF_VERSION) {
        return STATUS_DEVICE_DATA_ERROR;
    }
    if (hdr->UsedBytes < sizeof(AURA_USBC_HANDOFF_HEADER) || hdr->UsedBytes > Ctx->HandoffLen) {
        return STATUS_DEVICE_DATA_ERROR;
    }
    ULONG secTableEnd = sizeof(AURA_USBC_HANDOFF_HEADER) +
                        hdr->SectionCount * sizeof(AURA_USBC_HANDOFF_SECTION);
    if (secTableEnd > hdr->UsedBytes) {
        return STATUS_DEVICE_DATA_ERROR;
    }

    uint32_t savedCrc = hdr->Crc32;
    uint32_t crc = 0xFFFFFFFFu;
    const uint8_t *bytes = Ctx->HandoffBase;
    const ULONG crcOff = FIELD_OFFSET(AURA_USBC_HANDOFF_HEADER, Crc32);
    for (uint32_t i = 0; i < hdr->UsedBytes; i++) {
        uint8_t byteVal = (i >= crcOff && i < crcOff + 4u) ? 0u : bytes[i];
        crc ^= byteVal;
        for (int b = 0; b < 8; b++) {
            crc = (crc >> 1) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
        }
    }
    crc = ~crc;
    if (crc != savedCrc) {
        USB4_LOG(DPFLTR_ERROR_LEVEL, "AUCT CRC32 mismatch: got 0x%08x expected 0x%08x\n", crc, savedCrc);
        return STATUS_DEVICE_DATA_ERROR;
    }

    AURA_USBC_ADT_HW_DESC hwDesc;
    BOOLEAN hasHwDesc = FindUsb4HandoffHwDesc(Ctx->HandoffBase, hdr, &hwDesc);
    const APPLE_USB4_SOC_PROFILE *baseProf =
        AppleUsb4SelectProfile(hdr->ChipId, hasHwDesc ? &hwDesc : NULL);
    if (baseProf == NULL) {
        USB4_LOG(DPFLTR_ERROR_LEVEL, "AUCT handoff has unsupported chip=0x%x\n", hdr->ChipId);
        return STATUS_NOT_SUPPORTED;
    }

    Ctx->RuntimeProfile = *baseProf;
    Ctx->RuntimeProfile.ChipId = hdr->ChipId;
    if (hasHwDesc) {
        Ctx->RuntimeProfile.HasAcioV1Layout =
            ((hwDesc.Flags & AURA_USBC_HW_DESC_FLAG_ACIO_V1) != 0u) ? TRUE : FALSE;
        Ctx->RuntimeProfile.HasAopGpioInCrs =
            ((hwDesc.Flags & AURA_USBC_HW_DESC_FLAG_HAS_AOP_CRS) != 0u) ? TRUE : FALSE;
        if (hwDesc.AopGpioPa != 0ULL && hwDesc.AopGpioSize != 0u) {
            Ctx->RuntimeProfile.FallbackAopGpioPa   = hwDesc.AopGpioPa;
            Ctx->RuntimeProfile.FallbackAopGpioSize = hwDesc.AopGpioSize;
        }
        for (uint32_t p = 0; p < APPLE_USB4_MAX_PORTS; p++) {
            if (hwDesc.LstxPins[p] != 0xFFFFFFFFu) {
                Ctx->RuntimeProfile.LstxPins[p] = hwDesc.LstxPins[p];
            }
        }
        if ((hwDesc.Flags & AURA_USBC_HW_DESC_FLAG_PMGR_LAYOUT) != 0u &&
            hwDesc.PmgrPortStride != 0u) {
            Ctx->RuntimeProfile.PmgrPortStride   = hwDesc.PmgrPortStride;
            Ctx->RuntimeProfile.PmgrCioSubOff    = hwDesc.PmgrCioSubOff;
            Ctx->RuntimeProfile.PmgrPcieSubOff   = hwDesc.PmgrPcieSubOff;
            Ctx->RuntimeProfile.PmgrCioUsbSubOff = hwDesc.PmgrCioUsbSubOff;
            for (uint32_t p = 0; p < APPLE_USB4_MAX_PORTS; p++) {
                Ctx->RuntimeProfile.PmgrPortSlot[p] = hwDesc.PmgrPortSlot[p];
            }
        }
        if ((hwDesc.Flags & AURA_USBC_HW_DESC_FLAG_CIO_RESET) != 0u &&
            hwDesc.CioReqStride != 0u) {
            Ctx->RuntimeProfile.CioResetReg    = hwDesc.CioResetReg;
            Ctx->RuntimeProfile.CioReqStride   = hwDesc.CioReqStride;
            Ctx->RuntimeProfile.CioBusyBaseBit = hwDesc.CioBusyBaseBit;
            Ctx->RuntimeProfile.CioBusyStride  = hwDesc.CioBusyStride;
            Ctx->RuntimeProfile.CioPreBusyMask = hwDesc.CioPreBusyMask;
        }
    } else {
        ApplyLiveAdtOverlayUsb4(&Ctx->RuntimeProfile);
    }
    Ctx->Profile = &Ctx->RuntimeProfile;

    Ctx->ChipId = hdr->ChipId;
    Ctx->BoardId = hdr->BoardId;
    Ctx->GuestPortMask = hdr->GuestPortMask;
    Ctx->ProxyUsb4PortMask = hdr->ProxyUsb4PortMask & hdr->GuestPortMask;
    Ctx->HandoffSections = hdr->SectionCount;
    Ctx->HandoffValid = TRUE;

    (void)apple_usb4_extract_pcie_policy(Ctx->HandoffBase, (uint32_t)Ctx->HandoffLen,
                                         Ctx->ChipId, &Ctx->PciePolicy,
                                         &Ctx->PciePolicyFromHandoff);
    USB4_LOG(DPFLTR_INFO_LEVEL,
             "PCIe/eGPU policy (%s): iommu=%u rebar=%u dram=0x%llx+0x%llx p0_mmio64=0x%llx+0x%llx\n",
             Ctx->PciePolicyFromHandoff ? "AUCT" : "default",
             (unsigned)Ctx->PciePolicy.IommuMode,
             (unsigned)Ctx->PciePolicy.ResizableBarEnable,
             (unsigned long long)Ctx->PciePolicy.DramBase,
             (unsigned long long)Ctx->PciePolicy.DramSize,
             (unsigned long long)Ctx->PciePolicy.Ports[0].Mmio64Base,
             (unsigned long long)Ctx->PciePolicy.Ports[0].Mmio64Size);
    return STATUS_SUCCESS;
}

static ULONG ApplyHandoffSection(
    PAPPLE_USB4_DEVICE_CONTEXT Ctx,
    uint16_t SectionId,
    uint16_t PortIndex,
    volatile uint8_t *TargetBase,
    ULONG TargetLen
)
{
    if (!Ctx->HandoffValid || !TargetBase) {
        return 0;
    }
    const AURA_USBC_HANDOFF_HEADER *hdr = (const AURA_USBC_HANDOFF_HEADER *)Ctx->HandoffBase;
    const AURA_USBC_HANDOFF_SECTION *secs =
        (const AURA_USBC_HANDOFF_SECTION *)(Ctx->HandoffBase + sizeof(AURA_USBC_HANDOFF_HEADER));

    ULONG applied = 0;
    for (uint32_t i = 0; i < hdr->SectionCount; i++) {
        if (secs[i].SectionId != SectionId || secs[i].PortIndex != PortIndex) {
            continue;
        }
        if ((secs[i].Flags & AURA_USBC_SEC_FLAG_RAW) != 0) {
            continue;
        }
        if (secs[i].DataOffset + secs[i].DataSize > hdr->UsedBytes) {
            continue;
        }
        const AURA_USBC_TUNABLE_TRIPLE *triples =
            (const AURA_USBC_TUNABLE_TRIPLE *)(Ctx->HandoffBase + secs[i].DataOffset);
        uint32_t count = secs[i].DataSize / sizeof(AURA_USBC_TUNABLE_TRIPLE);
        for (uint32_t j = 0; j < count; j++) {
            uint32_t off = triples[j].Offset;
            if ((off & 3u) != 0 || off + 4u > TargetLen) {
                continue;
            }
            uint32_t v = RegRead32(TargetBase, off);
            v = (v & ~triples[j].Mask) | (triples[j].Value & triples[j].Mask);
            RegWrite32(TargetBase, off, v);
            applied++;
        }
    }
    return applied;
}

static uint32_t GetHandoffRawSectionSize(
    PAPPLE_USB4_DEVICE_CONTEXT Ctx,
    uint16_t SectionId,
    uint16_t PortIndex
)
{
    if (!Ctx->HandoffValid) {
        return 0;
    }
    const AURA_USBC_HANDOFF_HEADER *hdr = (const AURA_USBC_HANDOFF_HEADER *)Ctx->HandoffBase;
    const AURA_USBC_HANDOFF_SECTION *secs =
        (const AURA_USBC_HANDOFF_SECTION *)(Ctx->HandoffBase + sizeof(AURA_USBC_HANDOFF_HEADER));
    for (uint32_t i = 0; i < hdr->SectionCount; i++) {
        if (secs[i].SectionId == SectionId && secs[i].PortIndex == PortIndex) {
            return secs[i].DataSize;
        }
    }
    return 0;
}

/* -------------------------------------------------------------------------
 * Kernel-mode IPC with AppleTypeC.sys (\Device\AppleTypeC)
 * ------------------------------------------------------------------------- */

static NTSTATUS QueryTypecStatus(APPLE_TYPEC_STATUS_RESPONSE *OutStatus)
{
    UNICODE_STRING devName;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE hFile = NULL;

    RtlInitUnicodeString(&devName, APPLE_TYPEC_NT_DEVICE_NAME);
    InitializeObjectAttributes(&oa, &devName, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    NTSTATUS st = ZwCreateFile(&hFile, GENERIC_READ | GENERIC_WRITE, &oa, &iosb, NULL,
                               FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    RtlZeroMemory(OutStatus, sizeof(*OutStatus));
    st = ZwDeviceIoControlFile(hFile, NULL, NULL, NULL, &iosb,
                               IOCTL_APPLE_TYPEC_GET_STATUS,
                               NULL, 0, OutStatus, sizeof(*OutStatus));
    ZwClose(hFile);
    return st;
}

static NTSTATUS SetTypecPipeTarget(uint32_t PortIndex, uint32_t PipeTarget)
{
    UNICODE_STRING devName;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE hFile = NULL;

    RtlInitUnicodeString(&devName, APPLE_TYPEC_NT_DEVICE_NAME);
    InitializeObjectAttributes(&oa, &devName, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    NTSTATUS st = ZwCreateFile(&hFile, GENERIC_READ | GENERIC_WRITE, &oa, &iosb, NULL,
                               FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    APPLE_TYPEC_PIPE_REQUEST req;
    req.PortIndex = PortIndex;
    req.PipeTarget = PipeTarget;
    st = ZwDeviceIoControlFile(hFile, NULL, NULL, NULL, &iosb,
                               IOCTL_APPLE_TYPEC_SET_PIPE,
                               &req, sizeof(req), NULL, 0);
    ZwClose(hFile);
    return st;
}

static NTSTATUS NotifyTypecDpTunnel(
    uint32_t PortIndex,
    BOOLEAN Connected,
    uint32_t DpInIndex,
    uint32_t MaxLinkRateMbps,
    uint32_t MaxLanes,
    BOOLEAN HpdLevel
)
{
    UNICODE_STRING devName;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE hFile = NULL;

    RtlInitUnicodeString(&devName, APPLE_TYPEC_NT_DEVICE_NAME);
    InitializeObjectAttributes(&oa, &devName, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    NTSTATUS st = ZwCreateFile(&hFile, GENERIC_READ | GENERIC_WRITE, &oa, &iosb, NULL,
                               FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    APPLE_TYPEC_DP_TUNNEL_NOTIFY_REQUEST req;
    RtlZeroMemory(&req, sizeof(req));
    req.PortIndex       = PortIndex;
    req.Connected       = Connected ? 1u : 0u;
    req.DpInIndex       = DpInIndex;
    req.MaxLinkRateMbps = MaxLinkRateMbps;
    req.MaxLanes        = MaxLanes;
    req.HpdLevel        = HpdLevel ? 1u : 0u;
    st = ZwDeviceIoControlFile(hFile, NULL, NULL, NULL, &iosb,
                               IOCTL_APPLE_TYPEC_DP_TUNNEL_NOTIFY,
                               &req, sizeof(req), NULL, 0);
    ZwClose(hFile);
    return st;
}

/* -------------------------------------------------------------------------
 * PMGR & T8142 CIO Reset Control
 * ------------------------------------------------------------------------- */

static BOOLEAN PmgrSetState(volatile uint8_t *Base, ULONG Off, uint32_t Target)
{
    uint32_t v = RegRead32(Base, Off);
    /* Clear AUTO_PM_EN (BIT28) and sticky gate bits (BIT8|BIT9) like Aura pmgr.c */
    v = (v & ~(PMGR_PS_TARGET_MASK | (1u << 28) | (1u << 8) | (1u << 9))) |
        (Target & PMGR_PS_TARGET_MASK);
    RegWrite32(Base, Off, v);
    return PollReg32(Base, Off, PMGR_PS_ACTUAL_MASK, (Target << PMGR_PS_ACTUAL_SHIFT) & PMGR_PS_ACTUAL_MASK, 20000);
}

static NTSTATUS AcioPowerUp(PAPPLE_USB4_DEVICE_CONTEXT Ctx, PAPPLE_USB4_PORT_STATE Port)
{
    const APPLE_USB4_SOC_PROFILE *prof = Ctx->Profile;
    if (prof->IsT6050Pmgr) {
        uint32_t p = (Port->PortIndex < 4u) ? Port->PortIndex : 0u;
        /* Order: AUSS -> ATC{p}_CIO -> ATC{p}_CIO_PCIE -> ATC{p}_CIO_USB -> ATC{p}_CIO_AUSS -> ATC{p}_PCIE */
        if (!PmgrSetState(Ctx->PmgrCioBase, kT6050PmgrCioAussBaseOff, PMGR_PS_ACTIVE)) {
            return STATUS_IO_TIMEOUT;
        }
        if (!PmgrSetState(Ctx->PmgrCioBase, kT6050PmgrCioOff[p], PMGR_PS_ACTIVE)) {
            return STATUS_IO_TIMEOUT;
        }
        if (!PmgrSetState(Ctx->PmgrCioSubBase, kT6050PmgrCioPcieOff[p], PMGR_PS_ACTIVE)) {
            return STATUS_IO_TIMEOUT;
        }
        if (!PmgrSetState(Ctx->PmgrCioSubBase, kT6050PmgrCioUsbOff[p], PMGR_PS_ACTIVE)) {
            return STATUS_IO_TIMEOUT;
        }
        if (!PmgrSetState(Ctx->PmgrCioSubBase, kT6050PmgrCioAussOff[p], PMGR_PS_ACTIVE)) {
            return STATUS_IO_TIMEOUT;
        }
        (void)PmgrSetState(Ctx->PmgrCioBase, kT6050PmgrPcieOff[p], PMGR_PS_ACTIVE);
        Port->Powered = TRUE;
        return STATUS_SUCCESS;
    }

    uint32_t slot    = (Port->PortIndex < APPLE_USB4_MAX_PORTS) ? prof->PmgrPortSlot[Port->PortIndex] : Port->PortIndex;
    ULONG stride     = (prof->PmgrPortStride != 0u) ? prof->PmgrPortStride : 0x10u;
    ULONG cioOff     = slot * stride + prof->PmgrCioSubOff;  /* ATC{p}_CIO */
    ULONG pcieOff    = slot * stride + prof->PmgrPcieSubOff; /* ATC{p}_PCIE */
    ULONG cioPcieOff = slot * stride + 0x00u;                /* ATC{p}_CIO_PCIE */
    ULONG cioUsbOff  = slot * stride + prof->PmgrCioUsbSubOff; /* ATC{p}_CIO_USB */

    if (!PmgrSetState(Ctx->PmgrCioBase, cioOff, PMGR_PS_ACTIVE)) {
        return STATUS_IO_TIMEOUT;
    }
    if (!PmgrSetState(Ctx->PmgrCioSubBase, cioPcieOff, PMGR_PS_ACTIVE)) {
        return STATUS_IO_TIMEOUT;
    }
    if (!PmgrSetState(Ctx->PmgrCioSubBase, cioUsbOff, PMGR_PS_ACTIVE)) {
        return STATUS_IO_TIMEOUT;
    }
    (void)PmgrSetState(Ctx->PmgrCioBase, pcieOff, PMGR_PS_ACTIVE);
    Port->Powered = TRUE;
    return STATUS_SUCCESS;
}

static void AcioPowerDown(PAPPLE_USB4_DEVICE_CONTEXT Ctx, PAPPLE_USB4_PORT_STATE Port)
{
    if (!Port->Powered) {
        return;
    }
    const APPLE_USB4_SOC_PROFILE *prof = Ctx->Profile;
    if (prof->IsT6050Pmgr) {
        uint32_t p = (Port->PortIndex < 4u) ? Port->PortIndex : 0u;
        (void)PmgrSetState(Ctx->PmgrCioBase, kT6050PmgrPcieOff[p], PMGR_PS_OFF);
        (void)PmgrSetState(Ctx->PmgrCioSubBase, kT6050PmgrCioAussOff[p], PMGR_PS_OFF);
        (void)PmgrSetState(Ctx->PmgrCioSubBase, kT6050PmgrCioUsbOff[p], PMGR_PS_OFF);
        (void)PmgrSetState(Ctx->PmgrCioSubBase, kT6050PmgrCioPcieOff[p], PMGR_PS_OFF);
        (void)PmgrSetState(Ctx->PmgrCioBase, kT6050PmgrCioOff[p], PMGR_PS_OFF);
        Port->CioResetDone = FALSE;
        Port->CpuRunning = FALSE;
        Port->Powered = FALSE;
        return;
    }

    uint32_t slot    = (Port->PortIndex < APPLE_USB4_MAX_PORTS) ? prof->PmgrPortSlot[Port->PortIndex] : Port->PortIndex;
    ULONG stride     = (prof->PmgrPortStride != 0u) ? prof->PmgrPortStride : 0x10u;
    ULONG cioOff     = slot * stride + prof->PmgrCioSubOff;
    ULONG pcieOff    = slot * stride + prof->PmgrPcieSubOff;
    ULONG cioPcieOff = slot * stride + 0x00u;
    ULONG cioUsbOff  = slot * stride + prof->PmgrCioUsbSubOff;

    if (Port->ApciecIntr2Axi != NULL && Port->CioResetDone) {
        RegWrite32(Port->ApciecIntr2Axi, APCIEC_INTR2AXI_CTRL, 0u);
        KeMemoryBarrier();
    }

    (void)PmgrSetState(Ctx->PmgrCioBase, pcieOff, PMGR_PS_OFF);
    (void)PmgrSetState(Ctx->PmgrCioSubBase, cioUsbOff, PMGR_PS_OFF);
    (void)PmgrSetState(Ctx->PmgrCioSubBase, cioPcieOff, PMGR_PS_OFF);
    (void)PmgrSetState(Ctx->PmgrCioBase, cioOff, PMGR_PS_OFF);
    Port->CioResetDone = FALSE;
    Port->Powered = FALSE;
}

static NTSTATUS AcioCioResetDeassert(PAPPLE_USB4_DEVICE_CONTEXT Ctx, uint32_t PortIndex)
{
    const APPLE_USB4_SOC_PROFILE *prof = Ctx->Profile;
    uint32_t reqBit  = 1u << (prof->CioReqStride * PortIndex);
    uint32_t busyBit = 1u << (prof->CioBusyBaseBit + prof->CioBusyStride * PortIndex);

    if (prof->CioResetTwoPhase) {
        /* Two-phase T6050 CIO reset (192 ms): poll idle, write req, wait done asserted, then req|done clear. */
        uint32_t bothMask = reqBit | busyBit;
        if (!PollReg32(Ctx->CioResetBase, prof->CioResetReg, bothMask, 0u, T6050_CIO_RESET_TIMEOUT_US)) {
            USB4_LOG(DPFLTR_ERROR_LEVEL, "port%u: T6050 CIO reset busy before request (0x%08x)\n",
                     PortIndex, RegRead32(Ctx->CioResetBase, prof->CioResetReg));
            return STATUS_IO_TIMEOUT;
        }
        RegWrite32(Ctx->CioResetBase, prof->CioResetReg, reqBit);
        if (!PollReg32(Ctx->CioResetBase, prof->CioResetReg, busyBit, busyBit, T6050_CIO_RESET_TIMEOUT_US)) {
            USB4_LOG(DPFLTR_ERROR_LEVEL, "port%u: T6050 CIO reset done-assert timeout (0x%08x)\n",
                     PortIndex, RegRead32(Ctx->CioResetBase, prof->CioResetReg));
            return STATUS_IO_TIMEOUT;
        }
        if (!PollReg32(Ctx->CioResetBase, prof->CioResetReg, bothMask, 0u, T6050_CIO_RESET_TIMEOUT_US)) {
            USB4_LOG(DPFLTR_ERROR_LEVEL, "port%u: T6050 CIO reset clear timeout (0x%08x)\n",
                     PortIndex, RegRead32(Ctx->CioResetBase, prof->CioResetReg));
            return STATUS_IO_TIMEOUT;
        }
        return STATUS_SUCCESS;
    }

    uint32_t preMask = (prof->CioPreBusyMask != 0u) ? prof->CioPreBusyMask : busyBit;

    if (!PollReg32(Ctx->CioResetBase, prof->CioResetReg, preMask, 0, 100000)) {
        if (prof->CioPreBusyMask != 0u) {
            USB4_LOG(DPFLTR_ERROR_LEVEL, "port%u: CIO reset busy before request (0x%08x)\n",
                     PortIndex, RegRead32(Ctx->CioResetBase, prof->CioResetReg));
            return STATUS_IO_TIMEOUT;
        }
        USB4_LOG(DPFLTR_WARNING_LEVEL, "port%u: CIO reset busy before request (0x%08x)\n",
                 PortIndex, RegRead32(Ctx->CioResetBase, prof->CioResetReg));
    }
    RegWrite32(Ctx->CioResetBase, prof->CioResetReg, reqBit);
    if (!PollReg32(Ctx->CioResetBase, prof->CioResetReg, busyBit, 0, 100000)) {
        USB4_LOG(DPFLTR_ERROR_LEVEL, "port%u: CIO reset busy timeout (0x%08x)\n",
                 PortIndex, RegRead32(Ctx->CioResetBase, prof->CioResetReg));
        return STATUS_IO_TIMEOUT;
    }
    return STATUS_SUCCESS;
}

/* -------------------------------------------------------------------------
 * ASC v4 Mailbox & RTKit Boot (acio-cpuN)
 * ------------------------------------------------------------------------- */

static BOOLEAN AscSend(PAPPLE_USB4_PORT_STATE Port, uint64_t Msg0, uint32_t Ep)
{
    if (!PollReg32(Port->Mbox, ASC_MBOX_A2I_CONTROL, ASC_MBOX_CTRL_FULL, 0, 200000)) {
        return FALSE;
    }
    RegWrite64(Port->Mbox, ASC_MBOX_A2I_SEND0, Msg0);
    RegWrite64(Port->Mbox, ASC_MBOX_A2I_SEND1, (uint64_t)Ep);
    return TRUE;
}

static BOOLEAN AscRecvNow(PAPPLE_USB4_PORT_STATE Port, uint64_t *OutMsg0, uint32_t *OutEp)
{
    if ((RegRead32(Port->Mbox, ASC_MBOX_I2A_CONTROL) & ASC_MBOX_CTRL_EMPTY) != 0) {
        return FALSE;
    }
    *OutMsg0 = RegRead64(Port->Mbox, ASC_MBOX_I2A_RECV0);
    *OutEp = (uint32_t)(RegRead64(Port->Mbox, ASC_MBOX_I2A_RECV1) & 0xFFu);
    return TRUE;
}

static BOOLEAN AscRecvTimeout(PAPPLE_USB4_PORT_STATE Port, uint64_t *OutMsg0, uint32_t *OutEp, ULONG TimeoutUs)
{
    ULONG elapsed = 0;
    while (elapsed <= TimeoutUs) {
        if (AscRecvNow(Port, OutMsg0, OutEp)) {
            return TRUE;
        }
        ULONG step = (elapsed >= 2000) ? 1000u : 50u;
        DelayUs(step);
        elapsed += step;
    }
    return AscRecvNow(Port, OutMsg0, OutEp);
}

static void RtkitHandleSystemMessage(PAPPLE_USB4_PORT_STATE Port, uint32_t Ep, uint64_t Msg0)
{
    uint32_t mtype = RTKIT_MGMT_TYPE(Msg0);

    if (Ep == RTKIT_EP_SYSLOG) {
        if (mtype == RTKIT_BUF_REQ) {
            uint64_t iova = Msg0 & 0x3FFFFFFFFFFULL;
            if (iova >= ACIO_SRAM_IOVA_BASE && iova < ACIO_SRAM_IOVA_BASE + Port->SramLen) {
                (void)AscSend(Port, Msg0, Ep);
            } else {
                USB4_LOG(DPFLTR_WARNING_LEVEL, "port%u: syslog buf req outside SRAM iova=0x%llx\n",
                         Port->PortIndex, iova);
            }
        } else if (mtype == RTKIT_SYSLOG_INIT || mtype == RTKIT_SYSLOG_LOG) {
            (void)AscSend(Port, Msg0, Ep);
        }
    } else if (Ep == RTKIT_EP_CRASHLOG || Ep == RTKIT_EP_IOREPORT) {
        if (mtype == RTKIT_BUF_REQ) {
            (void)AscSend(Port, Msg0, Ep);
        } else if (Ep == RTKIT_EP_IOREPORT && mtype == 8u) {
            (void)AscSend(Port, Msg0, Ep);
        }
    } else if (Ep == RTKIT_EP_OSLOG) {
        uint32_t osType = (uint32_t)((Msg0 >> 56) & 0xFFu);
        if (osType == 1u) { /* OSLOG_TYPE_BUFFER_REQUEST */
            (void)AscSend(Port, Msg0, Ep);
        } else if (mtype == RTKIT_OSLOG_INIT) {
            uint64_t ack = (Msg0 & ~(0xFFULL << 52)) | RTKIT_MGMT_PREP(RTKIT_OSLOG_ACK);
            (void)AscSend(Port, ack, Ep);
        }
    }
}

static void RtkitDrainMailbox(PAPPLE_USB4_PORT_STATE Port)
{
    if (!Port->RtkitActive || !Port->Mbox) {
        return;
    }
    uint64_t m0;
    uint32_t ep;
    for (int i = 0; i < 64 && AscRecvNow(Port, &m0, &ep); i++) {
        if (ep != RTKIT_EP_MGMT) {
            RtkitHandleSystemMessage(Port, ep, m0);
        }
    }
}

static NTSTATUS AcioRtkitBoot(PAPPLE_USB4_PORT_STATE Port)
{
    uint32_t ctrl = RegRead32(Port->Mbox, ASC_MBOX_I2A_CONTROL);
    RegWrite32(Port->Mbox, ASC_MBOX_I2A_CONTROL, ctrl | ASC_MBOX_CTRL_ENABLE);
    ctrl = RegRead32(Port->Mbox, ASC_MBOX_A2I_CONTROL);
    RegWrite32(Port->Mbox, ASC_MBOX_A2I_CONTROL, ctrl | ASC_MBOX_CTRL_ENABLE);

    /* Kick IOP with RTKIT_PWR_INIT (0x220) */
    if (!AscSend(Port, RTKIT_MGMT_PREP(RTKIT_MSG_IOP_PWR_STATE) | RTKIT_PWR_INIT, RTKIT_EP_MGMT)) {
        return STATUS_IO_TIMEOUT;
    }

    /* Wait for HELLO */
    uint64_t m0 = 0;
    uint32_t ep = 0;
    uint32_t gotHello = 0;
    for (int tries = 0; tries < 32; tries++) {
        if (!AscRecvTimeout(Port, &m0, &ep, 1000000)) {
            USB4_LOG(DPFLTR_ERROR_LEVEL, "port%u: RTKit HELLO timeout\n", Port->PortIndex);
            return STATUS_IO_TIMEOUT;
        }
        if (ep == RTKIT_EP_MGMT && RTKIT_MGMT_TYPE(m0) == RTKIT_MSG_HELLO) {
            gotHello = 1;
            break;
        }
    }
    if (!gotHello) {
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    uint32_t minVer = (uint32_t)(m0 & 0xFFFFu);
    uint32_t maxVer = (uint32_t)((m0 >> 16) & 0xFFFFu);
    uint32_t wantVer = (maxVer < 12u) ? maxVer : 12u;
    if (wantVer < 11u || minVer > 12u) {
        USB4_LOG(DPFLTR_ERROR_LEVEL, "port%u: unsupported RTKit versions [%u,%u]\n",
                 Port->PortIndex, minVer, maxVer);
        return STATUS_NOT_SUPPORTED;
    }
    Port->RtkitVersion = wantVer;

    uint64_t ack = RTKIT_MGMT_PREP(RTKIT_MSG_HELLO_ACK) |
                   ((uint64_t)wantVer << 16) | (uint64_t)wantVer;
    if (!AscSend(Port, ack, RTKIT_EP_MGMT)) {
        return STATUS_IO_TIMEOUT;
    }

    /* Receive EPMAP */
    uint32_t sysMask = 0;
    BOOLEAN gotEpmap = FALSE;
    for (int tries = 0; tries < 16 && !gotEpmap; tries++) {
        if (!AscRecvTimeout(Port, &m0, &ep, 1000000)) {
            return STATUS_IO_TIMEOUT;
        }
        if (ep != RTKIT_EP_MGMT || RTKIT_MGMT_TYPE(m0) != RTKIT_MSG_EPMAP) {
            continue;
        }
        uint32_t base = (uint32_t)((m0 >> 32) & 0x7u);
        uint32_t bitmap = (uint32_t)(m0 & 0xFFFFFFFFu);
        if (base == 0) {
            sysMask |= bitmap;
        }
        if ((m0 & RTKIT_EPMAP_DONE) != 0) {
            gotEpmap = TRUE;
        }
        uint64_t reply = RTKIT_MGMT_PREP(RTKIT_MSG_EPMAP) |
                         ((uint64_t)base << 32) |
                         (gotEpmap ? RTKIT_EPMAP_DONE : RTKIT_EPMAP_REPLY_MORE);
        if (!AscSend(Port, reply, RTKIT_EP_MGMT)) {
            return STATUS_IO_TIMEOUT;
        }
    }
    if (!gotEpmap) {
        return STATUS_IO_TIMEOUT;
    }

    /* Start system endpoints advertised in EPMAP */
    static const uint32_t sysEps[] = {
        RTKIT_EP_DEBUG, RTKIT_EP_CRASHLOG, RTKIT_EP_SYSLOG, RTKIT_EP_IOREPORT, RTKIT_EP_OSLOG
    };
    for (ULONG i = 0; i < ARRAYSIZE(sysEps); i++) {
        if ((sysMask & (1u << sysEps[i])) != 0) {
            uint64_t startMsg = RTKIT_MGMT_PREP(RTKIT_MSG_START_EP) |
                                ((uint64_t)sysEps[i] << 32) | RTKIT_START_EP_FLAG;
            if (!AscSend(Port, startMsg, RTKIT_EP_MGMT)) {
                return STATUS_IO_TIMEOUT;
            }
        }
    }

    /* Wait for IOP_PWR_ACK == RTKIT_PWR_ON (0x20), servicing system buffer requests */
    BOOLEAN iopReady = FALSE;
    uint64_t deadline = NowUs() + 2000000ULL;
    while (NowUs() < deadline) {
        if (!AscRecvTimeout(Port, &m0, &ep, 50000)) {
            continue;
        }
        if (ep == RTKIT_EP_MGMT) {
            uint32_t mt = RTKIT_MGMT_TYPE(m0);
            if (mt == RTKIT_MSG_IOP_PWR_ACK && (m0 & 0xFFFFu) == RTKIT_PWR_ON) {
                iopReady = TRUE;
                break;
            }
        } else {
            RtkitHandleSystemMessage(Port, ep, m0);
        }
    }
    if (!iopReady) {
        USB4_LOG(DPFLTR_ERROR_LEVEL, "port%u: RTKit IOP power-on timeout\n", Port->PortIndex);
        return STATUS_IO_TIMEOUT;
    }

    /* Send AP_PWR_STATE = ON (enables firmware syslog & completes boot) */
    (void)AscSend(Port, RTKIT_MGMT_PREP(RTKIT_MSG_AP_PWR_STATE) | RTKIT_PWR_ON, RTKIT_EP_MGMT);
    deadline = NowUs() + 200000ULL;
    while (NowUs() < deadline) {
        if (!AscRecvTimeout(Port, &m0, &ep, 20000)) {
            break;
        }
        if (ep == RTKIT_EP_MGMT && RTKIT_MGMT_TYPE(m0) == RTKIT_MSG_AP_PWR_STATE) {
            break;
        }
        if (ep != RTKIT_EP_MGMT) {
            RtkitHandleSystemMessage(Port, ep, m0);
        }
    }

    Port->RtkitActive = TRUE;
    USB4_LOG(DPFLTR_INFO_LEVEL, "port%u: RTKit v%u booted cleanly (sysMask=0x%x)\n",
             Port->PortIndex, Port->RtkitVersion, sysMask);
    return STATUS_SUCCESS;
}

static void AcioRtkitShutdown(PAPPLE_USB4_PORT_STATE Port)
{
    if (!Port->RtkitActive || !Port->Mbox) {
        Port->RtkitActive = FALSE;
        return;
    }
    if (AscSend(Port, RTKIT_MGMT_PREP(RTKIT_MSG_IOP_PWR_STATE) | RTKIT_PWR_OFF, RTKIT_EP_MGMT)) {
        uint64_t deadline = NowUs() + 200000ULL;
        uint64_t m0 = 0;
        uint32_t ep = 0;
        while (NowUs() < deadline) {
            if (!AscRecvTimeout(Port, &m0, &ep, 20000u)) {
                break;
            }
            if (ep == RTKIT_EP_MGMT &&
                RTKIT_MGMT_TYPE(m0) == RTKIT_MSG_IOP_PWR_ACK &&
                (m0 & 0xFFFFu) == RTKIT_PWR_OFF) {
                break;
            }
            if (ep != RTKIT_EP_MGMT) {
                RtkitHandleSystemMessage(Port, ep, m0);
            }
        }
    }
    Port->RtkitActive = FALSE;
}

/* -------------------------------------------------------------------------
 * Apple DART v2.4 (dart,t8110) IOMMU for NHI Ring DMA
 * ------------------------------------------------------------------------- */

static NTSTATUS AcioDartAllocate(PAPPLE_USB4_PORT_STATE Port)
{
    if (Port->Dart.Allocated) {
        return STATUS_SUCCESS;
    }

    /* Windows ARM64 PAGE_SIZE is 4 KiB, whereas Apple DART requires strict 16 KiB (0x4000)
     * physical alignment for TTBR, L1/L2/L3 tables, and mapped DMA pages. Allocate one
     * contiguous block with 16 KiB padding and align UP to 0x4000. */
    const SIZE_T totalPages = 3u + USB4_DMA_POOL_PAGES;
    const SIZE_T allocBytes = (totalPages + 1u) * USB4_DART_PAGE_SIZE;
    PHYSICAL_ADDRESS low, high, boundary;
    low.QuadPart = 0;
    high.QuadPart = 0x3FFFFFFFFFFLL; /* 42-bit PA limit */
    boundary.QuadPart = 0;

    void *raw = MmAllocateContiguousMemorySpecifyCache(allocBytes, low, high, boundary, MmCached);
    if (!raw) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(raw, allocBytes);

    PHYSICAL_ADDRESS rawPa = MmGetPhysicalAddress(raw);
    uint64_t alignedPa = ((uint64_t)rawPa.QuadPart + (USB4_DART_PAGE_SIZE - 1ULL)) &
                         ~((uint64_t)USB4_DART_PAGE_SIZE - 1ULL);
    SIZE_T delta = (SIZE_T)(alignedPa - (uint64_t)rawPa.QuadPart);
    uint8_t *baseVa = (uint8_t *)raw + delta;

    Port->Dart.RawAlloc = raw;
    Port->Dart.L1Virt = (uint64_t *)(baseVa + 0u * USB4_DART_PAGE_SIZE);
    Port->Dart.L1Phys.QuadPart = (LONGLONG)(alignedPa + 0ULL * USB4_DART_PAGE_SIZE);
    Port->Dart.L2Virt = (uint64_t *)(baseVa + 1u * USB4_DART_PAGE_SIZE);
    Port->Dart.L2Phys.QuadPart = (LONGLONG)(alignedPa + 1ULL * USB4_DART_PAGE_SIZE);
    Port->Dart.L3Virt = (uint64_t *)(baseVa + 2u * USB4_DART_PAGE_SIZE);
    Port->Dart.L3Phys.QuadPart = (LONGLONG)(alignedPa + 2ULL * USB4_DART_PAGE_SIZE);
    Port->Dart.DmaPoolVirt = baseVa + 3u * USB4_DART_PAGE_SIZE;
    Port->Dart.DmaPoolPhys.QuadPart = (LONGLONG)(alignedPa + 3ULL * USB4_DART_PAGE_SIZE);

    /* Partition 2144 KiB DMA pool (134 * 16 KiB pages, all in single L3 table):
     *   +0x00000: Ring 0 TX descriptors (16 * 16B)
     *   +0x01000: Ring 0 RX descriptors (17 * 16B)
     *   +0x04000: Ring 0 TX frame buffers (16 * 256B)
     *   +0x08000: Ring 0 RX frame buffers (17 * 256B)
     *   +0x10000: Ring 1 TX descriptors (256 * 16B = 4 KiB)
     *   +0x12000: Ring 1 RX descriptors (256 * 16B = 4 KiB)
     *   +0x14000: Ring 1 TX data buffers (256 * 4096B = 1 MiB)
     *   +0x114000: Ring 1 RX data buffers (256 * 4096B = 1 MiB)
     */
    Port->TxRing         = (USB4_NHI_DESC *)(Port->Dart.DmaPoolVirt + 0x0000u);
    Port->TxRingIova     = USB4_DMA_IOVA_BASE + 0x0000ULL;
    Port->RxRing         = (USB4_NHI_DESC *)(Port->Dart.DmaPoolVirt + 0x1000u);
    Port->RxRingIova     = USB4_DMA_IOVA_BASE + 0x1000ULL;
    Port->TxBufs         = Port->Dart.DmaPoolVirt + 0x4000u;
    Port->TxBufsIova     = USB4_DMA_IOVA_BASE + 0x4000ULL;
    Port->RxBufs         = Port->Dart.DmaPoolVirt + 0x8000u;
    Port->RxBufsIova     = USB4_DMA_IOVA_BASE + 0x8000ULL;

    Port->DataTxRing     = (USB4_NHI_DESC *)(Port->Dart.DmaPoolVirt + USB4_DATA_RING_OFF);
    Port->DataTxRingIova = USB4_DMA_IOVA_BASE + (uint64_t)USB4_DATA_RING_OFF;
    Port->DataRxRing     = (USB4_NHI_DESC *)(Port->Dart.DmaPoolVirt + USB4_DATA_RING_OFF + 0x2000u);
    Port->DataRxRingIova = USB4_DMA_IOVA_BASE + (uint64_t)(USB4_DATA_RING_OFF + 0x2000u);
    Port->DataTxBufs     = Port->Dart.DmaPoolVirt + USB4_DATA_TX_BUFS_OFF;
    Port->DataTxBufsIova = USB4_DMA_IOVA_BASE + (uint64_t)USB4_DATA_TX_BUFS_OFF;
    Port->DataRxBufs     = Port->Dart.DmaPoolVirt + USB4_DATA_RX_BUFS_OFF;
    Port->DataRxBufsIova = USB4_DMA_IOVA_BASE + (uint64_t)USB4_DATA_RX_BUFS_OFF;

    if (!Port->RxAsmBuf) {
        Port->RxAsmBuf = (uint8_t *)ExAllocatePool2(POOL_FLAG_NON_PAGED, USB4_TBIP_MAX_ETH_FRAME, APPLE_USB4_TAG);
        if (!Port->RxAsmBuf) {
            MmFreeContiguousMemory(Port->Dart.RawAlloc);
            Port->Dart.RawAlloc = NULL;
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    Port->Dart.Allocated = TRUE;
    return STATUS_SUCCESS;
}

static void AcioDartFree(PAPPLE_USB4_PORT_STATE Port)
{
    if (Port->RxAsmBuf) {
        ExFreePoolWithTag(Port->RxAsmBuf, APPLE_USB4_TAG);
        Port->RxAsmBuf = NULL;
    }
    if (!Port->Dart.Allocated) {
        return;
    }
    if (Port->Dart.RawAlloc) {
        MmFreeContiguousMemory(Port->Dart.RawAlloc);
        Port->Dart.RawAlloc = NULL;
    }
    Port->Dart.L1Virt = NULL;
    Port->Dart.L2Virt = NULL;
    Port->Dart.L3Virt = NULL;
    Port->Dart.DmaPoolVirt = NULL;
    Port->Dart.Allocated = FALSE;
}

/* -------------------------------------------------------------------------
 * Thunderbolt PCIe IOMMU (dart-apciec) Slab Pool & eGPU ReBAR Bring-Up
 * ------------------------------------------------------------------------- */

typedef struct _USB4_MMIO_WINDOW_CTX {
    volatile uint8_t *Base;
    ULONG             Len;
} USB4_MMIO_WINDOW_CTX;

static uint32_t KernelMmioRead32(void *Ctx, uint32_t Offset)
{
    const USB4_MMIO_WINDOW_CTX *w = (const USB4_MMIO_WINDOW_CTX *)Ctx;
    if (!w || !w->Base || Offset + 4u > w->Len) {
        return 0xFFFFFFFFu;
    }
    return RegRead32(w->Base, Offset);
}

static void KernelMmioWrite32(void *Ctx, uint32_t Offset, uint32_t Value)
{
    const USB4_MMIO_WINDOW_CTX *w = (const USB4_MMIO_WINDOW_CTX *)Ctx;
    if (!w || !w->Base || Offset + 4u > w->Len) {
        return;
    }
    RegWrite32(w->Base, Offset, Value);
}

static int DartPoolAllocTable(void *Ctx, uint64_t **OutVa, uint64_t *OutPa)
{
    APPLE_USB4_DART_SLAB_POOL *pool = (APPLE_USB4_DART_SLAB_POOL *)Ctx;
    if (!pool || !OutVa || !OutPa) {
        return -1;
    }

    APPLE_USB4_DART_SLAB *slab = NULL;
    if (pool->SlabCount > 0u) {
        APPLE_USB4_DART_SLAB *tail = &pool->Slabs[pool->SlabCount - 1u];
        if (tail->UsedTables < tail->TotalTables) {
            slab = tail;
        }
    }

    if (!slab) {
        if (pool->SlabCount >= APPLE_USB4_DART_MAX_SLABS) {
            return -1;
        }
        static const uint32_t kTryCounts[] = { APPLE_USB4_DART_SLAB_TABLES, 16u, 1u };
        PHYSICAL_ADDRESS low, high, boundary;
        low.QuadPart = 0;
        high.QuadPart = 0x3FFFFFFFFFFLL; /* 42-bit Apple DART2 PA limit */
        boundary.QuadPart = 0;

        void    *raw = NULL;
        uint32_t numTables = 0u;
        for (ULONG k = 0; k < ARRAYSIZE(kTryCounts); k++) {
            SIZE_T bytes = ((SIZE_T)kTryCounts[k] + 1u) * (SIZE_T)USB4_DART_APCIEC_PAGE_SIZE;
            /* Normal Non-Cacheable (MmWriteCombined) guarantees hardware DART table
             * walks immediately observe every PTE without CPU cache-clean races. */
            raw = MmAllocateContiguousMemorySpecifyCache(bytes, low, high, boundary, MmWriteCombined);
            if (raw) {
                numTables = kTryCounts[k];
                RtlZeroMemory(raw, bytes);
                break;
            }
        }
        if (!raw || numTables == 0u) {
            return -1;
        }

        PHYSICAL_ADDRESS rawPa = MmGetPhysicalAddress(raw);
        uint64_t alignedPa = ((uint64_t)rawPa.QuadPart + USB4_DART_APCIEC_PAGE_MASK) &
                             ~USB4_DART_APCIEC_PAGE_MASK;
        SIZE_T delta = (SIZE_T)(alignedPa - (uint64_t)rawPa.QuadPart);

        slab = &pool->Slabs[pool->SlabCount++];
        slab->RawAlloc    = raw;
        slab->AlignedVa   = (uint8_t *)raw + delta;
        slab->AlignedPa   = alignedPa;
        slab->TotalTables = numTables;
        slab->UsedTables  = 0u;
    }

    uint32_t idx = slab->UsedTables++;
    *OutVa = (uint64_t *)(slab->AlignedVa + (SIZE_T)idx * (SIZE_T)USB4_DART_APCIEC_PAGE_SIZE);
    *OutPa = slab->AlignedPa + (uint64_t)idx * USB4_DART_APCIEC_PAGE_SIZE;
    return 0;
}

static uint64_t *DartPoolPaToVa(void *Ctx, uint64_t Pa)
{
    APPLE_USB4_DART_SLAB_POOL *pool = (APPLE_USB4_DART_SLAB_POOL *)Ctx;
    if (!pool) {
        return NULL;
    }
    for (uint32_t i = 0; i < pool->SlabCount; i++) {
        APPLE_USB4_DART_SLAB *s = &pool->Slabs[i];
        uint64_t span = (uint64_t)s->TotalTables * USB4_DART_APCIEC_PAGE_SIZE;
        if (Pa >= s->AlignedPa && Pa < s->AlignedPa + span) {
            return (uint64_t *)(s->AlignedVa + (SIZE_T)(Pa - s->AlignedPa));
        }
    }
    return NULL;
}

static void DartPoolFlushCache(void *Ctx, void *Va, size_t Size)
{
    UNREFERENCED_PARAMETER(Ctx);
    UNREFERENCED_PARAMETER(Va);
    UNREFERENCED_PARAMETER(Size);
    KeMemoryBarrier();
}

static void DartSlabPoolFreeAll(APPLE_USB4_DART_SLAB_POOL *Pool)
{
    if (!Pool) {
        return;
    }
    for (uint32_t i = 0; i < Pool->SlabCount; i++) {
        if (Pool->Slabs[i].RawAlloc) {
            MmFreeContiguousMemory(Pool->Slabs[i].RawAlloc);
            Pool->Slabs[i].RawAlloc = NULL;
        }
    }
    RtlZeroMemory(Pool, sizeof(*Pool));
}

static void AcioPulseApciecIntr2Axi(PAPPLE_USB4_DEVICE_CONTEXT Ctx, PAPPLE_USB4_PORT_STATE Port)
{
    if (Port->ApciecIntr2Axi == NULL) {
        return;
    }
    ULONG ctrlOff = (Ctx->ChipId == 0x6050u) ? T6050_APCIEC_INTR2AXI_CTRL : APCIEC_INTR2AXI_CTRL;
    if (Port->ApciecIntr2AxiLen >= ctrlOff + sizeof(uint32_t)) {
        RegWrite32(Port->ApciecIntr2Axi, ctrlOff, APCIEC_INTR2AXI_ENABLE);
        if (Ctx->ChipId == 0x6050u && Port->ApciecIntr2AxiLen >= ctrlOff + 8u) {
            (void)RegRead32(Port->ApciecIntr2Axi, ctrlOff + 4u);
        }
        KeMemoryBarrier();
    }
}

static void AcioT6050ArmMsi(PAPPLE_USB4_DEVICE_CONTEXT Ctx, PAPPLE_USB4_PORT_STATE Port)
{
    if (Ctx->ChipId != 0x6050u || Port->ApciecPort0 == NULL || Port->ApciecPort0Len < 0x3C00u) {
        return;
    }
    /* Clear RC +0x3C bit 0 (matches T602X/T6031 RC MSI forwarding gate). */
    if (Port->ApciecRc != NULL && Port->ApciecRcLen >= 0x40u) {
        uint32_t rc3c = RegRead32(Port->ApciecRc, 0x3Cu);
        if ((rc3c & 1u) != 0u) {
            RegWrite32(Port->ApciecRc, 0x3Cu, rc3c & ~1u);
            KeMemoryBarrier();
        }
    }

    RegWrite32(Port->ApciecPort0, APCIEC_PORT_MSICFG, 0u);
    RegWrite32(Port->ApciecPort0, APCIEC_PORT_MSIBASE, 0u);
    KeMemoryBarrier();

    /* Route T6050 apciec MSIs for Windows FEAT_NV2 GICv2m (SPIs 208..239)
     * and bare-metal EL1 native AIC3 (MessageData 0..31) using each port's
     * ADT msi-vector-base (apciec0=128, apciec1=160, apciec2=192 -> AIC3
     * 1824 + vecBase). */
    uint32_t vecBase = (Port->PortIndex < 3u) ? (128u + 32u * Port->PortIndex) : 0u;
    RegWrite32(Port->ApciecPort0, APCIEC_PORT_INTMSK, 0xFFFFFFFFu);
    RegWrite32(Port->ApciecPort0, 0x13Cu, 0u);
    if (Port->ApciecPort0Len >= APCIEC_PORT_COUNTER_CTRL + 4u) {
        RegWrite32(Port->ApciecPort0, APCIEC_PORT_COUNTER_CTRL, APCIEC_PORT_COUNTER_ENABLE);
    }
    RegWrite32(Port->ApciecPort0, APCIEC_PORT_MSIADDR, T6050_GICV2M_MSI_DOORBELL);
    RegWrite32(Port->ApciecPort0, APCIEC_PORT_MSIADDR_HI, 0u);
    for (uint32_t v = 0u; v < 32u; v++) {
        RegWrite32(Port->ApciecPort0, APCIEC_PORT_MSIMAP + 4u * v,
                   APCIEC_PORT_MSIMAP_EN | (vecBase + v));
    }
    for (uint32_t v = 0u; v < T6050_GICV2M_SPI_COUNT; v++) {
        RegWrite32(Port->ApciecPort0,
                   APCIEC_PORT_MSIMAP + 4u * (T6050_GICV2M_SPI_BASE + v),
                   APCIEC_PORT_MSIMAP_EN | (vecBase + v));
    }
    AcioPulseApciecIntr2Axi(Ctx, Port);

    uint32_t msiCfg = APCIEC_PORT_MSICFG_EN;
    RegWrite32(Port->ApciecPort0, APCIEC_PORT_MSICFG, msiCfg);
    RegWrite32(Port->ApciecPort0, APCIEC_PORT_INTSTAT, 0xC0000u);
    KeMemoryBarrier();

    USB4_LOG(DPFLTR_INFO_LEVEL,
             "port%u: T6050 apciec MSI armed (doorbell=0x%08x rb=0x%08x:%08x spi=%u..%u msicfg=0x%x)\n",
             Port->PortIndex, T6050_GICV2M_MSI_DOORBELL,
             RegRead32(Port->ApciecPort0, APCIEC_PORT_MSIADDR),
             RegRead32(Port->ApciecPort0, APCIEC_PORT_MSIADDR_HI),
             T6050_GICV2M_SPI_BASE, T6050_GICV2M_SPI_BASE + T6050_GICV2M_SPI_COUNT - 1u,
             RegRead32(Port->ApciecPort0, APCIEC_PORT_MSICFG));
}

static uint32_t AcioApciecRid2SidOffset(PAPPLE_USB4_DEVICE_CONTEXT Ctx)
{
    return (Ctx->ChipId == 0x6050u) ? USB4_APCIEC_REG_PORT_RID2SID_T6050 : USB4_APCIEC_REG_PORT_RID2SID;
}

static uint32_t AcioApciecRid2SidSlots(PAPPLE_USB4_DEVICE_CONTEXT Ctx)
{
    return (Ctx->ChipId == 0x6050u) ? USB4_APCIEC_PORT_RID2SID_SLOTS_T6050 : USB4_APCIEC_PORT_RID2SID_SLOTS;
}

NTKERNELAPI
NTSTATUS
NTAPI
IoEnumerateDeviceObjectList(
    _In_ PDRIVER_OBJECT DriverObject,
    _Out_writes_bytes_to_opt_(DeviceObjectListSize, (*ActualNumberDeviceObjects) * sizeof(PDEVICE_OBJECT))
        PDEVICE_OBJECT *DeviceObjectList,
    _In_ ULONG DeviceObjectListSize,
    _Out_ PULONG ActualNumberDeviceObjects
    );

static BOOLEAN AcioWideEqualsAsciiInsensitive(const WCHAR *WideStr, ULONG WideChars, const char *AsciiStr)
{
    ULONG i = 0u;
    while (i < WideChars && WideStr[i] != L'\0' && AsciiStr[i] != '\0') {
        WCHAR wc = WideStr[i];
        WCHAR ac = (WCHAR)(unsigned char)AsciiStr[i];
        if (wc >= L'a' && wc <= L'z') wc = (WCHAR)(wc - L'a' + L'A');
        if (ac >= L'a' && ac <= L'z') ac = (WCHAR)(ac - L'a' + L'A');
        if (wc != ac) {
            return FALSE;
        }
        i++;
    }
    return (AsciiStr[i] == '\0') && (i == WideChars || WideStr[i] == L'\0');
}

/*
 * After T6050 apciec tunnel bring-up finishes (DART, RID2SID, and MSI armed),
 * trigger an asynchronous PnP BusRelations rescan on the sibling ACPI PCIe
 * host bridge (\_SB.PCI<PortIndex>, ACPI\PNP0A08\<PortIndex>) so Windows
 * pci.sys enumerates downstream Thunderbolt devices automatically at cold boot
 * and hot-plug without requiring a manual `pnputil /scan-devices`.
 */
static void AcioRescanHostPciBridge(PAPPLE_USB4_DEVICE_CONTEXT Ctx, PAPPLE_USB4_PORT_STATE Port)
{
    static const DEVPROPKEY kDevpkeyDeviceInstanceId = {
        { 0x78c34fc8u, 0x104au, 0x4acau, { 0x9eu, 0xa4u, 0x52u, 0x4du, 0x52u, 0x99u, 0x6eu, 0x57u } },
        256u
    };
    if (Ctx == NULL || Port == NULL || Ctx->ChipId != 0x6050u || Ctx->Device == NULL ||
        Port->PortIndex > 9u || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }

    PDEVICE_OBJECT ourPdo = WdfDeviceWdmGetPhysicalDevice(Ctx->Device);
    if (ourPdo == NULL || ourPdo->DriverObject == NULL) {
        return;
    }

    /* On J714s (T6050), PCI0 (_UID=0) is owned by the GL9755 SDXC bridge, so
     * Thunderbolt/USB4 ports map as: Port 1 -> PCI1 (UID 1), Port 2 -> PCI2 (UID 2),
     * Port 0 -> PCI3 (UID 3). */
    ULONG acpiUid = (Port->PortIndex == 0u) ? 3u : Port->PortIndex;
    char targetId[24];
    RtlCopyMemory(targetId, "ACPI\\PNP0A08\\", 13u);
    targetId[13] = (char)('0' + acpiUid);
    targetId[14] = '\0';

    ULONG count = 0u;
    NTSTATUS st = IoEnumerateDeviceObjectList(ourPdo->DriverObject, NULL, 0u, &count);
    if (count == 0u || (st != STATUS_BUFFER_TOO_SMALL && !NT_SUCCESS(st))) {
        return;
    }

    ULONG allocCount = count + 8u;
    ULONG allocBytes = allocCount * (ULONG)sizeof(PDEVICE_OBJECT);
    PDEVICE_OBJECT *list = (PDEVICE_OBJECT *)ExAllocatePool2(POOL_FLAG_NON_PAGED, allocBytes, APPLE_USB4_TAG);
    if (list == NULL) {
        return;
    }

    ULONG actual = 0u;
    st = IoEnumerateDeviceObjectList(ourPdo->DriverObject, list, allocBytes, &actual);
    ULONG toRelease = (actual < allocCount) ? actual : allocCount;

    if (NT_SUCCESS(st)) {
        BOOLEAN rescanned = FALSE;
        for (ULONG i = 0u; i < toRelease; i++) {
            PDEVICE_OBJECT dev = list[i];
            if (dev == NULL || (dev->Flags & DO_BUS_ENUMERATED_DEVICE) == 0u) {
                continue;
            }
            WCHAR instBuf[64];
            ULONG reqBytes = 0u;
            DEVPROPTYPE propType = 0u;
            NTSTATUS pst = IoGetDevicePropertyData(
                dev, &kDevpkeyDeviceInstanceId, 0u, 0u,
                sizeof(instBuf), instBuf, &reqBytes, &propType);
            if (NT_SUCCESS(pst) && propType == DEVPROP_TYPE_STRING && reqBytes >= sizeof(WCHAR)) {
                ULONG chars = reqBytes / sizeof(WCHAR);
                if (chars > ARRAYSIZE(instBuf)) {
                    chars = ARRAYSIZE(instBuf);
                }
                if (AcioWideEqualsAsciiInsensitive(instBuf, chars, targetId)) {
                    IoInvalidateDeviceRelations(dev, BusRelations);
                    rescanned = TRUE;
                    USB4_LOG(DPFLTR_INFO_LEVEL,
                             "port%u: queued PnP BusRelations rescan on %s (bdfs=%u eps=%u)\n",
                             Port->PortIndex, targetId,
                             Port->PcieEnum.DiscoveredBdfCount, Port->PcieEnum.EndpointCount);
                    break;
                }
            }
        }
        if (rescanned) {
            Port->LastRescannedBdfCount = Port->PcieEnum.DiscoveredBdfCount;
        }
    }

    for (ULONG i = 0u; i < toRelease; i++) {
        if (list[i] != NULL) {
            ObDereferenceObject(list[i]);
        }
    }
    ExFreePoolWithTag(list, APPLE_USB4_TAG);
}

static void AcioPcieBringUp(PAPPLE_USB4_DEVICE_CONTEXT Ctx, PAPPLE_USB4_PORT_STATE Port)
{
    AcioPulseApciecIntr2Axi(Ctx, Port);

    /* Apply live iBoot ADT tunables for APCIEC fabric & dart-apciec.
     * On T6050, atc-apcie-rc-tunables carries Root Port DBI offsets (0x78,
     * 0x718, 0x814, 0x8bc) targeting ECAM 00:00.0 rather than ApciecRc. */
    if (Ctx->ChipId != 0x6050u) {
        (void)ApplyHandoffSection(Ctx, AURA_USBC_SEC_APCIEC_RC, (uint16_t)Port->PortIndex,
                                  Port->ApciecRc, Port->ApciecRcLen);
    }
    (void)ApplyHandoffSection(Ctx, AURA_USBC_SEC_APCIEC_FABRIC, (uint16_t)Port->PortIndex,
                              Port->ApciecFabric, Port->ApciecFabricLen);
    (void)ApplyHandoffSection(Ctx, AURA_USBC_SEC_APCIEC_DEBUG, (uint16_t)Port->PortIndex,
                              Port->ApciecDebug, Port->ApciecDebugLen);
    (void)ApplyHandoffSection(Ctx, AURA_USBC_SEC_APCIEC_PORT0_CFG, (uint16_t)Port->PortIndex,
                              Port->ApciecPort0, Port->ApciecPort0Len);
    (void)ApplyHandoffSection(Ctx, AURA_USBC_SEC_DART_APCIEC, (uint16_t)Port->PortIndex,
                              Port->DartApciec, Port->DartApciecLen);

    /* Configure dart-apciec Thunderbolt PCIe IOMMU per UEFI TbtIommuMode policy */
    if (Port->DartApciec != NULL && Port->DartApciecLen >= 0x1800u) {
        static const APPLE_USB4_DART_TABLE_OPS kTableOps = {
            DartPoolAllocTable,
            DartPoolPaToVa,
            DartPoolFlushCache,
        };
        static const APPLE_USB4_MMIO_OPS kMmioOps = {
            KernelMmioRead32,
            KernelMmioWrite32,
        };

        uint8_t reqMode = Ctx->PciePolicy.IommuMode;
        uint32_t p3 = RegRead32(Port->DartApciec, USB4_DART_REG_PARAMS3);
        uint8_t vaWidth = (uint8_t)((p3 >> 16) & 0x3Fu);
        uint8_t paWidth = (uint8_t)((p3 >> 24) & 0x3Fu);
        if (vaWidth == 0u) vaWidth = 42u;
        if (paWidth == 0u) paWidth = 42u;

        if ((reqMode == AURA_USB4_IOMMU_IDENTITY || reqMode == AURA_USB4_IOMMU_BYPASS) &&
            !Ctx->SharedIdentityReady) {
            uint64_t dramBase = Ctx->PciePolicy.DramBase;
            uint64_t dramSize = Ctx->PciePolicy.DramSize;
            if (dramBase == 0ULL) dramBase = 0x0000010000000000ULL;
            if (dramSize == 0ULL) dramSize = 0x0000000400000000ULL; /* 16 GiB safe fallback */
            if (apple_usb4_dart_build_identity_domain(&kTableOps, &Ctx->DartPool,
                                                      dramBase, dramSize, paWidth, vaWidth,
                                                      &Ctx->SharedIdentityDomain) == USB4_PCIE_OK) {
                Ctx->SharedIdentityReady = TRUE;
                USB4_LOG(DPFLTR_INFO_LEVEL,
                         "dart-apciec shared %u-level identity map built (root=0x%llx tables=%u pages=%llu)\n",
                         Ctx->SharedIdentityDomain.FourLevel ? 4u : 3u,
                         (unsigned long long)Ctx->SharedIdentityDomain.RootPa,
                         Ctx->SharedIdentityDomain.TablesAllocated,
                         (unsigned long long)Ctx->SharedIdentityDomain.MappedPages);
            } else {
                USB4_LOG(DPFLTR_ERROR_LEVEL, "dart-apciec identity map allocation failed!\n");
            }
        }

        if (reqMode == AURA_USB4_IOMMU_STRICT && !Port->DartApciecStrictReady) {
            uint8_t fourLevel = (vaWidth > 36u) ? 1u : 0u;
            if (apple_usb4_dart_init_strict_domain(&kTableOps, &Ctx->DartPool,
                                                   fourLevel, paWidth, vaWidth,
                                                   &Port->DartApciecStrictDomain) == USB4_PCIE_OK) {
                Port->DartApciecStrictReady = TRUE;
            }
        }

        USB4_MMIO_WINDOW_CTX dartCtx = { Port->DartApciec, Port->DartApciecLen };
        int drc = apple_usb4_dart_apciec_configure(
                      &kMmioOps, &dartCtx, (uint32_t)Port->DartApciecLen, reqMode,
                      Ctx->SharedIdentityReady ? &Ctx->SharedIdentityDomain : NULL,
                      Port->DartApciecStrictReady ? &Port->DartApciecStrictDomain : NULL,
                      &Port->DartApciecState);
        USB4_LOG(DPFLTR_INFO_LEVEL,
                 "port%u: dart-apciec IOMMU v%u.%u rc=%d req=%u active=%u on=%u fb=%u %uL sids=%u mapped=%lluMiB gen3_skip=%u\n",
                 Port->PortIndex,
                 (unsigned)Port->DartApciecState.VerMaj,
                 (unsigned)Port->DartApciecState.VerMin,
                 drc,
                 (unsigned)Port->DartApciecState.RequestedMode,
                 (unsigned)Port->DartApciecState.ActiveMode,
                 (unsigned)Port->DartApciecState.Active,
                 (unsigned)Port->DartApciecState.BypassFallback,
                 Port->DartApciecState.FourLevel ? 4u : 3u,
                 Port->DartApciecState.NumSids,
                 (unsigned long long)Port->DartApciecState.MappedMiB,
                 Port->DartApciecState.Gen3FlushSkipCount);
        if (Port->DartApciecState.VerMaj >= 3u) {
            USB4_LOG(DPFLTR_INFO_LEVEL,
                     "port%u: dart-apciec Gen3 v%u.%u: skipped legacy v2.x TLB flush registers (barrier-only, skips=%u)\n",
                     Port->PortIndex,
                     (unsigned)Port->DartApciecState.VerMaj,
                     (unsigned)Port->DartApciecState.VerMin,
                     Port->DartApciecState.Gen3FlushSkipCount);
        }
    }

    /* Enumerate PCIe ECAM, identify Thunderbolt eGPUs (Class 0x03), and negotiate ReBAR (Cap 0x0015) */
    if (Port->ApciecEcam != NULL && Port->ApciecEcamLen >= 0x100000u) {
        static const APPLE_USB4_MMIO_OPS kEcamOps = {
            KernelMmioRead32,
            KernelMmioWrite32,
        };
        USB4_MMIO_WINDOW_CTX ecamCtx = { Port->ApciecEcam, Port->ApciecEcamLen };
        const AURA_USB4_PORT_PCI_WINDOWS *pwin =
            (Port->PortIndex < AURA_USB4_MAX_POLICY_PORTS)
                ? &Ctx->PciePolicy.Ports[Port->PortIndex]
                : NULL;

        size_t scratchSz = apple_usb4_pcie_enum_scratch_size();
        void *scratch = ExAllocatePool2(POOL_FLAG_NON_PAGED, scratchSz, '4BSU');
        if (scratch != NULL) {
            (void)apple_usb4_pcie_enumerate_and_configure_with_scratch(
                      &kEcamOps, &ecamCtx, (uint32_t)Port->ApciecEcamLen,
                      pwin, Ctx->PciePolicy.ResizableBarEnable,
                      scratch, scratchSz, &Port->PcieEnum);
            ExFreePoolWithTag(scratch, '4BSU');
        } else {
            USB4_LOG(DPFLTR_ERROR_LEVEL, "port%u: failed to allocate %zu B PCIe enum scratch\n",
                     Port->PortIndex, scratchSz);
        }
        Port->PcieRootId       = Port->PcieEnum.RootId;
        Port->PcieDownstreamId = Port->PcieEnum.DownstreamId;
        Port->PcieLinkUp       = Port->PcieEnum.LinkUp;

        /* On T6050 where Windows pci.sys owns the PCIe root complex (\_SB.PCI1),
         * briefly verify outbound BAR32 MMIO reachability then leave non-eGPU
         * endpoint CMD.MSE/BME clear (matching SDXC) so pci.sys never treats
         * pre-programmed endpoint BARs as conflicting fixed BootConfigs. */
        Port->DiagBarProbe[0] = 0xDEAD0001u;
        Port->DiagBarProbe[1] = 0xDEAD0002u;
        Port->DiagBarProbe[2] = 0xDEAD0003u;
        if (Ctx->ChipId == 0x6050u && !Port->PcieEnum.EgpuPresent &&
            Port->PcieEnum.EndpointCount > 0u) {
            uint64_t cpuHigh = (pwin != NULL) ? (pwin->Mmio32Base & ~0xFFFFFFFFULL) : 0ULL;
            uint32_t busBase = (pwin != NULL) ? (uint32_t)(pwin->Mmio32Base & 0xFFFFFFFFULL) : 0u;
            uint32_t busEnd  = (pwin != NULL) ? (busBase + (uint32_t)pwin->Mmio32Size) : 0u;
            for (uint32_t ei = 0u; ei < Port->PcieEnum.EndpointCount && ei < Port->PcieEnum.DiscoveredBdfCount; ei++) {
                uint16_t bdf = Port->PcieEnum.DiscoveredBdfs[ei];
                ULONG off = ((ULONG)((bdf >> 8) & 0xFFu) << 20) |
                            ((ULONG)((bdf >> 3) & 0x1Fu) << 15) |
                            ((ULONG)(bdf & 0x7u) << 12);
                if (off + 0x18u > Port->ApciecEcamLen) {
                    continue;
                }
                uint32_t bar0 = RegRead32(Port->ApciecEcam, off + 0x10u);
                uint32_t bar0Bus = bar0 & ~0xFu;
                if (cpuHigh != 0ULL && bar0Bus >= busBase && bar0Bus < busEnd) {
                    PHYSICAL_ADDRESS pa;
                    pa.QuadPart = (LONGLONG)(cpuHigh | (uint64_t)bar0Bus);
                    volatile uint8_t *mm = (volatile uint8_t *)MmMapIoSpaceEx(
                        pa, 0x1000u, PAGE_READWRITE | PAGE_NOCACHE);
                    if (mm != NULL) {
                        if (ei == 0u) {
                            Port->DiagBarProbe[0] = RegRead32(mm, 0x00u);
                            Port->DiagBarProbe[1] = RegRead32(mm, 0x08u);
                        } else if (ei == 1u) {
                            Port->DiagBarProbe[2] = RegRead32(mm, 0x00u);
                        }
                        MmUnmapIoSpace((PVOID)mm, 0x1000u);
                    }
                }
                uint32_t cmd = RegRead32(Port->ApciecEcam, off + 0x04u);
                RegWrite32(Port->ApciecEcam, off + 0x04u,
                           (cmd & 0xFFFFu) & ~(USB4_PCI_CMD_IO | USB4_PCI_CMD_MEMORY | USB4_PCI_CMD_MASTER));
            }
            KeMemoryBarrier();
        }

        /* Program PORT_RID2SID on apciec port0 so downstream PCIe requesters
         * translate through the configured dart-apciec SID 0 domain. On T6050
         * (256 RID2SID slots), pre-populate buses 0..15 endpoint/switch RIDs
         * so Windows pci.sys bus renumbering never hits an unmapped RID. */
        uint32_t ridOff = AcioApciecRid2SidOffset(Ctx);
        uint32_t ridSlots = AcioApciecRid2SidSlots(Ctx);
        if (Port->ApciecPort0 != NULL && Port->ApciecPort0Len >= ridOff + 4u * ridSlots &&
            Port->DartApciecState.Active && Port->PcieEnum.DiscoveredBdfCount > 0u) {
            USB4_MMIO_WINDOW_CTX port0Ctx = { Port->ApciecPort0, Port->ApciecPort0Len };
            uint32_t ridCount = 0u;
            if (Ctx->ChipId == 0x6050u && ridSlots >= 128u) {
                uint16_t ridBdfs[128];
                uint32_t nRid = 0u;
                for (uint32_t bi = 0u; bi < Port->PcieEnum.DiscoveredBdfCount && nRid < 128u; bi++) {
                    ridBdfs[nRid++] = Port->PcieEnum.DiscoveredBdfs[bi];
                }
                for (uint32_t bus = 1u; bus <= 15u && nRid < 128u; bus++) {
                    static const uint8_t kDevs[] = { 0x00u, 0x01u, 0x02u, 0x08u, 0x10u, 0x18u, 0x20u };
                    for (uint32_t di = 0u; di < ARRAYSIZE(kDevs) && nRid < 128u; di++) {
                        uint16_t cand = (uint16_t)((bus << 8) | kDevs[di]);
                        BOOLEAN dup = FALSE;
                        for (uint32_t k = 0u; k < nRid; k++) {
                            if (ridBdfs[k] == cand) { dup = TRUE; break; }
                        }
                        if (!dup) {
                            ridBdfs[nRid++] = cand;
                        }
                    }
                }
                int rrc = apple_usb4_apciec_program_rid2sid_at(
                              &kEcamOps, &port0Ctx, (uint32_t)Port->ApciecPort0Len,
                              ridOff, ridSlots, ridBdfs, nRid, 0u, &ridCount);
                USB4_LOG(DPFLTR_INFO_LEVEL,
                         "port%u: T6050 apciec PORT_RID2SID(0x%x) rc=%d programmed=%u/%u -> SID 0\n",
                         Port->PortIndex, ridOff, rrc, ridCount, nRid);
            } else {
                int rrc = apple_usb4_apciec_program_rid2sid_at(
                              &kEcamOps, &port0Ctx, (uint32_t)Port->ApciecPort0Len,
                              ridOff, ridSlots,
                              Port->PcieEnum.DiscoveredBdfs,
                              Port->PcieEnum.DiscoveredBdfCount,
                              0u, &ridCount);
                USB4_LOG(DPFLTR_INFO_LEVEL,
                         "port%u: apciec PORT_RID2SID(0x%x) rc=%d programmed=%u/%u -> SID 0\n",
                         Port->PortIndex, ridOff, rrc, ridCount, Port->PcieEnum.DiscoveredBdfCount);
            }
            AcioT6050ArmMsi(Ctx, Port);
        }

        if (Ctx->ChipId == 0x6050u && Port->PcieLinkUp != 0u &&
            Port->PcieEnum.EndpointCount > 0u &&
            Port->PcieEnum.DiscoveredBdfCount != Port->LastRescannedBdfCount) {
            AcioRescanHostPciBridge(Ctx, Port);
        }

        if (Port->PcieEnum.EgpuPresent) {
            USB4_LOG(DPFLTR_INFO_LEVEL,
                     "port%u: Thunderbolt eGPU %04x:%04x (bdf=%02x:%02x.%u class=0x%06x) ReBAR(pol=%u cap=%u active=%u BAR%u=%uMiB/max=%uMiB @0x%llx)\n",
                     Port->PortIndex,
                     (unsigned)Port->PcieEnum.EgpuVendorId,
                     (unsigned)Port->PcieEnum.EgpuDeviceId,
                     (unsigned)((Port->PcieEnum.EgpuBdf >> 8) & 0xFFu),
                     (unsigned)((Port->PcieEnum.EgpuBdf >> 3) & 0x1Fu),
                     (unsigned)(Port->PcieEnum.EgpuBdf & 0x7u),
                     Port->PcieEnum.EgpuClassCode,
                     (unsigned)Port->PcieEnum.RebarPolicyEnabled,
                     (unsigned)Port->PcieEnum.EgpuRebarSupported,
                     (unsigned)Port->PcieEnum.EgpuRebarActive,
                     (unsigned)Port->PcieEnum.EgpuRebarBarIndex,
                     Port->PcieEnum.EgpuRebarBarSizeMiB,
                     Port->PcieEnum.EgpuRebarMaxSupportedMiB,
                     (unsigned long long)Port->PcieEnum.EgpuVramBarBase);
        }
    }
}

static uint32_t SafeRead32(volatile uint8_t *Base, ULONG Len, ULONG Off)
{
    if (Base == NULL || Off + 4u > Len) {
        return 0xDEAD0000u;
    }
    return RegRead32(Base, Off);
}

static NTSTATUS Usb4CfgRead32(PAPPLE_USB4_PORT_STATE Port, uint64_t Route, uint8_t Space,
                              uint8_t AdapterPort, uint16_t Offset, uint32_t *OutVal);
static NTSTATUS Usb4CfgWrite32(PAPPLE_USB4_PORT_STATE Port, uint64_t Route, uint8_t Space,
                               uint8_t AdapterPort, uint16_t Offset, uint32_t Val);
static NTSTATUS Usb4FindPortCap(PAPPLE_USB4_PORT_STATE Port, uint64_t Route, uint8_t AdapterPort,
                                uint8_t CapId, uint16_t *OutCapOffset);
static NTSTATUS WriteHopEntryEx(PAPPLE_USB4_PORT_STATE Port, uint64_t Route, uint8_t InPort,
                                uint16_t InHop, uint8_t OutPort, uint16_t OutHop,
                                uint8_t Credits, uint8_t Priority, BOOLEAN IngressFc,
                                BOOLEAN EgressFc, BOOLEAN SharedBuf, BOOLEAN Valid);

static int RouterCoreRead32(void *Context, uint64_t Route, uint8_t AdapterPort,
                            uint8_t Space, uint16_t Offset, uint32_t *Value);
static int RouterCoreWrite32(void *Context, uint64_t Route, uint8_t AdapterPort,
                             uint8_t Space, uint16_t Offset, uint32_t Value);
static int RouterCorePoll32(void *Context, uint64_t Route, uint8_t AdapterPort,
                            uint8_t Space, uint16_t Offset, uint32_t Value, uint32_t Mask);

static void AcioT6050ApciecUpdateMpsTimers(PAPPLE_USB4_PORT_STATE Port)
{
    static const uint32_t kMpsTimers[3] = { 0x003C003Cu, 0x005A005Au, 0x006B006Bu };
    if (Port->ApciecEcam == NULL || Port->ApciecEcamLen < 0x1000u) {
        return;
    }
    uint32_t rpId = RegRead32(Port->ApciecEcam, 0x00u);
    if (rpId == 0xFFFFFFFFu || rpId == 0u) {
        return;
    }
    uint32_t devCap = RegRead32(Port->ApciecEcam, APCIEC_RP_DEVCAP) & 0x7u;
    uint32_t mps = (RegRead32(Port->ApciecEcam, APCIEC_RP_DEVCTL) >> 5) & 0x7u;
    if (mps > devCap || mps >= ARRAYSIZE(kMpsTimers)) {
        return;
    }
    uint32_t word = kMpsTimers[mps];
    uint32_t ack = RegRead32(Port->ApciecEcam, APCIEC_RP_ACK_LATENCY);
    RegWrite32(Port->ApciecEcam, APCIEC_RP_ACK_LATENCY, (ack & 0xFFFF0000u) | (word & 0xFFFFu));
    KeMemoryBarrier();

    uint32_t fc = RegRead32(Port->ApciecEcam, APCIEC_RP_FC_TIMER);
    fc = (fc & APCIEC_RP_FC_TIMER_KEEP) | (((word >> 16) & 0x1FFFu) << 16) | APCIEC_RP_FC_TIMER_EN;
    RegWrite32(Port->ApciecEcam, APCIEC_RP_FC_TIMER, fc);
    KeMemoryBarrier();
}

static void AcioT6050ApciecColdInit(
    PAPPLE_USB4_DEVICE_CONTEXT Ctx,
    PAPPLE_USB4_PORT_STATE Port,
    uint32_t *OutErr
)
{
    uint32_t err = 0u;
    AcioPulseApciecIntr2Axi(Ctx, Port);

    if (Port->ApciecPort0 == NULL || Port->ApciecPort0Len < 0x4024u) {
        if (OutErr) *OutErr |= (1u << 1);
        return;
    }

    if ((RegRead32(Port->ApciecPort0, APCIEC_PORT_STATUS) & APCIEC_PORT_STATUS_READY) == 0u) {
        static const APPLE_USB4_MMIO_OPS kPort0Ops = {
            KernelMmioRead32,
            KernelMmioWrite32,
        };
        USB4_MMIO_WINDOW_CTX port0Ctx = { Port->ApciecPort0, Port->ApciecPort0Len };

        (void)ApplyHandoffSection(Ctx, AURA_USBC_SEC_APCIEC_DEBUG,
                                  (uint16_t)Port->PortIndex,
                                  Port->ApciecDebug, Port->ApciecDebugLen);
        (void)ApplyHandoffSection(Ctx, AURA_USBC_SEC_APCIEC_FABRIC,
                                  (uint16_t)Port->PortIndex,
                                  Port->ApciecFabric, Port->ApciecFabricLen);
        apple_usb4_apciec_clear_rid2sid_at(&kPort0Ops, &port0Ctx,
                                           (uint32_t)Port->ApciecPort0Len,
                                           USB4_APCIEC_REG_PORT_RID2SID_T6050,
                                           USB4_APCIEC_PORT_RID2SID_SLOTS_T6050);
        (void)ApplyHandoffSection(Ctx, AURA_USBC_SEC_APCIEC_PORT0_CFG,
                                  (uint16_t)Port->PortIndex,
                                  Port->ApciecPort0, Port->ApciecPort0Len);

        RegWrite32(Port->ApciecPort0, APCIEC_PORT_PERST,
                   RegRead32(Port->ApciecPort0, APCIEC_PORT_PERST) | APCIEC_PORT_PERST_OFF);
        RegWrite32(Port->ApciecPort0, APCIEC_PORT_APPCLK,
                   RegRead32(Port->ApciecPort0, APCIEC_PORT_APPCLK) | APCIEC_PORT_APPCLK_EN);
        if (!PollReg32(Port->ApciecPort0, APCIEC_PORT_STATUS,
                       APCIEC_PORT_STATUS_READY, APCIEC_PORT_STATUS_READY, 250000u)) {
            err |= (1u << 3);
        } else {
            InterlockedExchange(&Port->ApciecIrqActive, 1);
        }
        RegWrite32(Port->ApciecPort0, APCIEC_PORT_APPCLK,
                   RegRead32(Port->ApciecPort0, APCIEC_PORT_APPCLK) & ~APCIEC_PORT_APPCLK_CGDIS);

        if (Port->ApciecEcam != NULL && Port->ApciecEcamLen >= 0x1000u) {
            uint32_t rpId = RegRead32(Port->ApciecEcam, 0x00u);
            if (rpId != 0xFFFFFFFFu && rpId != 0u) {
                (void)ApplyHandoffSection(Ctx, AURA_USBC_SEC_APCIEC_RC,
                                          (uint16_t)Port->PortIndex,
                                          Port->ApciecEcam, 0x1000u);
            } else {
                err |= (1u << 5);
            }
        }

        RegWrite32(Port->ApciecPort0, APCIEC_PORT_COUNTER_CTRL, APCIEC_PORT_COUNTER_ENABLE);
        RegWrite32(Port->ApciecPort0, APCIEC_PORT_INTSTAT, 0xFFFFFFFFu);
        RegWrite32(Port->ApciecPort0, APCIEC_PORT_LINKCMDSTS, 0xFFFFFFFFu);
        AcioPulseApciecIntr2Axi(Ctx, Port);

        if (!PollReg32(Port->ApciecPort0, APCIEC_PORT_STATUS,
                       APCIEC_PORT_STATUS_READY, APCIEC_PORT_STATUS_READY, 250000u)) {
            err |= (1u << 3);
        } else {
            InterlockedExchange(&Port->ApciecIrqActive, 1);
        }
        if (!PollReg32(Port->ApciecPort0, APCIEC_PORT_LINKSTS,
                       APCIEC_PORT_LINKSTS_BUSY, 0u, 250000u)) {
            err |= (1u << 4);
        }
    }

    if (OutErr) *OutErr |= err;
}

static BOOLEAN AcioT6050ApciecStartTunnelLink(
    PAPPLE_USB4_DEVICE_CONTEXT Ctx,
    PAPPLE_USB4_PORT_STATE Port,
    uint32_t *OutErr
)
{
    uint32_t err = 0u;
    if (Port->ApciecPort0 == NULL || Port->ApciecPort0Len < 0x1090u) {
        if (OutErr) *OutErr |= (1u << 1);
        return FALSE;
    }

    AcioT6050ApciecColdInit(Ctx, Port, &err);

    if ((RegRead32(Port->ApciecPort0, APCIEC_PORT_LINKSTS) & APCIEC_PORT_LINKSTS_UP) == 0u) {
        (void)ApplyHandoffSection(Ctx, AURA_USBC_SEC_APCIEC_PORT0_CFG,
                                  (uint16_t)Port->PortIndex,
                                  Port->ApciecPort0, Port->ApciecPort0Len);
        DelayUs(10u);
        if (Port->ApciecEcam != NULL && Port->ApciecEcamLen >= 0x1000u) {
            uint32_t rpId = RegRead32(Port->ApciecEcam, 0x00u);
            if (rpId != 0xFFFFFFFFu && rpId != 0u) {
                (void)ApplyHandoffSection(Ctx, AURA_USBC_SEC_APCIEC_RC,
                                          (uint16_t)Port->PortIndex,
                                          Port->ApciecEcam, 0x1000u);
            }
        }
        DelayUs(10u);
        AcioPulseApciecIntr2Axi(Ctx, Port);

        /* Release T6050 tunneled PERST (PORT_T6050_TUNCTRL 0x1088 = 0, poll TUNSTAT 0x108C BIT0 == 0) */
        RegWrite32(Port->ApciecPort0, APCIEC_PORT_T6050_TUNCTRL, 0u);
        KeMemoryBarrier();
        if (!PollReg32(Port->ApciecPort0, APCIEC_PORT_T6050_TUNSTAT,
                       APCIEC_PORT_TUNSTAT_PERST_ON, 0u, 250000u)) {
            err |= (1u << 13);
        }

        const uint32_t linkEvents = APCIEC_PORT_INT_LINK_UP |
                                    APCIEC_PORT_INT_LINK_DOWN |
                                    APCIEC_PORT_INT_TUNNEL_ERR;
        BOOLEAN up = FALSE;
        for (uint32_t attempt = 0u; attempt < 3u && !up; attempt++) {
            RegWrite32(Port->ApciecPort0, APCIEC_PORT_INTSTAT, linkEvents);
            RegWrite32(Port->ApciecPort0, APCIEC_PORT_LTSSMCTL, APCIEC_PORT_LTSSMCTL_START);
            KeMemoryBarrier();
            for (ULONG w = 0u; w < 500u; w++) {
                uint32_t ls = RegRead32(Port->ApciecPort0, APCIEC_PORT_LINKSTS);
                if ((ls & APCIEC_PORT_LINKSTS_UP) != 0u) {
                    up = TRUE;
                    break;
                }
                if ((w % 50u) == 49u) {
                    RtkitDrainMailbox(Port);
                }
                DelayUs(1000u);
            }
        }
        if (!up) {
            err |= (1u << 6);
        } else {
            RegWrite32(Port->ApciecPort0, APCIEC_PORT_INTSTAT, linkEvents);
        }
    }

    BOOLEAN linkUp = ((RegRead32(Port->ApciecPort0, APCIEC_PORT_LINKSTS) & APCIEC_PORT_LINKSTS_UP) != 0u)
                         ? TRUE : FALSE;
    if (linkUp) {
        AcioT6050ApciecUpdateMpsTimers(Port);
        /* PCIe r6.0 sec 6.6.1: wait 1000 ms after tunnel link-up so dock bridges/NVMe/xHCI finish reset */
        for (uint32_t s = 0u; s < 20u; s++) {
            DelayUs(50000u);
            RtkitDrainMailbox(Port);
        }
    }

    if (OutErr) *OutErr |= err;
    return linkUp;
}

static void AcioFenceT6050ApciecIrq(PAPPLE_USB4_DEVICE_CONTEXT Ctx, PAPPLE_USB4_PORT_STATE Port)
{
    InterlockedExchange(&Port->ApciecIrqActive, 0);
    for (ULONG i = 0; i < Ctx->InterruptCount; i++) {
        if (Ctx->Interrupts[i] != NULL) {
            WdfInterruptAcquireLock(Ctx->Interrupts[i]);
            WdfInterruptReleaseLock(Ctx->Interrupts[i]);
        }
    }
}

static void AcioT6050ApciecStopTunnel(PAPPLE_USB4_DEVICE_CONTEXT Ctx, PAPPLE_USB4_PORT_STATE Port)
{
    AcioFenceT6050ApciecIrq(Ctx, Port);
    if (Ctx->ChipId != 0x6050u || !Port->Powered || !Port->CioResetDone ||
        Port->ApciecPort0 == NULL || Port->ApciecPort0Len < 0x1090u) {
        return;
    }
    if ((RegRead32(Port->ApciecPort0, APCIEC_PORT_STATUS) & APCIEC_PORT_STATUS_READY) != 0u) {
        if (Port->ApciecPort0Len >= 0x174u) {
            RegWrite32(Port->ApciecPort0, APCIEC_PORT_MSICFG, 0x100u);
            RegWrite32(Port->ApciecPort0, APCIEC_PORT_MSIADDR, 0u);
            RegWrite32(Port->ApciecPort0, APCIEC_PORT_MSIADDR_HI, 0u);
        }
        RegWrite32(Port->ApciecPort0, APCIEC_PORT_INTMSK, 0xFFFFFFFFu);
        RegWrite32(Port->ApciecPort0, APCIEC_PORT_INTSTAT, 0xFFFFFFFFu);
        RegWrite32(Port->ApciecPort0, APCIEC_PORT_LINKCMDSTS, 0xFFFFFFFFu);
        RegWrite32(Port->ApciecPort0, APCIEC_PORT_LTSSMCTL,
                   RegRead32(Port->ApciecPort0, APCIEC_PORT_LTSSMCTL) & ~APCIEC_PORT_LTSSMCTL_START);
        (void)PollReg32(Port->ApciecPort0, APCIEC_PORT_LINKSTS, APCIEC_PORT_LINKSTS_UP, 0u, 20000u);

        RegWrite32(Port->ApciecPort0, APCIEC_PORT_T6050_TUNCTRL,
                   RegRead32(Port->ApciecPort0, APCIEC_PORT_T6050_TUNCTRL) | APCIEC_PORT_TUNCTRL_PERST_ON);
        (void)PollReg32(Port->ApciecPort0, APCIEC_PORT_T6050_TUNSTAT,
                        APCIEC_PORT_TUNSTAT_PERST_ON, APCIEC_PORT_TUNSTAT_PERST_ON, 100000u);

        RegWrite32(Port->ApciecPort0, APCIEC_PORT_PERST,
                   RegRead32(Port->ApciecPort0, APCIEC_PORT_PERST) & ~APCIEC_PORT_PERST_OFF);
        /* Fence EL2 Stage-2 BAR64/BAR32 to UR guard AFTER PERST guarantees
         * PORT_LINKSTS_UP==0 and BEFORE cutting APPCLK or PMGR_PS_OFF, then
         * let any in-flight guest BAR access drain while APPCLK is still live. */
        if (Port->ApciecEcam != NULL && Port->ApciecEcamLen >= 0x100004u) {
            (void)RegRead32(Port->ApciecEcam, 0x100000u);
        }
        DelayUs(5000u);
        RegWrite32(Port->ApciecPort0, APCIEC_PORT_APPCLK,
                   RegRead32(Port->ApciecPort0, APCIEC_PORT_APPCLK) & ~APCIEC_PORT_APPCLK_EN);
        (void)PollReg32(Port->ApciecPort0, APCIEC_PORT_STATUS,
                        APCIEC_PORT_STATUS_READY, 0u, 100000u);

        RegWrite32(Port->ApciecPort0, APCIEC_PORT_T6050_TUNCTRL,
                   RegRead32(Port->ApciecPort0, APCIEC_PORT_T6050_TUNCTRL) | APCIEC_PORT_TUNCTRL_ACK_REQ);
        (void)PollReg32(Port->ApciecPort0, APCIEC_PORT_T6050_TUNSTAT,
                        APCIEC_PORT_TUNSTAT_ACK_PEND, 0u, 250000u);
        RegWrite32(Port->ApciecPort0, APCIEC_PORT_T6050_TUNCTRL,
                   RegRead32(Port->ApciecPort0, APCIEC_PORT_T6050_TUNCTRL) & ~APCIEC_PORT_TUNCTRL_ACK_REQ);
    }
}

static uint8_t Usb4SafeHopCredits(PAPPLE_USB4_PORT_STATE Port, uint64_t Route,
                                  uint8_t AdapterPort, uint8_t Want, BOOLEAN ReserveLane)
{
    uint32_t cs4 = 0u;
    if (!NT_SUCCESS(Usb4CfgRead32(Port, Route, NTASI_USB4_CFG_PORT, AdapterPort, ADP_CS_4, &cs4))) {
        return Want;
    }
    /* ADP_CS_4[29:20] = Total Buffers (USB4 Spec Table 8-14) */
    uint32_t totalBufs = (cs4 >> 20) & 0x3FFu;
    if (totalBufs == 0u) {
        return Want;
    }
    uint32_t avail = (ReserveLane && totalBufs > 4u) ? (totalBufs - 4u) : totalBufs;
    if (avail > 0x7Fu) avail = 0x7Fu;
    if (avail == 0u) avail = 1u;
    return (Want <= avail) ? Want : (uint8_t)avail;
}

/* Configure bidirectional USB4 PCIe tunnel (Hop 9) matching Linux tb_pci_init_path + tb_pci_activate:
 *   egress_fc_enable      = SOURCE | INTERNAL (TRUE on ADP->Lane, FALSE on Lane->ADP)
 *   ingress_fc_enable     = ALL (TRUE)
 *   egress/ingress shared = NONE (FALSE)
 *   priority = 3, weight = 1
 *   credits: bonded lane = 32, unbonded lane = 16, PCIe adapter = 7 (capped by ADP_CS_4[29:20])
 *   EE (ADP_PCIE_CS_1 BIT0): only when both routers are USB4 v2 AND link is Gen4
 *   PE (ADP_PCIE_CS_0 BIT31): Peer (upstream) FIRST, then Host (downstream). */
static NTSTATUS Usb4ConfigurePcieTunnel(
    PAPPLE_USB4_PORT_STATE Port,
    BOOLEAN UseExtEncap,
    BOOLEAN UseLane32Credits,
    uint32_t *OutErr
)
{
    if (!Port->NhiActive || Port->HostLanePort == 0u ||
        Port->HostPciePort == 0u || Port->PeerPcieUpPort == 0u || Port->PeerUpLanePort == 0u) {
        if (OutErr) *OutErr |= (1u << 8);
        return STATUS_INVALID_DEVICE_STATE;
    }

    /* Ensure Host Router ROUTER_CS_5 PTO (BIT24) is configured on USB4 host routers */
    if ((Port->HostUsb4Version >> 5) >= 1u) {
        uint32_t hRtrCs5 = 0u;
        if (!NT_SUCCESS(Usb4CfgRead32(Port, 0, NTASI_USB4_CFG_SWITCH, 0, 5u, &hRtrCs5)) ||
            (hRtrCs5 & 0x01000000u) == 0u) {
            struct ntasi_usb4_router_ops rops;
            rops.read32 = RouterCoreRead32;
            rops.write32 = RouterCoreWrite32;
            rops.poll32 = RouterCorePoll32;
            (void)ntasi_usb4_router_configure(&rops, Port, 0, 1);
        }
    }

    uint64_t peerRoute = (uint64_t)Port->HostLanePort;
    uint16_t hostCap = 0u, peerCap = 0u;
    NTSTATUS st = Usb4FindPortCap(Port, 0, Port->HostPciePort, ADP_CAP_PCIE, &hostCap);
    if (!NT_SUCCESS(st)) {
        if (OutErr) *OutErr |= (1u << 9);
        return st;
    }
    st = Usb4FindPortCap(Port, peerRoute, Port->PeerPcieUpPort, ADP_CAP_PCIE, &peerCap);
    if (!NT_SUCCESS(st)) {
        if (OutErr) *OutErr |= (1u << 10);
        return st;
    }

    /* Disable PE on Host first, then Peer before reprogramming paths/EE. */
    uint32_t hCs0 = 0u, pCs0 = 0u;
    if (NT_SUCCESS(Usb4CfgRead32(Port, 0, NTASI_USB4_CFG_PORT, Port->HostPciePort, hostCap, &hCs0))) {
        (void)Usb4CfgWrite32(Port, 0, NTASI_USB4_CFG_PORT, Port->HostPciePort, hostCap, hCs0 & ~0x80000000u);
    }
    if (NT_SUCCESS(Usb4CfgRead32(Port, peerRoute, NTASI_USB4_CFG_PORT, Port->PeerPcieUpPort, peerCap, &pCs0))) {
        (void)Usb4CfgWrite32(Port, peerRoute, NTASI_USB4_CFG_PORT, Port->PeerPcieUpPort, peerCap, pCs0 & ~0x80000000u);
    }
    DelayUs(2000u);

    uint8_t laneWant = UseLane32Credits ? (Port->LinkBonded ? 32u : 16u) : 7u;
    uint8_t cHostPcie = Usb4SafeHopCredits(Port, 0, Port->HostPciePort, 7u, FALSE);
    uint8_t cPeerLane = Usb4SafeHopCredits(Port, peerRoute, Port->PeerUpLanePort, laneWant, TRUE);
    uint8_t cPeerPcie = Usb4SafeHopCredits(Port, peerRoute, Port->PeerPcieUpPort, 7u, FALSE);
    uint8_t cHostLane = Usb4SafeHopCredits(Port, 0, Port->HostLanePort, laneWant, TRUE);

    /* Program hops with tb_pci_init_path flow-control & non-shared-buffer flags */
    NTSTATUS s1 = WriteHopEntryEx(Port, 0, Port->HostPciePort, 8u, Port->HostLanePort, 9u,
                                  cHostPcie, 3u, TRUE, TRUE, FALSE, TRUE);
    NTSTATUS s2 = WriteHopEntryEx(Port, peerRoute, Port->PeerUpLanePort, 9u, Port->PeerPcieUpPort, 8u,
                                  cPeerLane, 3u, TRUE, FALSE, FALSE, TRUE);
    NTSTATUS s3 = WriteHopEntryEx(Port, peerRoute, Port->PeerPcieUpPort, 8u, Port->PeerUpLanePort, 9u,
                                  cPeerPcie, 3u, TRUE, TRUE, FALSE, TRUE);
    NTSTATUS s4 = WriteHopEntryEx(Port, 0, Port->HostLanePort, 9u, Port->HostPciePort, 8u,
                                  cHostLane, 3u, TRUE, FALSE, FALSE, TRUE);
    if (!NT_SUCCESS(s1) || !NT_SUCCESS(s2) || !NT_SUCCESS(s3) || !NT_SUCCESS(s4)) {
        if (OutErr) *OutErr |= (1u << 11);
        return STATUS_IO_DEVICE_ERROR;
    }

    /* USB4 v2 Extended Encapsulation (ADP_PCIE_CS_1 BIT0): both routers v2+ AND Gen4 link */
    uint32_t spdCode = (Port->LaneCs1 >> LANE_CS1_CUR_SPEED_SHIFT) & LANE_CS1_CUR_SPEED_MASK;
    BOOLEAN linkGen4 = (spdCode == 0x2u) ? TRUE : FALSE;
    BOOLEAN bothV2 = ((Port->HostUsb4Version >> 5) >= 2u && (Port->PeerUsb4Version >> 5) >= 2u) ? TRUE : FALSE;
    if (bothV2) {
        uint32_t hCs1 = 0u, pCs1 = 0u;
        BOOLEAN wantEe = (UseExtEncap && linkGen4) ? TRUE : FALSE;
        if (NT_SUCCESS(Usb4CfgRead32(Port, 0, NTASI_USB4_CFG_PORT, Port->HostPciePort, (uint16_t)(hostCap + 1u), &hCs1)) &&
            NT_SUCCESS(Usb4CfgRead32(Port, peerRoute, NTASI_USB4_CFG_PORT, Port->PeerPcieUpPort, (uint16_t)(peerCap + 1u), &pCs1))) {
            uint32_t nh = wantEe ? (hCs1 | 1u) : (hCs1 & ~1u);
            uint32_t np = wantEe ? (pCs1 | 1u) : (pCs1 & ~1u);
            (void)Usb4CfgWrite32(Port, 0, NTASI_USB4_CFG_PORT, Port->HostPciePort, (uint16_t)(hostCap + 1u), nh);
            (void)Usb4CfgWrite32(Port, peerRoute, NTASI_USB4_CFG_PORT, Port->PeerPcieUpPort, (uint16_t)(peerCap + 1u), np);
        }
    }

    /* Enable PE (BIT31) on Peer PCIe upstream adapter FIRST, then Host PCIe downstream adapter */
    NTSTATUS e1 = Usb4CfgRead32(Port, peerRoute, NTASI_USB4_CFG_PORT, Port->PeerPcieUpPort, peerCap, &pCs0);
    if (NT_SUCCESS(e1)) {
        e1 = Usb4CfgWrite32(Port, peerRoute, NTASI_USB4_CFG_PORT, Port->PeerPcieUpPort, peerCap, pCs0 | 0x80000000u);
    }
    NTSTATUS e2 = Usb4CfgRead32(Port, 0, NTASI_USB4_CFG_PORT, Port->HostPciePort, hostCap, &hCs0);
    if (NT_SUCCESS(e2)) {
        e2 = Usb4CfgWrite32(Port, 0, NTASI_USB4_CFG_PORT, Port->HostPciePort, hostCap, hCs0 | 0x80000000u);
    }
    if (!NT_SUCCESS(e1) || !NT_SUCCESS(e2)) {
        if (OutErr) *OutErr |= (1u << 12);
        return STATUS_IO_DEVICE_ERROR;
    }
    return STATUS_SUCCESS;
}

static void Usb4ProbeDepth2Routers(PAPPLE_USB4_DEVICE_CONTEXT Ctx, PAPPLE_USB4_PORT_STATE Port);

static void AcioApciecDiagRun(
    PAPPLE_USB4_DEVICE_CONTEXT Ctx,
    PAPPLE_USB4_PORT_STATE Port,
    uint32_t Flags,
    APPLE_USB4_APCIEC_DIAG *Out
)
{
    static const ULONG kRcOff[8]      = { 0x00u, 0x04u, 0x08u, 0x10u, 0x50u, 0x54u, 0x58u, 0x5Cu };
    static const ULONG kPort0Off[16]  = {
        0x080u, 0x0A8u, 0x100u, 0x130u, 0x140u, 0x208u, 0x2A0u, 0x800u,
        0x804u, 0x808u, 0x810u, 0x814u, 0x820u, 0x828u, 0x1088u, 0x108Cu
    };
    static const ULONG kFabricOff[4]  = { 0x00u, 0x04u, 0x08u, 0x10u };
    static const ULONG kLtssmOff[6]   = { 0x00u, 0x04u, 0x08u, 0x0Cu, 0x10u, 0x14u };
    static const ULONG kPcieAdpOff[6] = { 0x00u, 0x04u, 0x08u, 0x0Cu, 0x10u, 0x14u };
    static const ULONG kEcam0Off[8]   = { 0x00u, 0x04u, 0x08u, 0x18u, 0x78u, 0x80u, 0x728u, 0x8BCu };
    static const ULONG kEcam0Lnk[4]   = { 0x7Cu, 0x9Cu, 0x710u, 0x80Cu };
    static const ULONG kEcam1Off[4]   = { 0x00u, 0x04u, 0x08u, 0x18u };

    RtlZeroMemory(Out, sizeof(*Out));
    Out->Present   = Port->Present ? 1u : 0u;
    Out->PortIndex = Port->PortIndex;
    Out->ChipId    = Ctx->ChipId;

    if ((Flags & 1u) != 0u && Port->Present) {
        Out->BringupRun = 1u;

        /* Stage 1: Configure USB4 PCIe tunnel (Peer PE then Host PE) */
        Out->BringupStage = 1u;
        BOOLEAN useEe = ((Flags & 4u) == 0u) ? TRUE : FALSE;
        BOOLEAN useLane32 = ((Flags & 0x80u) == 0u) ? TRUE : FALSE;
        if (NT_SUCCESS(Usb4ConfigurePcieTunnel(Port, useEe, useLane32, &Out->BringupError))) {
            Port->PcieTunnelActive = 1u;
        }

        /* Stage 2: T6050 PCIe-C cold init + Intr2Axi pulse + TUNCTRL 0x1088 release + LTSSM + 1000ms settle */
        Out->BringupStage = 2u;
        if (Ctx->ChipId == 0x6050u) {
            (void)AcioT6050ApciecStartTunnelLink(Ctx, Port, &Out->BringupError);
        }

        /* Stage 3: Configure dart-apciec + ECAM enumeration + PORT_RID2SID + Depth-2 routers */
        Out->BringupStage = 3u;
        AcioPcieBringUp(Ctx, Port);
        Port->D1LanesUnlocked = FALSE;
        Usb4ProbeDepth2Routers(Ctx, Port);
    }

    if (Ctx->Profile != NULL && Ctx->Profile->IsT6050Pmgr && Port->PortIndex < 4u) {
        Out->Pmgr[0] = SafeRead32(Ctx->PmgrCioBase, Ctx->PmgrCioLen, kT6050PmgrCioOff[Port->PortIndex]);
        Out->Pmgr[1] = SafeRead32(Ctx->PmgrCioBase, Ctx->PmgrCioLen, kT6050PmgrPcieOff[Port->PortIndex]);
        Out->Pmgr[2] = SafeRead32(Ctx->PmgrCioSubBase, Ctx->PmgrCioSubLen, kT6050PmgrCioPcieOff[Port->PortIndex]);
        Out->Pmgr[3] = SafeRead32(Ctx->PmgrCioSubBase, Ctx->PmgrCioSubLen, kT6050PmgrCioUsbOff[Port->PortIndex]);
    }
    for (ULONG i = 0; i < 8u; i++)  Out->Rc[i]      = SafeRead32(Port->ApciecRc, Port->ApciecRcLen, kRcOff[i]);
    for (ULONG i = 0; i < 16u; i++) Out->Port0[i]   = SafeRead32(Port->ApciecPort0, Port->ApciecPort0Len, kPort0Off[i]);
    for (ULONG i = 0; i < 4u; i++)  Out->Fabric[i]  = SafeRead32(Port->ApciecFabric, Port->ApciecFabricLen, kFabricOff[i]);
    for (ULONG i = 0; i < 6u; i++)  Out->Ltssm[i]   = SafeRead32(Port->ApciecLtssm, Port->ApciecLtssmLen, kLtssmOff[i]);
    if (Ctx->ChipId == 0x6050u) {
        Out->Ltssm[0] = SafeRead32(Port->ApciecPort0, Port->ApciecPort0Len, APCIEC_PORT_MSICFG);
        Out->Ltssm[1] = SafeRead32(Port->ApciecPort0, Port->ApciecPort0Len, APCIEC_PORT_MSIADDR);
        Out->Ltssm[2] = SafeRead32(Port->ApciecPort0, Port->ApciecPort0Len, APCIEC_PORT_MSIADDR_HI);
        Out->Ltssm[3] = SafeRead32(Port->ApciecPort0, Port->ApciecPort0Len,
                                   APCIEC_PORT_MSIMAP + 4u * T6050_GICV2M_SPI_BASE);
        Out->Ltssm[4] = SafeRead32(Port->ApciecPort0, Port->ApciecPort0Len,
                                   APCIEC_PORT_MSIMAP + 4u * (T6050_GICV2M_SPI_BASE + 1u));
        Out->Ltssm[5] = SafeRead32(Port->ApciecPort0, Port->ApciecPort0Len, APCIEC_PORT_INTSTAT);
    }
    for (ULONG i = 0; i < 6u; i++) Out->PcieAdp[i] = SafeRead32(Port->PcieAdapter, Port->PcieAdapterLen, kPcieAdpOff[i]);
    for (ULONG i = 0; i < 8u; i++)  Out->Ecam0[i]   = SafeRead32(Port->ApciecEcam, Port->ApciecEcamLen, kEcam0Off[i]);
    for (ULONG i = 0; i < 4u; i++)  Out->Ecam0Link[i] = SafeRead32(Port->ApciecEcam, Port->ApciecEcamLen, kEcam0Lnk[i]);
    Out->Ecam0LnkCtl2 = SafeRead32(Port->ApciecEcam, Port->ApciecEcamLen, 0xA0u);
    if (Out->Ecam0[0] != 0xFFFFFFFFu && Out->Ecam0[0] != 0xDEAD0000u &&
        ((Out->Ecam0[3] >> 8) & 0xFFu) == 1u && Port->ApciecEcamLen >= 0x200000u) {
        for (ULONG i = 0; i < 4u; i++) Out->Ecam1[i] = SafeRead32(Port->ApciecEcam, Port->ApciecEcamLen, 0x100000u + kEcam1Off[i]);
    } else {
        for (ULONG i = 0; i < 4u; i++) Out->Ecam1[i] = 0xFFFFFFFFu;
    }

    /* Read USB4 Host/Peer router & PCIe/Lane adapter config space registers */
    if (Port->NhiActive && Port->HostLanePort != 0u) {
        uint64_t peerRoute = (uint64_t)Port->HostLanePort;
        uint16_t hCap = 0u, pCap = 0u;
        (void)Usb4CfgRead32(Port, 0, NTASI_USB4_CFG_SWITCH, 0, 5u, &Out->HostRouterCs5);
        (void)Usb4CfgRead32(Port, 0, NTASI_USB4_CFG_SWITCH, 0, 6u, &Out->HostRouterCs6);
        (void)Usb4CfgRead32(Port, 0, NTASI_USB4_CFG_PORT, Port->HostLanePort, ADP_CS_4, &Out->HostLaneAdpCs4);
        (void)Usb4CfgRead32(Port, 0, NTASI_USB4_CFG_HOPS, Port->HostLanePort, 18u, &Out->HostLaneHop[0]);
        (void)Usb4CfgRead32(Port, 0, NTASI_USB4_CFG_HOPS, Port->HostLanePort, 19u, &Out->HostLaneHop[1]);
        if (Port->HostPciePort != 0u &&
            NT_SUCCESS(Usb4FindPortCap(Port, 0, Port->HostPciePort, ADP_CAP_PCIE, &hCap))) {
            Out->HostPcieCap = hCap;
            (void)Usb4CfgRead32(Port, 0, NTASI_USB4_CFG_PORT, Port->HostPciePort, hCap, &Out->HostPcieCs0);
            (void)Usb4CfgRead32(Port, 0, NTASI_USB4_CFG_PORT, Port->HostPciePort, (uint16_t)(hCap + 1u), &Out->HostPcieCs1);
            (void)Usb4CfgRead32(Port, 0, NTASI_USB4_CFG_PORT, Port->HostPciePort, ADP_CS_4, &Out->HostPcieAdpCs4);
            (void)Usb4CfgRead32(Port, 0, NTASI_USB4_CFG_HOPS, Port->HostPciePort, 16u, &Out->HostPcieHop[0]);
            (void)Usb4CfgRead32(Port, 0, NTASI_USB4_CFG_HOPS, Port->HostPciePort, 17u, &Out->HostPcieHop[1]);
        }
        if (Port->PeerUpLanePort != 0u) {
            (void)Usb4CfgRead32(Port, peerRoute, NTASI_USB4_CFG_PORT, Port->PeerUpLanePort, ADP_CS_4, &Out->PeerLaneAdpCs4);
            (void)Usb4CfgRead32(Port, peerRoute, NTASI_USB4_CFG_HOPS, Port->PeerUpLanePort, 18u, &Out->PeerLaneHop[0]);
            (void)Usb4CfgRead32(Port, peerRoute, NTASI_USB4_CFG_HOPS, Port->PeerUpLanePort, 19u, &Out->PeerLaneHop[1]);
        }
        if (Port->PeerPcieUpPort != 0u &&
            NT_SUCCESS(Usb4FindPortCap(Port, peerRoute, Port->PeerPcieUpPort, ADP_CAP_PCIE, &pCap))) {
            Out->PeerPcieCap = pCap;
            (void)Usb4CfgRead32(Port, peerRoute, NTASI_USB4_CFG_PORT, Port->PeerPcieUpPort, pCap, &Out->PeerPcieCs0);
            (void)Usb4CfgRead32(Port, peerRoute, NTASI_USB4_CFG_PORT, Port->PeerPcieUpPort, (uint16_t)(pCap + 1u), &Out->PeerPcieCs1);
            (void)Usb4CfgRead32(Port, peerRoute, NTASI_USB4_CFG_PORT, Port->PeerPcieUpPort, ADP_CS_4, &Out->PeerPcieAdpCs4);
            (void)Usb4CfgRead32(Port, peerRoute, NTASI_USB4_CFG_HOPS, Port->PeerPcieUpPort, 16u, &Out->PeerPcieHop[0]);
            (void)Usb4CfgRead32(Port, peerRoute, NTASI_USB4_CFG_HOPS, Port->PeerPcieUpPort, 17u, &Out->PeerPcieHop[1]);
        }
        (void)Usb4CfgRead32(Port, peerRoute, NTASI_USB4_CFG_SWITCH, 0, 5u, &Out->PeerRouterCs5);
        (void)Usb4CfgRead32(Port, peerRoute, NTASI_USB4_CFG_SWITCH, 0, 6u, &Out->PeerRouterCs6);
    }

    Out->PcieLinkUp = Port->PcieLinkUp;
    Out->DiscoveredBdfCount = Port->PcieEnum.DiscoveredBdfCount;
    for (uint32_t i = 0; i < Port->PcieEnum.DiscoveredBdfCount && i < 16u; i++) {
        uint16_t bdf = Port->PcieEnum.DiscoveredBdfs[i];
        Out->DiscoveredBdfs[i] = bdf;
        ULONG ecamOff = ((ULONG)((bdf >> 8) & 0xFFu) << 20) |
                        ((ULONG)((bdf >> 3) & 0x1Fu) << 15) |
                        ((ULONG)(bdf & 0x7u) << 12);
        Out->DiscoveredIds[i]   = SafeRead32(Port->ApciecEcam, Port->ApciecEcamLen, ecamOff);
        Out->DiscoveredClass[i] = SafeRead32(Port->ApciecEcam, Port->ApciecEcamLen, ecamOff + 0x08u);
        uint32_t hdr = SafeRead32(Port->ApciecEcam, Port->ApciecEcamLen, ecamOff + 0x0Cu);
        uint8_t ht = (uint8_t)((hdr >> 16) & 0x7Fu);
        Out->DiscoveredExtra[i] = SafeRead32(Port->ApciecEcam, Port->ApciecEcamLen,
                                             ecamOff + ((ht == 1u) ? 0x18u : 0x10u));
    }
    Out->D2Count = (Port->D2Count <= 3u) ? Port->D2Count : 3u;
    for (uint32_t i = 0; i < Out->D2Count; i++) {
        Out->D2[i].Route            = Port->D2[i].Route;
        Out->D2[i].VendorId         = Port->D2[i].VendorId;
        Out->D2[i].DeviceId         = Port->D2[i].DeviceId;
        Out->D2[i].Usb4Version      = Port->D2[i].Usb4Version;
        Out->D2[i].ParentDownLane   = Port->D2[i].ParentDownLane;
        Out->D2[i].UpLane           = Port->D2[i].UpLane;
        Out->D2[i].ParentPcieDown   = Port->D2[i].ParentPcieDown;
        Out->D2[i].PcieUp           = Port->D2[i].PcieUp;
        Out->D2[i].ParentUsb3Down   = Port->D2[i].ParentUsb3Down;
        Out->D2[i].Usb3Up           = Port->D2[i].Usb3Up;
        Out->D2[i].PcieTunnelActive = Port->D2[i].PcieTunnelActive;
        Out->D2[i].Usb3TunnelActive = Port->D2[i].Usb3TunnelActive;
        Out->D2[i].LinkWidth        = Port->D2[i].LinkWidth;
        Out->D2[i].LinkSpeedGbps    = Port->D2[i].LinkSpeedGbps;
    }
}

static void AcioDartFlushAll(volatile uint8_t *DartBase, uint32_t VerMaj, uint32_t VerMin)
{
    if (VerMaj >= 3u) {
        /* Gen3 DART (T8152) uses a separate TLBI aperture rather than v2.x
         * DART_CTC_FLUSH/DART_TLB_CMD; never write legacy flush registers. */
        KeMemoryBarrier();
        return;
    }
    BOOLEAN isV22 = (VerMaj > 2u || (VerMaj == 2u && VerMin >= 2u)) ? TRUE : FALSE;
    uint32_t params2 = RegRead32(DartBase, DART_PARAMS2);
    if (isV22 && (params2 & DART_PARAMS2_CTC) != 0) {
        RegWrite32(DartBase, DART_CTC_FLUSH, 1u);
    }
    uint32_t cmd = isV22 ? (DART_TLB_CMD_V2 | DART_TLB_CMD_STT | DART_TLB_CMD_FLUSH_ALL)
                         : DART_TLB_CMD_FLUSH_ALL;
    RegWrite32(DartBase, DART_TLB_CMD, cmd);
    (void)PollReg32(DartBase, DART_TLB_CMD, DART_TLB_CMD_BUSY, 0, 50000);
    if (isV22) {
        (void)PollReg32(DartBase, DART_TLB_BUSY2, 1u, 0, 50000);
    }
}

static NTSTATUS AcioDartStart(PAPPLE_USB4_DEVICE_CONTEXT Ctx, PAPPLE_USB4_PORT_STATE Port)
{
    NTSTATUS st = AcioDartAllocate(Port);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    (void)ApplyHandoffSection(Ctx, AURA_USBC_SEC_DART_ACIO, (uint16_t)Port->PortIndex,
                              Port->DartAcio, Port->DartAcioLen);

    uint32_t p3 = RegRead32(Port->DartAcio, DART_PARAMS3);
    uint32_t p4 = RegRead32(Port->DartAcio, DART_PARAMS4);
    uint32_t vaWidth = (p3 >> 16) & 0x3Fu;
    uint32_t numSids = p4 & 0x1FFu;
    if (numSids == 0 || numSids > 64u) {
        numSids = 28u;
    }

    BOOLEAN fourLevel = (vaWidth > 36u) ? TRUE : FALSE;
    Port->Dart.FourLevel = fourLevel;

    /* Build APPLE_DART2 16 KiB page tables mapping USB4_DMA_IOVA_BASE .. +64 KiB */
    RtlZeroMemory(Port->Dart.L1Virt, USB4_DART_PAGE_SIZE);
    RtlZeroMemory(Port->Dart.L2Virt, USB4_DART_PAGE_SIZE);
    RtlZeroMemory(Port->Dart.L3Virt, USB4_DART_PAGE_SIZE);

    uint64_t l2Pte = (((uint64_t)Port->Dart.L2Phys.QuadPart >> 4) & DART2_PTE_PADDR_MASK) | DART2_PTE_VALID;
    uint64_t l3Pte = (((uint64_t)Port->Dart.L3Phys.QuadPart >> 4) & DART2_PTE_PADDR_MASK) | DART2_PTE_VALID;

    uint32_t l1Idx = (uint32_t)((USB4_DMA_IOVA_BASE >> 36) & 0x7FFu);
    uint32_t l2Idx = (uint32_t)((USB4_DMA_IOVA_BASE >> 25) & 0x7FFu);
    uint32_t l3Base = (uint32_t)((USB4_DMA_IOVA_BASE >> 14) & 0x7FFu);

    Port->Dart.L1Virt[l1Idx] = l2Pte;
    Port->Dart.L2Virt[l2Idx] = l3Pte;
    for (uint32_t pg = 0; pg < USB4_DMA_POOL_PAGES; pg++) {
        uint64_t pa = (uint64_t)Port->Dart.DmaPoolPhys.QuadPart + (uint64_t)pg * USB4_DART_PAGE_SIZE;
        Port->Dart.L3Virt[l3Base + pg] =
            ((pa >> 4) & DART2_PTE_PADDR_MASK) | DART2_PTE_SUBPAGE_END | DART2_PTE_VALID;
    }
    KeMemoryBarrier();

    uint64_t rootPa = fourLevel ? (uint64_t)Port->Dart.L1Phys.QuadPart : (uint64_t)Port->Dart.L2Phys.QuadPart;
    uint32_t ttbrVal = (uint32_t)(((rootPa >> 14) << 2) | DART_TTBR_VALID);
    uint32_t tcrTrans = DART_TCR_TRANSLATE | (fourLevel ? DART_TCR_FOUR_LEVEL : 0u);

    /* Unprotect TTBR/TCR, disable all streams first, program SIDs 0..11, 16..27 & bypass 15 */
    RegWrite32(Port->DartAcio, DART_UNPROTECT, 1u);
    RegWrite32(Port->DartAcio, DART_DISABLE_STREAMS, 0xFFFFFFFFu);

    uint32_t sidMask = (1u << 15);
    for (uint32_t sid = 0; sid < numSids; sid++) {
        if (sid == 15u) {
            RegWrite32(Port->DartAcio, DART_TTBR(sid), 0u);
            RegWrite32(Port->DartAcio, DART_TCR(sid), DART_TCR_BYPASS_DART | DART_TCR_BYPASS_DAPF);
        } else if (sid < 12u || (sid >= 16u && sid < 28u)) {
            RegWrite32(Port->DartAcio, DART_TTBR(sid), ttbrVal);
            RegWrite32(Port->DartAcio, DART_TCR(sid), tcrTrans);
            sidMask |= (1u << sid);
        } else {
            RegWrite32(Port->DartAcio, DART_TTBR(sid), 0u);
            RegWrite32(Port->DartAcio, DART_TCR(sid), 0u);
        }
    }

    uint32_t verMaj = (p3 >> 8) & 0xFFu;
    uint32_t verMin = p3 & 0xFFu;
    Port->DartIsV24 = ((verMaj > 2u || (verMaj == 2u && verMin >= 4u)) &&
                       Port->DartAcioLen >= 0x4300u) ? TRUE : FALSE;

    RegWrite32(Port->DartAcio, DART_ENABLE_STREAMS, sidMask);
    AcioDartFlushAll(Port->DartAcio, verMaj, verMin);

    /* Clear any stale error status (keep IRQs masked while polled; faults are read in PollAllPorts).
     * Never touch +0x4200/+0x4204 on DART v2.0 (0x4000 MMIO aperture). */
    if (Port->DartIsV24) {
        RegWrite32(Port->DartAcio, DART_V24_ERR_IRQ_ENABLE, 0u);
        RegWrite32(Port->DartAcio, DART_V24_ERR_IRQ_STATUS, 0xFFFFFFFFu);
    } else {
        uint32_t err0 = RegRead32(Port->DartAcio, DART_T8110_ERROR);
        if ((err0 & DART_T8110_ERROR_FLAG) != 0) {
            RegWrite32(Port->DartAcio, DART_T8110_ERROR, err0);
        }
    }

    Port->LastDartP1 = RegRead32(Port->DartAcio, DART_PARAMS1);
    Port->LastDartP2 = RegRead32(Port->DartAcio, DART_PARAMS2);
    Port->LastDartP3 = p3;
    Port->DartActive = TRUE;
    USB4_LOG(DPFLTR_INFO_LEVEL, "port%u: DART v%u.%u ready (va=%u levels=%u sids=%u mask=0x%08x ttbr=0x%08x)\n",
             Port->PortIndex, verMaj, verMin, vaWidth, fourLevel ? 4u : 3u, numSids, sidMask, ttbrVal);
    return STATUS_SUCCESS;
}

static void AcioDartStop(PAPPLE_USB4_PORT_STATE Port)
{
    if (!Port->DartActive || !Port->DartAcio || !Port->Powered || !Port->CioResetDone) {
        Port->DartActive = FALSE;
        return;
    }
    uint32_t p3 = RegRead32(Port->DartAcio, DART_PARAMS3);
    uint32_t p4 = RegRead32(Port->DartAcio, DART_PARAMS4);
    uint32_t numSids = p4 & 0x1FFu;
    if (numSids == 0 || numSids > 64u) {
        numSids = 28u;
    }
    uint32_t verMaj = (p3 >> 8) & 0xFFu;
    uint32_t verMin = p3 & 0xFFu;

    RegWrite32(Port->DartAcio, DART_UNPROTECT, 1u);
    RegWrite32(Port->DartAcio, DART_DISABLE_STREAMS, 0xFFFFFFFFu);
    for (uint32_t sid = 0; sid < numSids; sid++) {
        RegWrite32(Port->DartAcio, DART_TTBR(sid), 0u);
        RegWrite32(Port->DartAcio, DART_TCR(sid), 0u);
    }
    AcioDartFlushAll(Port->DartAcio, verMaj, verMin);
    KeMemoryBarrier();
    Port->DartActive = FALSE;
}

/* -------------------------------------------------------------------------
 * Type-7 NHI Control Ring 0 Transport
 * ------------------------------------------------------------------------- */

static NTSTATUS AcioNhiStart(PAPPLE_USB4_DEVICE_CONTEXT Ctx, PAPPLE_USB4_PORT_STATE Port)
{
    (void)ApplyHandoffSection(Ctx, AURA_USBC_SEC_ACIO_NHI, (uint16_t)Port->PortIndex,
                              Port->Nhi, Port->NhiLen);

    uint32_t hopCount = RegRead32(Port->Nhi, NHI_HOP_COUNT) & 0x3FFu;
    if (hopCount == 0 || hopCount > 16u) {
        USB4_LOG(DPFLTR_ERROR_LEVEL, "port%u: invalid NHI hop_count=%u\n", Port->PortIndex, hopCount);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    Port->HopCount = hopCount;

    RtlZeroMemory(Port->TxRing, USB4_TX_RING_ENTRIES * sizeof(USB4_NHI_DESC));
    RtlZeroMemory(Port->RxRing, USB4_RX_RING_ENTRIES * sizeof(USB4_NHI_DESC));
    Port->TxProd = 0;
    Port->RxCons = 0;
    Port->RxProd = USB4_RX_RING_ENTRIES - 1u;

    /* Pre-post all RX descriptors (leaving 1 slot gap between prod & cons) */
    for (uint32_t i = 0; i < USB4_RX_RING_ENTRIES; i++) {
        Port->RxRing[i].Address = Port->RxBufsIova + (uint64_t)i * USB4_FRAME_STRIDE;
        Port->RxRing[i].Metadata = NHI_DESC_REQ_STS | NHI_DESC_IRQ_EN;
        Port->RxRing[i].Reserved = 0;
    }
    KeMemoryBarrier();

    /* Configure TX Ring 0 */
    RegWrite32(Port->Nhi, NHI_TX_RING_BASE + NHI_RING_OPTIONS, 0u);
    RegWrite32(Port->Nhi, NHI_TX_RING_BASE + NHI_RING_DESC_LO, (uint32_t)(Port->TxRingIova & 0xFFFFFFFFULL));
    RegWrite32(Port->Nhi, NHI_TX_RING_BASE + NHI_RING_DESC_HI, (uint32_t)(Port->TxRingIova >> 32));
    RegWrite32(Port->Nhi, NHI_TX_RING_BASE + NHI_RING_SIZE_REG, USB4_TX_RING_ENTRIES);
    RegWrite32(Port->Nhi, NHI_TX_RING_BASE + NHI_RING_PROD_CONS, 0u);
    RegWrite32(Port->Nhi, NHI_TX_RING_BASE + NHI_RING_PARAM, 2u); /* Control ring 0 credits = 2 */
    RegWrite32(Port->Nhi, NHI_TX_RING_BASE + NHI_RING_OPTIONS, NHI_OPT_VALID | NHI_OPT_RAW);

    /* Configure RX Ring 0 (Type 7 keeps SOF/EOF PDF masks inside RX ring +0x14 only;
     * ACIO v1 on T6031 also requires writing sof_eof_mask to pdf_base + hop * 0x4000). */
    RegWrite32(Port->Nhi, NHI_RX_RING_BASE + NHI_RING_OPTIONS, 0u);
    RegWrite32(Port->Nhi, NHI_RX_RING_BASE + NHI_RING_DESC_LO, (uint32_t)(Port->RxRingIova & 0xFFFFFFFFULL));
    RegWrite32(Port->Nhi, NHI_RX_RING_BASE + NHI_RING_DESC_HI, (uint32_t)(Port->RxRingIova >> 32));
    RegWrite32(Port->Nhi, NHI_RX_RING_BASE + NHI_RING_SIZE_REG,
               ((uint32_t)USB4_FRAME_STRIDE << 16) | USB4_RX_RING_ENTRIES);
    RegWrite32(Port->Nhi, NHI_RX_RING_BASE + NHI_RING_PARAM, 0xFFFFFFFFu);
    if (Port->Pdf != NULL && Port->PdfLen >= 4u) {
        RegWrite32(Port->Pdf, 0u, 0xFFFFFFFFu);
    }
    RegWrite32(Port->Nhi, NHI_RX_RING_BASE + NHI_RING_OPTIONS, NHI_OPT_VALID | NHI_OPT_RAW);
    RegWrite32(Port->Nhi, NHI_RX_RING_BASE + NHI_RING_PROD_CONS, Port->RxProd & 0xFFFFu);

    /* Clear any pending NHI IRQ status; keep IRQs masked while control ring 0 runs polled */
    RegWrite32(Port->Nhi, NHI_IRQ_STATUS, 0xFFFFFFFFu);
    RegWrite32(Port->Nhi, NHI_IRQ_ENABLE, 0u);

    Port->NhiActive = TRUE;
    USB4_LOG(DPFLTR_INFO_LEVEL, "port%u: Type-7 NHI ring 0 started (hops=%u)\n", Port->PortIndex, hopCount);
    return STATUS_SUCCESS;
}

static void AcioNhiDataStop(PAPPLE_USB4_PORT_STATE Port, BOOLEAN DisableHops);

static void AcioNhiStop(PAPPLE_USB4_PORT_STATE Port)
{
    /* Always fence Ring 1 / AppleUsb4Net spinlocks even if NhiActive is FALSE. */
    AcioNhiDataStop(Port, FALSE);
    if (!Port->NhiActive || !Port->Nhi || !Port->Powered || !Port->CioResetDone) {
        Port->NhiActive = FALSE;
        return;
    }
    RegWrite32(Port->Nhi, NHI_IRQ_ENABLE, 0u);
    RegWrite32(Port->Nhi, NHI_TX_RING_BASE + NHI_RING_OPTIONS, 0u);
    RegWrite32(Port->Nhi, NHI_RX_RING_BASE + NHI_RING_OPTIONS, 0u);
    KeMemoryBarrier();
    DelayUs(1000);
    Port->NhiActive = FALSE;
}

static NTSTATUS NhiTxSubmit(PAPPLE_USB4_PORT_STATE Port, uint8_t Pdf, const uint8_t *Data, uint32_t Len)
{
    if (!Port->NhiActive || Len == 0 || Len > USB4_FRAME_STRIDE) {
        return STATUS_INVALID_PARAMETER;
    }
    uint32_t idx = Port->TxProd;
    uint8_t *buf = Port->TxBufs + idx * USB4_FRAME_STRIDE;
    RtlCopyMemory(buf, Data, Len);

    Port->TxRing[idx].Address = Port->TxBufsIova + (uint64_t)idx * USB4_FRAME_STRIDE;
    Port->TxRing[idx].Metadata = (Len & 0xFFFu) |
                                 (((uint32_t)Pdf & 0xFu) << NHI_DESC_EOF_SHIFT) |
                                 (((uint32_t)Pdf & 0xFu) << NHI_DESC_SOF_SHIFT) |
                                 NHI_DESC_REQ_STS | NHI_DESC_IRQ_EN;
    Port->TxRing[idx].Reserved = 0;
    KeMemoryBarrier();

    Port->TxProd = (idx + 1u) % USB4_TX_RING_ENTRIES;
    RegWrite32(Port->Nhi, NHI_TX_RING_BASE + NHI_RING_PROD_CONS, Port->TxProd << 16);
    Port->TxPackets++;

    /* Wait for TX descriptor completion without pinning CPU on unplug */
    uint64_t startUs = NowUs();
    uint64_t deadline = startUs + 100000ULL;
    while (NowUs() < deadline) {
        if ((Port->TxRing[idx].Metadata & NHI_DESC_COMPLETED) != 0) {
            return STATUS_SUCCESS;
        }
        if (!Port->NhiActive) {
            return STATUS_DEVICE_NOT_READY;
        }
        DelayPollUs(50u, startUs);
    }
    return STATUS_IO_TIMEOUT;
}

static BOOLEAN NhiRxPop(PAPPLE_USB4_PORT_STATE Port, uint8_t *OutPdf, uint8_t *OutData, uint32_t *OutLen)
{
    if (!Port->NhiActive) {
        return FALSE;
    }
    uint32_t idx = Port->RxCons;
    uint32_t meta = Port->RxRing[idx].Metadata;
    if ((meta & NHI_DESC_COMPLETED) == 0) {
        return FALSE;
    }
    KeMemoryBarrier();

    uint32_t len = meta & 0xFFFu;
    if (len == 0) len = USB4_FRAME_STRIDE;
    if (len > USB4_FRAME_STRIDE) len = USB4_FRAME_STRIDE;
    *OutPdf = (uint8_t)((meta >> NHI_DESC_EOF_SHIFT) & 0xFu);
    *OutLen = len;
    RtlCopyMemory(OutData, Port->RxBufs + idx * USB4_FRAME_STRIDE, len);
    Port->RxPackets++;

    /* Re-post descriptor */
    Port->RxRing[idx].Address = Port->RxBufsIova + (uint64_t)idx * USB4_FRAME_STRIDE;
    Port->RxRing[idx].Metadata = NHI_DESC_REQ_STS | NHI_DESC_IRQ_EN;
    Port->RxRing[idx].Reserved = 0;
    KeMemoryBarrier();

    Port->RxCons = (idx + 1u) % USB4_RX_RING_ENTRIES;
    Port->RxProd = idx;
    RegWrite32(Port->Nhi, NHI_RX_RING_BASE + NHI_RING_PROD_CONS, Port->RxProd & 0xFFFFu);
    return TRUE;
}

static void Usb4AckNotification(PAPPLE_USB4_PORT_STATE Port, const uint8_t *ErrWire, uint32_t ErrLen)
{
    if (ErrLen < 8u) {
        return;
    }
    /* USB4 Spec 6.4.2.4: Notification Acknowledgement Packet (PDF = 4, 12 bytes) */
    uint32_t w0 = (((uint32_t)ErrWire[0] << 24) | ((uint32_t)ErrWire[1] << 16) |
                   ((uint32_t)ErrWire[2] << 8) | ErrWire[3]) & 0x3FFFFFu;
    uint32_t w1 = ((uint32_t)ErrWire[4] << 24) | ((uint32_t)ErrWire[5] << 16) |
                  ((uint32_t)ErrWire[6] << 8) | ErrWire[7];
    uint8_t ack[12];
    ack[0] = (uint8_t)(w0 >> 24); ack[1] = (uint8_t)(w0 >> 16); ack[2] = (uint8_t)(w0 >> 8); ack[3] = (uint8_t)w0;
    ack[4] = (uint8_t)(w1 >> 24); ack[5] = (uint8_t)(w1 >> 16); ack[6] = (uint8_t)(w1 >> 8); ack[7] = (uint8_t)w1;
    uint32_t crc = ntasi_usb4_crc32c(ack, 8u);
    ack[8] = (uint8_t)(crc >> 24); ack[9] = (uint8_t)(crc >> 16); ack[10] = (uint8_t)(crc >> 8); ack[11] = (uint8_t)crc;
    (void)NhiTxSubmit(Port, USB4_PDF_NOTIFY, ack, 12u);
}

static void Usb4AckPlugEvent(PAPPLE_USB4_PORT_STATE Port, const uint8_t *EvtWire, uint32_t EvtLen)
{
    if (EvtLen < 12u) {
        return;
    }
    /* Event header: [0..3] route_hi (with bit 31), [4..7] route_lo, [8..11] bit[31]=unplug, bits[5:0]=port */
    uint32_t w0 = (((uint32_t)EvtWire[0] << 24) | ((uint32_t)EvtWire[1] << 16) |
                   ((uint32_t)EvtWire[2] << 8) | EvtWire[3]) & 0x3FFFFFu;
    uint32_t w1 = ((uint32_t)EvtWire[4] << 24) | ((uint32_t)EvtWire[5] << 16) |
                  ((uint32_t)EvtWire[6] << 8) | EvtWire[7];
    uint32_t w2 = ((uint32_t)EvtWire[8] << 24) | ((uint32_t)EvtWire[9] << 16) |
                  ((uint32_t)EvtWire[10] << 8) | EvtWire[11];
    uint32_t evtPort = w2 & 0x3Fu;
    uint32_t unplug = (w2 >> 31) & 1u;
    uint32_t pg = unplug ? 3u : 2u; /* TB_CFG_ERROR_PG_HOT_UNPLUG : HOT_PLUG */
    uint32_t errWord = 7u | ((evtPort & 0x3Fu) << 8) | (pg << 30); /* error=7 ACK_PLUG_EVENT */

    uint8_t ack[16];
    ack[0] = (uint8_t)(w0 >> 24); ack[1] = (uint8_t)(w0 >> 16); ack[2] = (uint8_t)(w0 >> 8); ack[3] = (uint8_t)w0;
    ack[4] = (uint8_t)(w1 >> 24); ack[5] = (uint8_t)(w1 >> 16); ack[6] = (uint8_t)(w1 >> 8); ack[7] = (uint8_t)w1;
    ack[8] = (uint8_t)(errWord >> 24); ack[9] = (uint8_t)(errWord >> 16); ack[10] = (uint8_t)(errWord >> 8); ack[11] = (uint8_t)errWord;
    uint32_t crc = ntasi_usb4_crc32c(ack, 12u);
    ack[12] = (uint8_t)(crc >> 24); ack[13] = (uint8_t)(crc >> 16); ack[14] = (uint8_t)(crc >> 8); ack[15] = (uint8_t)crc;
    (void)NhiTxSubmit(Port, USB4_PDF_ERROR, ack, 16u);
}

static uint32_t ReadBe32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void WriteBe32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static void Usb4SendWords(PAPPLE_USB4_PORT_STATE Port, uint8_t Pdf, const uint32_t *Words, uint32_t WordCount)
{
    if (WordCount == 0 || (WordCount + 1u) * 4u > USB4_FRAME_STRIDE) {
        return;
    }
    uint8_t wire[USB4_FRAME_STRIDE];
    for (uint32_t i = 0; i < WordCount; i++) {
        WriteBe32(wire + 4u * i, Words[i]);
    }
    uint32_t crc = ntasi_usb4_crc32c(wire, 4u * WordCount);
    WriteBe32(wire + 4u * WordCount, crc);
    (void)NhiTxSubmit(Port, Pdf, wire, 4u * (WordCount + 1u));
}

/* XDomain Discovery Protocol (XDP) UUID: b638d70e-42ff-40bb-97c2-90e2c0b2ff07 (LE u32 words) */
static const uint32_t gXdpProtoUuid[4] = { 0x0ed738b6u, 0xbb40ff42u, 0xe290c297u, 0x07ffb2c0u };
/* ThunderboltIP / USB4NET protocol UUID: 798f589e-3616-8a47-97c6-5664a920c8dd (LE u32 words) */
static const uint32_t gTbIpSvcUuid[4]  = { 0x9e588f79u, 0x478a1636u, 0x6456c697u, 0xddc820a9u };

/* XDomain root property block advertising ThunderboltIP / USB4NET ("network" directory).
 * Exact packed layout verified against Linux drivers/thunderbolt/test.c:2646-2700. */
static const uint32_t gLocalPropBlock[] = {
    0x55584401u, /* "UXD" v1 */
    0x0000001cu, /* Root dir len = 7 entries * 4 dwords = 28 */
    0x76656e64u, 0x6f726964u, 0x76000001u, 0x00001d6bu, /* vendorid (imm) = 0x1d6b */
    0x76656e64u, 0x6f726964u, 0x74000003u, 0x0000001eu, /* vendorid (text @ 30, len 3) */
    0x64657669u, 0x63656964u, 0x76000001u, 0x00000004u, /* deviceid (imm) = 0x0004 */
    0x64657669u, 0x63656964u, 0x74000003u, 0x00000021u, /* deviceid (text @ 33, len 3) */
    0x64657669u, 0x63657276u, 0x76000001u, 0x80000100u, /* devicerv (imm) */
    0x6d617868u, 0x6f706964u, 0x76000001u, 0x0000000fu, /* maxhopid (imm) = 15 */
    0x6e657477u, 0x6f726b00u, 0x44000014u, 0x00000025u, /* network (dir @ 37, len 20) */
    0x4175726fu, 0x72610000u, 0x00000000u,              /* "Aurora" */
    0x57696e64u, 0x6f777331u, 0x31000000u,              /* "Windows11" */
    0x00000000u,                                        /* dir padding */
    0xca8961c6u, 0x9541ce1cu, 0x5949b8bdu, 0x4f5a5f2eu, /* tbnet_dir_uuid */
    0x70727463u, 0x69640000u, 0x76000001u, 0x00000001u, /* prtcid   = 1 */
    0x70727463u, 0x76657273u, 0x76000001u, 0x00000001u, /* prtcvers = 1 */
    0x70727463u, 0x72657673u, 0x76000001u, 0x00000001u, /* prtcrevs = 1 */
    0x70727463u, 0x73746e73u, 0x76000001u, (TBNET_E2E | TBNET_MATCH_FRAGS_ID), /* prtcstns = 0x3 */
};

static BOOLEAN UuidEq4(const uint32_t a[4], const uint32_t b[4])
{
    return (a[0] == b[0] && a[1] == b[1] && a[2] == b[2] && a[3] == b[3]) ? TRUE : FALSE;
}

static void Usb4SendXDomainUuidReq(PAPPLE_USB4_PORT_STATE Port)
{
    uint32_t w[8];
    w[0] = 0u;
    w[1] = (uint32_t)Port->HostLanePort;
    w[2] = 5u; /* 5 payload dwords after xd_hdr, seq=0 */
    w[3] = gXdpProtoUuid[0];
    w[4] = gXdpProtoUuid[1];
    w[5] = gXdpProtoUuid[2];
    w[6] = gXdpProtoUuid[3];
    w[7] = 12u; /* UUID_REQUEST */
    Usb4SendWords(Port, USB4_PDF_XDOMAIN_REQ, w, 8u);
}

static void Usb4SendXDomainPropsChanged(PAPPLE_USB4_PORT_STATE Port)
{
    uint32_t w[12];
    uint32_t seq = (uint32_t)(Port->TbIpSeq++ & 0x3u);
    w[0] = 0u;
    w[1] = (uint32_t)Port->HostLanePort;
    w[2] = (seq << 27) | 9u;
    w[3] = gXdpProtoUuid[0];
    w[4] = gXdpProtoUuid[1];
    w[5] = gXdpProtoUuid[2];
    w[6] = gXdpProtoUuid[3];
    w[7] = 5u; /* PROPERTIES_CHANGED_REQUEST */
    w[8]  = Port->LocalDomainUuid[0];
    w[9]  = Port->LocalDomainUuid[1];
    w[10] = Port->LocalDomainUuid[2];
    w[11] = Port->LocalDomainUuid[3];
    Usb4SendWords(Port, USB4_PDF_XDOMAIN_REQ, w, 12u);
}

static void Usb4SendXDomainPropsReq(PAPPLE_USB4_PORT_STATE Port, uint16_t Offset)
{
    uint32_t w[17];
    uint32_t seq = (uint32_t)(Port->TbIpSeq++ & 0x3u);
    w[0] = 0u;
    w[1] = (uint32_t)Port->HostLanePort;
    w[2] = (seq << 27) | 14u;
    w[3] = gXdpProtoUuid[0];
    w[4] = gXdpProtoUuid[1];
    w[5] = gXdpProtoUuid[2];
    w[6] = gXdpProtoUuid[3];
    w[7] = 3u; /* PROPERTIES_REQUEST */
    w[8]  = Port->LocalDomainUuid[0];
    w[9]  = Port->LocalDomainUuid[1];
    w[10] = Port->LocalDomainUuid[2];
    w[11] = Port->LocalDomainUuid[3];
    w[12] = Port->PeerUuid[0];
    w[13] = Port->PeerUuid[1];
    w[14] = Port->PeerUuid[2];
    w[15] = Port->PeerUuid[3];
    w[16] = (uint32_t)Offset; /* low16 = offset, high16 = reserved(0) */
    Port->LastXdpPropsReqUs = NowUs();
    Usb4SendWords(Port, USB4_PDF_XDOMAIN_REQ, w, 17u);
}

static void Usb4SendTbIpLogin(PAPPLE_USB4_PORT_STATE Port)
{
    uint32_t w[23];
    RtlZeroMemory(w, sizeof(w));
    uint32_t seq = (uint32_t)(Port->TbIpSeq++ & 0x3u);
    w[0] = 0u;
    w[1] = (uint32_t)Port->HostLanePort;
    w[2] = (seq << 27) | 20u; /* (92 - 12) / 4 = 20 */
    w[3] = gTbIpSvcUuid[0];
    w[4] = gTbIpSvcUuid[1];
    w[5] = gTbIpSvcUuid[2];
    w[6] = gTbIpSvcUuid[3];
    w[7]  = Port->LocalDomainUuid[0];
    w[8]  = Port->LocalDomainUuid[1];
    w[9]  = Port->LocalDomainUuid[2];
    w[10] = Port->LocalDomainUuid[3];
    w[11] = Port->PeerUuid[0];
    w[12] = Port->PeerUuid[1];
    w[13] = Port->PeerUuid[2];
    w[14] = Port->PeerUuid[3];
    w[15] = TBIP_TYPE_LOGIN;
    w[16] = ++Port->TbIpCmdId;
    w[17] = 1u; /* TBIP_LOGIN_PROTO_VERSION */
    w[18] = (uint32_t)Port->LocalTxHop;
    Port->LastTbIpLoginUs = NowUs();
    /* ThunderboltIP uses PDF=7 (USB4_PDF_XDOMAIN_RESP) for both requests and responses */
    Usb4SendWords(Port, USB4_PDF_XDOMAIN_RESP, w, 23u);
}

static void Usb4SendTbIpLoginResp(PAPPLE_USB4_PORT_STATE Port, uint32_t RouteHi, uint32_t RouteLo,
                                  uint32_t Seq, uint32_t CommandId)
{
    uint32_t w[25];
    RtlZeroMemory(w, sizeof(w));
    w[0] = RouteHi;
    w[1] = RouteLo;
    w[2] = ((Seq & 0x3u) << 27) | 22u; /* (100 - 12) / 4 = 22 */
    w[3] = gTbIpSvcUuid[0];
    w[4] = gTbIpSvcUuid[1];
    w[5] = gTbIpSvcUuid[2];
    w[6] = gTbIpSvcUuid[3];
    w[7]  = Port->LocalDomainUuid[0];
    w[8]  = Port->LocalDomainUuid[1];
    w[9]  = Port->LocalDomainUuid[2];
    w[10] = Port->LocalDomainUuid[3];
    w[11] = Port->PeerUuid[0];
    w[12] = Port->PeerUuid[1];
    w[13] = Port->PeerUuid[2];
    w[14] = Port->PeerUuid[3];
    w[15] = TBIP_TYPE_LOGIN_RESPONSE;
    w[16] = CommandId;
    w[17] = 0u; /* status = OK */
    /* Wire order matches macOS AppleThunderboltIP: network byte order (mac[0..3], mac[4..5]<<16) */
    w[18] = ((uint32_t)Port->LocalMac[0] << 24) | ((uint32_t)Port->LocalMac[1] << 16) |
            ((uint32_t)Port->LocalMac[2] << 8)  | (uint32_t)Port->LocalMac[3];
    w[19] = ((uint32_t)Port->LocalMac[4] << 24) | ((uint32_t)Port->LocalMac[5] << 16);
    w[20] = 6u; /* ETH_ALEN */
    Usb4SendWords(Port, USB4_PDF_XDOMAIN_RESP, w, 25u);
}

static void Usb4SendTbIpStatus(PAPPLE_USB4_PORT_STATE Port, uint32_t RouteHi, uint32_t RouteLo,
                               uint32_t Seq, uint32_t CommandId, uint32_t StatusVal)
{
    uint32_t w[18];
    RtlZeroMemory(w, sizeof(w));
    w[0] = RouteHi;
    w[1] = RouteLo;
    w[2] = ((Seq & 0x3u) << 27) | 15u; /* (72 - 12) / 4 = 15 */
    w[3] = gTbIpSvcUuid[0];
    w[4] = gTbIpSvcUuid[1];
    w[5] = gTbIpSvcUuid[2];
    w[6] = gTbIpSvcUuid[3];
    w[7]  = Port->LocalDomainUuid[0];
    w[8]  = Port->LocalDomainUuid[1];
    w[9]  = Port->LocalDomainUuid[2];
    w[10] = Port->LocalDomainUuid[3];
    w[11] = Port->PeerUuid[0];
    w[12] = Port->PeerUuid[1];
    w[13] = Port->PeerUuid[2];
    w[14] = Port->PeerUuid[3];
    w[15] = TBIP_TYPE_STATUS;
    w[16] = CommandId;
    w[17] = StatusVal;
    Usb4SendWords(Port, USB4_PDF_XDOMAIN_RESP, w, 18u);
}

static void Usb4ParsePeerPropsBlock(PAPPLE_USB4_PORT_STATE Port)
{
    const uint32_t *b = Port->XDomainPeerProps;
    uint32_t n = Port->XDomainPeerPropsLen;
    if (n < 6u || b[0] != 0x55584401u) {
        return;
    }
    uint32_t rootLen = b[1];
    if (2u + rootLen > n) {
        rootLen = n - 2u;
    }
    for (uint32_t off = 2u; off + 4u <= 2u + rootLen; off += 4u) {
        uint32_t kh = b[off + 0u];
        uint32_t kl = b[off + 1u];
        uint32_t tl = b[off + 2u];
        uint32_t val = b[off + 3u];
        uint8_t type = (uint8_t)(tl >> 24);
        uint16_t len = (uint16_t)(tl & 0xFFFFu);
        if (type == 0x44u /* DIRECTORY */ && kh == 0x6e657477u && kl == 0x6f726b00u /* "network" */ &&
            val + len <= n && len >= 4u) {
            /* Match by key="network" + prtcid==1 (macOS uses a per-boot directory UUID) */
            uint32_t prtcId = 0u, prtcVers = 0u, prtcStns = 0u;
            for (uint32_t d = val + 4u; d + 4u <= val + len; d += 4u) {
                if ((b[d + 2u] >> 24) != 0x76u) continue;
                if (b[d + 0u] == 0x70727463u && b[d + 1u] == 0x69640000u) prtcId = b[d + 3u];
                else if (b[d + 0u] == 0x70727463u && b[d + 1u] == 0x76657273u) prtcVers = b[d + 3u];
                else if (b[d + 0u] == 0x70727463u && b[d + 1u] == 0x73746e73u) prtcStns = b[d + 3u];
            }
            if (prtcId == 1u && (prtcVers == 1u || prtcVers == 0u)) {
                Port->PeerHasNetwork = TRUE;
                Port->PeerPrtcstns = prtcStns;
                USB4_LOG(DPFLTR_INFO_LEVEL, "port%u: peer XDomain advertises network service (prtcstns=0x%x)\n",
                         Port->PortIndex, Port->PeerPrtcstns);
                break;
            }
        }
    }
}

static void Usb4HandleTbIpPacket(PAPPLE_USB4_PORT_STATE Port, const uint8_t *Wire, uint32_t Len)
{
    if (Len < 72u) { /* 17 header dwords + CRC */
        return;
    }
    uint32_t routeHi = ReadBe32(Wire + 0u) & 0x7FFFFFFFu;
    uint32_t routeLo = ReadBe32(Wire + 4u);
    uint32_t lenSn   = ReadBe32(Wire + 8u);
    uint32_t seq     = (lenSn >> 27) & 0x3u;
    uint32_t initUuid[4];
    initUuid[0] = ReadBe32(Wire + 28u);
    initUuid[1] = ReadBe32(Wire + 32u);
    initUuid[2] = ReadBe32(Wire + 36u);
    initUuid[3] = ReadBe32(Wire + 40u);
    uint32_t type  = ReadBe32(Wire + 60u);
    uint32_t cmdId = ReadBe32(Wire + 64u);

    if (Port->PeerUuid[0] == 0 && Port->PeerUuid[1] == 0) {
        Port->PeerUuid[0] = initUuid[0];
        Port->PeerUuid[1] = initUuid[1];
        Port->PeerUuid[2] = initUuid[2];
        Port->PeerUuid[3] = initUuid[3];
    }

    if (type == TBIP_TYPE_LOGIN && Len >= 80u) {
        uint32_t remoteHop = ReadBe32(Wire + 72u);
        Port->TbIpLoginRxCount++;
        Port->DiagLoginRx[0] = Len;
        Port->DiagLoginRx[1] = routeLo;
        Port->DiagLoginRx[2] = (seq << 24) | (cmdId & 0xFFFFFFu);
        Port->DiagLoginRx[3] = remoteHop;
        if (remoteHop >= 8u && remoteHop <= 31u) {
            Port->RemoteTxHop = (uint8_t)remoteHop;
            Port->TbIpLoginReceived = TRUE;
            Port->PeerHasNetwork = TRUE;
            Usb4SendTbIpLoginResp(Port, routeHi, routeLo, seq, cmdId);
            USB4_LOG(DPFLTR_INFO_LEVEL, "port%u: TBIP_LOGIN received (remoteTxHop=%u), sent LOGIN_RESPONSE\n",
                     Port->PortIndex, remoteHop);
            if (!Port->TbIpLoginSent &&
                (Port->LastTbIpLoginUs == 0u || (NowUs() - Port->LastTbIpLoginUs) > 500000ULL)) {
                Usb4SendTbIpLogin(Port);
            }
        }
    } else if (type == TBIP_TYPE_LOGIN_RESPONSE && Len >= 88u) {
        uint32_t st = ReadBe32(Wire + 68u);
        uint32_t mac0 = ReadBe32(Wire + 72u);
        uint32_t mac1 = ReadBe32(Wire + 76u);
        uint32_t macLen = ReadBe32(Wire + 80u);
        Port->TbIpLoginRespRxCount++;
        Port->DiagLoginRespRx[0] = Len;
        Port->DiagLoginRespRx[1] = st;
        Port->DiagLoginRespRx[2] = mac0;
        Port->DiagLoginRespRx[3] = mac1;
        Port->DiagLoginRespMacLen = macLen;
        if (st == 0u) {
            Port->PeerMac[0] = (uint8_t)((mac0 >> 24) & 0xFFu);
            Port->PeerMac[1] = (uint8_t)((mac0 >> 16) & 0xFFu);
            Port->PeerMac[2] = (uint8_t)((mac0 >> 8) & 0xFFu);
            Port->PeerMac[3] = (uint8_t)(mac0 & 0xFFu);
            Port->PeerMac[4] = (uint8_t)((mac1 >> 24) & 0xFFu);
            Port->PeerMac[5] = (uint8_t)((mac1 >> 16) & 0xFFu);
            Port->TbIpLoginSent = TRUE;
            USB4_LOG(DPFLTR_INFO_LEVEL, "port%u: TBIP_LOGIN_RESPONSE OK (peerMac=%02x:%02x:%02x:%02x:%02x:%02x)\n",
                     Port->PortIndex, Port->PeerMac[0], Port->PeerMac[1], Port->PeerMac[2],
                     Port->PeerMac[3], Port->PeerMac[4], Port->PeerMac[5]);
        }
    } else if (type == TBIP_TYPE_LOGOUT) {
        Port->TbIpLogoutRxCount++;
        Usb4SendTbIpStatus(Port, routeHi, routeLo, seq, cmdId, 0u);
        AcioNhiDataStop(Port, TRUE);
        Port->TbIpLoginSent = FALSE;
        Port->TbIpLoginReceived = FALSE;
        Port->TbIpHalfOpenSinceUs = 0;
        Port->LastTbIpLoginUs = 0;
        Port->TbIpState = APPLE_USB4_TBIP_DISCOVERING;
        USB4_LOG(DPFLTR_INFO_LEVEL, "port%u: TBIP_LOGOUT received, torn down Ring 1\n", Port->PortIndex);
    } else if (type == TBIP_TYPE_STATUS) {
        Port->TbIpStatusRxCount++;
    }
}

static void Usb4HandleXDomainReq(PAPPLE_USB4_PORT_STATE Port, const uint8_t *Wire, uint32_t Len)
{
    if (Len < 36u) { /* 8 header/type dwords + CRC */
        return;
    }
    uint32_t routeHi = ReadBe32(Wire + 0u) & 0x7FFFFFFFu;
    uint32_t routeLo = ReadBe32(Wire + 4u);
    uint32_t lenSn   = ReadBe32(Wire + 8u);
    uint32_t seq     = (lenSn >> 27) & 0x3u;
    uint32_t pUuid[4];
    pUuid[0] = ReadBe32(Wire + 12u);
    pUuid[1] = ReadBe32(Wire + 16u);
    pUuid[2] = ReadBe32(Wire + 20u);
    pUuid[3] = ReadBe32(Wire + 24u);
    uint32_t xdpType = ReadBe32(Wire + 28u);

    if (UuidEq4(pUuid, gTbIpSvcUuid)) {
        Usb4HandleTbIpPacket(Port, Wire, Len);
        return;
    }

    uint32_t rsp[64];
    RtlZeroMemory(rsp, sizeof(rsp));
    rsp[0] = routeHi;
    rsp[1] = routeLo;
    rsp[3] = pUuid[0];
    rsp[4] = pUuid[1];
    rsp[5] = pUuid[2];
    rsp[6] = pUuid[3];

    if (xdpType == 1u || xdpType == 12u) { /* UUID_REQUEST_OLD / UUID_REQUEST */
        rsp[2] = (seq << 27) | 11u;
        rsp[7] = 2u; /* UUID_RESPONSE */
        rsp[8]  = Port->LocalDomainUuid[0];
        rsp[9]  = Port->LocalDomainUuid[1];
        rsp[10] = Port->LocalDomainUuid[2];
        rsp[11] = Port->LocalDomainUuid[3];
        rsp[12] = routeHi;
        rsp[13] = routeLo;
        Usb4SendWords(Port, USB4_PDF_XDOMAIN_RESP, rsp, 14u);
    } else if (xdpType == 3u && Len >= 72u) { /* PROPERTIES_REQUEST */
        uint32_t srcUuid[4], dstUuid[4];
        srcUuid[0] = ReadBe32(Wire + 32u);
        srcUuid[1] = ReadBe32(Wire + 36u);
        srcUuid[2] = ReadBe32(Wire + 40u);
        srcUuid[3] = ReadBe32(Wire + 44u);
        dstUuid[0] = ReadBe32(Wire + 48u);
        dstUuid[1] = ReadBe32(Wire + 52u);
        dstUuid[2] = ReadBe32(Wire + 56u);
        dstUuid[3] = ReadBe32(Wire + 60u);
        uint16_t reqOff = (uint16_t)(ReadBe32(Wire + 64u) & 0xFFFFu);
        uint32_t totalDwords = ARRAYSIZE(gLocalPropBlock);

        if (Port->PeerUuid[0] == 0 && Port->PeerUuid[1] == 0) {
            Port->PeerUuid[0] = srcUuid[0];
            Port->PeerUuid[1] = srcUuid[1];
            Port->PeerUuid[2] = srcUuid[2];
            Port->PeerUuid[3] = srcUuid[3];
        }

        if (!UuidEq4(dstUuid, Port->LocalDomainUuid)) {
            rsp[2] = (seq << 27) | 6u;
            rsp[7] = 7u; /* ERROR_RESPONSE */
            rsp[8] = 2u; /* ERROR_UNKNOWN_DOMAIN */
            Usb4SendWords(Port, USB4_PDF_XDOMAIN_RESP, rsp, 9u);
            return;
        }
        if (reqOff >= totalDwords) {
            rsp[2] = (seq << 27) | 6u;
            rsp[7] = 7u; /* ERROR_RESPONSE */
            rsp[8] = 1u; /* ERROR_UNKNOWN_PACKET */
            Usb4SendWords(Port, USB4_PDF_XDOMAIN_RESP, rsp, 9u);
            return;
        }
        uint32_t chunk = totalDwords - reqOff;
        if (chunk > 44u) {
            chunk = 44u; /* (18 + 44 + 1) * 4 = 252B <= 256B control frame */
        }
        rsp[2] = (seq << 27) | (15u + chunk);
        rsp[7] = 4u; /* PROPERTIES_RESPONSE */
        rsp[8]  = Port->LocalDomainUuid[0];
        rsp[9]  = Port->LocalDomainUuid[1];
        rsp[10] = Port->LocalDomainUuid[2];
        rsp[11] = Port->LocalDomainUuid[3];
        rsp[12] = srcUuid[0];
        rsp[13] = srcUuid[1];
        rsp[14] = srcUuid[2];
        rsp[15] = srcUuid[3];
        rsp[16] = ((uint32_t)totalDwords << 16) | (uint32_t)reqOff;
        rsp[17] = Port->XDomainPropGen ? Port->XDomainPropGen : 1u; /* generation */
        for (uint32_t i = 0; i < chunk; i++) {
            rsp[18u + i] = gLocalPropBlock[reqOff + i];
        }
        Usb4SendWords(Port, USB4_PDF_XDOMAIN_RESP, rsp, 18u + chunk);
    } else if (xdpType == 15u) { /* LINK_STATE_STATUS_REQUEST */
        uint8_t slw = (uint8_t)((Port->LaneCs0 >> 20) & 0x3Fu);
        uint8_t sls = (uint8_t)((Port->LaneCs0 >> 16) & 0xFu);
        uint8_t tls = (uint8_t)(Port->LaneCs1 & 0xFu);
        uint8_t tlw = (uint8_t)((Port->LaneCs1 >> 4) & 0x3Fu);
        if (Port->PendingXDomainTlw != 0 && tlw != Port->PendingXDomainTlw) {
            /* Return ERROR_NOT_READY (4) until PollAllPorts finishes writing LANE_ADP_CS_1 */
            rsp[2] = (seq << 27) | 6u;
            rsp[7] = 7u; /* ERROR_RESPONSE */
            rsp[8] = 4u; /* ERROR_NOT_READY */
            Usb4SendWords(Port, USB4_PDF_XDOMAIN_RESP, rsp, 9u);
        } else {
            rsp[2] = (seq << 27) | 7u;
            rsp[7] = 16u; /* LINK_STATE_STATUS_RESPONSE */
            rsp[8] = 0u;  /* status = OK */
            rsp[9] = ((uint32_t)tls << 24) | ((uint32_t)sls << 16) | ((uint32_t)tlw << 8) | slw;
            Usb4SendWords(Port, USB4_PDF_XDOMAIN_RESP, rsp, 10u);
        }
    } else if (xdpType == 17u && Len >= 40u) { /* LINK_STATE_CHANGE_REQUEST */
        uint32_t w8 = ReadBe32(Wire + 32u);
        Port->PendingXDomainTlw = (uint8_t)(w8 & 0xFFu);
        Port->PendingXDomainTls = (uint8_t)((w8 >> 8) & 0xFFu);
        rsp[2] = (seq << 27) | 6u;
        rsp[7] = 18u; /* LINK_STATE_CHANGE_RESPONSE */
        rsp[8] = 0u;  /* status = OK */
        Usb4SendWords(Port, USB4_PDF_XDOMAIN_RESP, rsp, 9u);
    } else if (xdpType == 5u) { /* PROPERTIES_CHANGED_REQUEST */
        if (Len >= 52u && Port->PeerUuid[0] == 0 && Port->PeerUuid[1] == 0) {
            Port->PeerUuid[0] = ReadBe32(Wire + 32u);
            Port->PeerUuid[1] = ReadBe32(Wire + 36u);
            Port->PeerUuid[2] = ReadBe32(Wire + 40u);
            Port->PeerUuid[3] = ReadBe32(Wire + 44u);
        }
        rsp[2] = (seq << 27) | 5u;
        rsp[7] = 6u; /* PROPERTIES_CHANGED_RESPONSE */
        Usb4SendWords(Port, USB4_PDF_XDOMAIN_RESP, rsp, 8u);
        Port->XDomainPeerPropsQueried = FALSE;
        Port->XDomainPeerPropsOffset = 0u;
    } else {
        rsp[2] = (seq << 27) | 6u;
        rsp[7] = 7u; /* ERROR_RESPONSE */
        rsp[8] = 3u; /* ERROR_NOT_SUPPORTED */
        Usb4SendWords(Port, USB4_PDF_XDOMAIN_RESP, rsp, 9u);
    }
}

static void Usb4HandleUnsolicitedRx(PAPPLE_USB4_PORT_STATE Port, uint8_t Pdf, const uint8_t *Wire, uint32_t Len)
{
    if (Pdf == USB4_PDF_ERROR) {
        uint32_t slot = Port->PdfErrCount & 7u;
        uint32_t w2 = (Len >= 12u) ? ReadBe32(Wire + 8u) : 0u;
        Port->PdfErrLog[slot][0] = (Len >= 8u)  ? ReadBe32(Wire + 4u) : 0u;
        Port->PdfErrLog[slot][1] = w2;
        Port->PdfErrLog[slot][2] = ((Len >= 4u) ? (ReadBe32(Wire + 0u) & 0xFFFFu) : 0u) | (Len << 16);
        Port->PdfErrCount++;
        /* USB4 Spec 6.4.2.4: ACK asynchronous USB4 notifications (e.g. DP_BW = 0x20). */
        if ((w2 & 0xFFu) >= 0x20u) {
            Usb4AckNotification(Port, Wire, Len);
        }
        return;
    }
    if (Pdf == USB4_PDF_EVENT) {
        Usb4AckPlugEvent(Port, Wire, Len);
    } else if (Pdf == USB4_PDF_XDOMAIN_REQ) {
        Port->PeerIsXDomain = 1u;
        Port->PeerPresent = 1u;
        Port->XDomainRxActivity = TRUE;
        Usb4HandleXDomainReq(Port, Wire, Len);
    } else if (Pdf == USB4_PDF_XDOMAIN_RESP && Len >= 36u) {
        Port->XDomainRxActivity = TRUE;
        uint32_t pUuid[4];
        pUuid[0] = ReadBe32(Wire + 12u);
        pUuid[1] = ReadBe32(Wire + 16u);
        pUuid[2] = ReadBe32(Wire + 20u);
        pUuid[3] = ReadBe32(Wire + 24u);
        if (UuidEq4(pUuid, gTbIpSvcUuid)) {
            Port->PeerIsXDomain = 1u;
            Port->PeerPresent = 1u;
            Usb4HandleTbIpPacket(Port, Wire, Len);
            return;
        }
        if (UuidEq4(pUuid, gXdpProtoUuid)) {
            uint32_t xdpType = ReadBe32(Wire + 28u);
            if (xdpType == 2u && Len >= 52u) { /* UUID_RESPONSE */
                Port->PeerIsXDomain = 1u;
                Port->PeerPresent = 1u;
                Port->PeerUuid[0] = ReadBe32(Wire + 32u);
                Port->PeerUuid[1] = ReadBe32(Wire + 36u);
                Port->PeerUuid[2] = ReadBe32(Wire + 40u);
                Port->PeerUuid[3] = ReadBe32(Wire + 44u);
            } else if (xdpType == 4u && Len >= 76u) { /* PROPERTIES_RESPONSE */
                uint32_t offLen = ReadBe32(Wire + 64u);
                uint16_t off = (uint16_t)(offLen & 0xFFFFu);
                uint16_t dataLen = (uint16_t)(offLen >> 16);
                uint32_t payloadDwords = (Len >= 76u) ? ((Len - 76u) / 4u) : 0u; /* 18 hdr dwords + 1 crc = 76B */
                if (dataLen > 0 && dataLen <= ARRAYSIZE(Port->XDomainPeerProps) && off == Port->XDomainPeerPropsOffset) {
                    Port->XDomainPeerPropsLen = dataLen;
                    for (uint32_t i = 0; i < payloadDwords && (off + i) < dataLen; i++) {
                        Port->XDomainPeerProps[off + i] = ReadBe32(Wire + 72u + 4u * i);
                    }
                    Port->XDomainPeerPropsOffset = off + payloadDwords;
                    if (Port->XDomainPeerPropsOffset < dataLen) {
                        Usb4SendXDomainPropsReq(Port, (uint16_t)Port->XDomainPeerPropsOffset);
                    } else {
                        Port->XDomainPeerPropsQueried = TRUE;
                        Usb4ParsePeerPropsBlock(Port);
                    }
                }
            }
        }
    }
}

/* -------------------------------------------------------------------------
 * USB4 Configuration Channel Transactions (using AppleUsb4RouterCore.c)
 * ------------------------------------------------------------------------- */

static void Usb4DrainPendingRx(PAPPLE_USB4_PORT_STATE Port)
{
    uint8_t rxPdf = 0;
    uint8_t rxWire[USB4_FRAME_STRIDE];
    uint32_t rxLen = 0;
    for (uint32_t n = 0; n < 32u; n++) {
        if (!NhiRxPop(Port, &rxPdf, rxWire, &rxLen)) {
            break;
        }
        Usb4HandleUnsolicitedRx(Port, rxPdf, rxWire, rxLen);
    }
}

static NTSTATUS Usb4CfgReadEx(
    PAPPLE_USB4_PORT_STATE Port,
    uint64_t Route,
    uint8_t Space,
    uint8_t AdapterPort,
    uint16_t Offset,
    uint8_t WordCount,
    uint32_t *OutWords,
    uint8_t *OutResponsePort
)
{
    if (!Port->NhiActive || WordCount == 0 || WordCount > 16u) {
        return STATUS_INVALID_PARAMETER;
    }
    Usb4DrainPendingRx(Port);
    struct ntasi_usb4_cfg_address addr;
    addr.offset = Offset;
    addr.length = WordCount;
    addr.port = AdapterPort;
    addr.space = Space;
    addr.sequence = (uint8_t)(Port->CfgSeq++ & 0x3u);

    uint8_t txWire[USB4_FRAME_STRIDE];
    size_t txLen = 0;
    if (ntasi_usb4_cfg_encode_read(txWire, sizeof(txWire), Route, &addr, &txLen) != NTASI_USB4_CFG_OK) {
        return STATUS_INVALID_PARAMETER;
    }

    NTSTATUS st = NhiTxSubmit(Port, USB4_PDF_READ, txWire, (uint32_t)txLen);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    uint64_t startUs = NowUs();
    uint64_t deadline = startUs + 250000ULL;
    uint8_t rxPdf = 0;
    uint8_t rxWire[USB4_FRAME_STRIDE];
    uint32_t rxLen = 0;
    while (NowUs() < deadline) {
        if (!Port->NhiActive) {
            return STATUS_DEVICE_NOT_READY;
        }
        RtkitDrainMailbox(Port);
        if (!NhiRxPop(Port, &rxPdf, rxWire, &rxLen)) {
            DelayPollUs(100u, startUs);
            continue;
        }
        if (rxPdf == USB4_PDF_EVENT || rxPdf == USB4_PDF_XDOMAIN_REQ || rxPdf == USB4_PDF_NOTIFY) {
            Usb4HandleUnsolicitedRx(Port, rxPdf, rxWire, rxLen);
            continue;
        }
        if (rxPdf == USB4_PDF_ERROR) {
            Usb4HandleUnsolicitedRx(Port, rxPdf, rxWire, rxLen);
            return STATUS_IO_DEVICE_ERROR;
        }
        if (rxPdf != USB4_PDF_READ) {
            Usb4HandleUnsolicitedRx(Port, rxPdf, rxWire, rxLen);
            continue;
        }
        uint64_t rspRoute = 0;
        struct ntasi_usb4_cfg_address rspAddr;
        size_t gotWords = 0;
        int rc = ntasi_usb4_cfg_decode(OutWords, WordCount, rxWire, rxLen, 1,
                                       &rspRoute, &rspAddr, &gotWords);
        if (rc == NTASI_USB4_CFG_OK &&
            rspRoute == Route &&
            rspAddr.offset == addr.offset &&
            rspAddr.length == addr.length &&
            rspAddr.space == addr.space &&
            rspAddr.sequence == addr.sequence &&
            gotWords == WordCount) {
            if (OutResponsePort != NULL) {
                *OutResponsePort = rspAddr.port;
            }
            return STATUS_SUCCESS;
        }
        /* Record rejected packet diagnostics in HostUuid when host router not yet identified */
        if (Port->HostVendorId == 0) {
            Port->HostUuid[0] = ((uint32_t)rxPdf << 24) | ((uint32_t)(rc & 0xFF) << 16) | (rxLen & 0xFFFFu);
            Port->HostUuid[1] = (rxLen >= 4)  ? (((uint32_t)rxWire[0] << 24) | ((uint32_t)rxWire[1] << 16) | ((uint32_t)rxWire[2] << 8) | rxWire[3]) : 0;
            Port->HostUuid[2] = (rxLen >= 8)  ? (((uint32_t)rxWire[4] << 24) | ((uint32_t)rxWire[5] << 16) | ((uint32_t)rxWire[6] << 8) | rxWire[7]) : 0;
            Port->HostUuid[3] = (rxLen >= 12) ? (((uint32_t)rxWire[8] << 24) | ((uint32_t)rxWire[9] << 16) | ((uint32_t)rxWire[10] << 8) | rxWire[11]) : 0;
        }
    }
    return STATUS_IO_TIMEOUT;
}

static NTSTATUS Usb4CfgRead(
    PAPPLE_USB4_PORT_STATE Port,
    uint64_t Route,
    uint8_t Space,
    uint8_t AdapterPort,
    uint16_t Offset,
    uint8_t WordCount,
    uint32_t *OutWords
)
{
    return Usb4CfgReadEx(Port, Route, Space, AdapterPort, Offset, WordCount, OutWords, NULL);
}

static NTSTATUS Usb4CfgWrite(
    PAPPLE_USB4_PORT_STATE Port,
    uint64_t Route,
    uint8_t Space,
    uint8_t AdapterPort,
    uint16_t Offset,
    uint8_t WordCount,
    const uint32_t *Words
)
{
    if (!Port->NhiActive || WordCount == 0 || WordCount > 16u) {
        return STATUS_INVALID_PARAMETER;
    }
    Usb4DrainPendingRx(Port);
    struct ntasi_usb4_cfg_address addr;
    addr.offset = Offset;
    addr.length = WordCount;
    addr.port = AdapterPort;
    addr.space = Space;
    addr.sequence = (uint8_t)(Port->CfgSeq++ & 0x3u);

    uint8_t txWire[USB4_FRAME_STRIDE];
    size_t txLen = 0;
    if (ntasi_usb4_cfg_encode_write(txWire, sizeof(txWire), Route, &addr, Words, &txLen) != NTASI_USB4_CFG_OK) {
        return STATUS_INVALID_PARAMETER;
    }

    NTSTATUS st = NhiTxSubmit(Port, USB4_PDF_WRITE, txWire, (uint32_t)txLen);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    uint64_t startUs = NowUs();
    uint64_t deadline = startUs + 250000ULL;
    uint8_t rxPdf = 0;
    uint8_t rxWire[USB4_FRAME_STRIDE];
    uint32_t rxLen = 0;
    while (NowUs() < deadline) {
        if (!Port->NhiActive) {
            return STATUS_DEVICE_NOT_READY;
        }
        RtkitDrainMailbox(Port);
        if (!NhiRxPop(Port, &rxPdf, rxWire, &rxLen)) {
            DelayPollUs(100u, startUs);
            continue;
        }
        if (rxPdf == USB4_PDF_EVENT || rxPdf == USB4_PDF_XDOMAIN_REQ || rxPdf == USB4_PDF_NOTIFY) {
            Usb4HandleUnsolicitedRx(Port, rxPdf, rxWire, rxLen);
            continue;
        }
        if (rxPdf == USB4_PDF_ERROR) {
            Usb4HandleUnsolicitedRx(Port, rxPdf, rxWire, rxLen);
            return STATUS_IO_DEVICE_ERROR;
        }
        if (rxPdf != USB4_PDF_WRITE) {
            Usb4HandleUnsolicitedRx(Port, rxPdf, rxWire, rxLen);
            continue;
        }
        uint32_t dummy[1];
        uint64_t rspRoute = 0;
        struct ntasi_usb4_cfg_address rspAddr;
        size_t gotWords = 0;
        int rc = ntasi_usb4_cfg_decode(dummy, 0, rxWire, rxLen, 1,
                                       &rspRoute, &rspAddr, &gotWords);
        if (rc == NTASI_USB4_CFG_OK &&
            rspRoute == Route &&
            rspAddr.offset == addr.offset &&
            rspAddr.length == addr.length &&
            rspAddr.space == addr.space &&
            rspAddr.sequence == addr.sequence &&
            gotWords == 0) {
            return STATUS_SUCCESS;
        }
    }
    return STATUS_IO_TIMEOUT;
}

static NTSTATUS Usb4CfgRead32(PAPPLE_USB4_PORT_STATE Port, uint64_t Route, uint8_t Space,
                              uint8_t AdapterPort, uint16_t Offset, uint32_t *OutVal)
{
    return Usb4CfgRead(Port, Route, Space, AdapterPort, Offset, 1u, OutVal);
}

static NTSTATUS Usb4CfgWrite32(PAPPLE_USB4_PORT_STATE Port, uint64_t Route, uint8_t Space,
                               uint8_t AdapterPort, uint16_t Offset, uint32_t Val)
{
    return Usb4CfgWrite(Port, Route, Space, AdapterPort, Offset, 1u, &Val);
}

/* Adapter capability walker (PORT space) */
static NTSTATUS Usb4FindPortCap(
    PAPPLE_USB4_PORT_STATE Port,
    uint64_t Route,
    uint8_t AdapterPort,
    uint8_t WantCapId,
    uint16_t *OutOffset
)
{
    uint32_t cs1 = 0;
    NTSTATUS st = Usb4CfgRead32(Port, Route, NTASI_USB4_CFG_PORT, AdapterPort, ADP_CS_1, &cs1);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    uint16_t cap = (uint16_t)(cs1 & 0xFFu);
    for (int hop = 0; hop < 32 && cap != 0; hop++) {
        uint32_t hdr = 0;
        st = Usb4CfgRead32(Port, Route, NTASI_USB4_CFG_PORT, AdapterPort, cap, &hdr);
        if (!NT_SUCCESS(st)) {
            return st;
        }
        uint8_t capId = (uint8_t)((hdr >> 8) & 0xFFu);
        if (capId == WantCapId) {
            *OutOffset = cap;
            return STATUS_SUCCESS;
        }
        cap = (uint16_t)(hdr & 0xFFu);
    }
    return STATUS_NOT_FOUND;
}

static NTSTATUS Usb4FindSwitchCap(PAPPLE_USB4_PORT_STATE Port, uint64_t Route,
                                  uint8_t WantCapId, uint16_t *OutOffset)
{
    uint32_t cs1 = 0;
    NTSTATUS st = Usb4CfgRead32(Port, Route, NTASI_USB4_CFG_SWITCH, 0, 1u, &cs1);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    uint16_t cap = (uint16_t)(cs1 & 0xFFu);
    for (int hop = 0; hop < 32 && cap != 0u; hop++) {
        uint32_t hdr = 0;
        st = Usb4CfgRead32(Port, Route, NTASI_USB4_CFG_SWITCH, 0, cap, &hdr);
        if (!NT_SUCCESS(st)) {
            return st;
        }
        uint8_t capId = (uint8_t)((hdr >> 8) & 0xFFu);
        if (capId == WantCapId) {
            *OutOffset = cap;
            return STATUS_SUCCESS;
        }
        uint16_t next = (uint16_t)(hdr & 0xFFu);
        if (next == cap || next == 0xFFu) {
            break;
        }
        cap = next;
    }
    return STATUS_NOT_FOUND;
}

static void Usb4SetLaneTmuDts(PAPPLE_USB4_PORT_STATE Port, uint64_t Route, uint8_t LanePort, BOOLEAN Disable)
{
    uint16_t tmuCap = 0u;
    if (LanePort == 0u || !NT_SUCCESS(Usb4FindPortCap(Port, Route, LanePort, NTASI_USB4_ADP_CAP_TMU, &tmuCap))) {
        return;
    }
    if (Disable) {
        uint32_t cs3 = 0u;
        if (NT_SUCCESS(Usb4CfgRead32(Port, Route, NTASI_USB4_CFG_PORT, LanePort,
                                     (uint16_t)(tmuCap + NTASI_USB4_TMU_ADP_CS_3), &cs3)) &&
            (cs3 & NTASI_USB4_TMU_ADP_CS_3_UDM) != 0u) {
            (void)Usb4CfgWrite32(Port, Route, NTASI_USB4_CFG_PORT, LanePort,
                                 (uint16_t)(tmuCap + NTASI_USB4_TMU_ADP_CS_3),
                                 cs3 & ~NTASI_USB4_TMU_ADP_CS_3_UDM);
        }
    }
    uint32_t cs6 = 0u;
    if (NT_SUCCESS(Usb4CfgRead32(Port, Route, NTASI_USB4_CFG_PORT, LanePort,
                                 (uint16_t)(tmuCap + NTASI_USB4_TMU_ADP_CS_6), &cs6))) {
        uint32_t nextCs6 = Disable
            ? (cs6 | NTASI_USB4_TMU_ADP_CS_6_DTS)
            : (cs6 & ~NTASI_USB4_TMU_ADP_CS_6_DTS);
        if (nextCs6 != cs6) {
            (void)Usb4CfgWrite32(Port, Route, NTASI_USB4_CFG_PORT, LanePort,
                                 (uint16_t)(tmuCap + NTASI_USB4_TMU_ADP_CS_6), nextCs6);
        }
    }
}

static NTSTATUS Usb4SetRouterTmuRate(PAPPLE_USB4_PORT_STATE Port, uint64_t Route, uint16_t TsInterval)
{
    uint16_t tmuCap = 0u;
    NTSTATUS st = Usb4FindSwitchCap(Port, Route, NTASI_USB4_SWITCH_CAP_TMU, &tmuCap);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    if (TsInterval != NTASI_USB4_TMU_RATE_OFF) {
        uint32_t cs0 = 0u, cs15 = 0u;
        if (NT_SUCCESS(Usb4CfgRead32(Port, Route, NTASI_USB4_CFG_SWITCH, 0,
                                     (uint16_t)(tmuCap + NTASI_USB4_TMU_RTR_CS_0), &cs0))) {
            uint32_t nextCs0 = ntasi_usb4_tmu_pack_rtr_cs0(cs0);
            if (nextCs0 != cs0) {
                (void)Usb4CfgWrite32(Port, Route, NTASI_USB4_CFG_SWITCH, 0,
                                     (uint16_t)(tmuCap + NTASI_USB4_TMU_RTR_CS_0), nextCs0);
            }
        }
        if (NT_SUCCESS(Usb4CfgRead32(Port, Route, NTASI_USB4_CFG_SWITCH, 0,
                                     (uint16_t)(tmuCap + NTASI_USB4_TMU_RTR_CS_15), &cs15)) &&
            (cs15 & NTASI_USB4_TMU_RTR_CS_15_AVG_MASK) == 0u) {
            (void)Usb4CfgWrite32(Port, Route, NTASI_USB4_CFG_SWITCH, 0,
                                 (uint16_t)(tmuCap + NTASI_USB4_TMU_RTR_CS_15),
                                 (cs15 & ~NTASI_USB4_TMU_RTR_CS_15_AVG_MASK) | NTASI_USB4_TMU_RTR_CS_15_DEFAULT_AVG);
        }
    }
    uint32_t cs3 = 0u;
    st = Usb4CfgRead32(Port, Route, NTASI_USB4_CFG_SWITCH, 0,
                       (uint16_t)(tmuCap + NTASI_USB4_TMU_RTR_CS_3), &cs3);
    if (NT_SUCCESS(st)) {
        uint32_t nextCs3 = ntasi_usb4_tmu_pack_rtr_cs3(cs3, TsInterval);
        if (nextCs3 != cs3) {
            st = Usb4CfgWrite32(Port, Route, NTASI_USB4_CFG_SWITCH, 0,
                                (uint16_t)(tmuCap + NTASI_USB4_TMU_RTR_CS_3), nextCs3);
        }
    }
    return st;
}

static void Usb4EnableLinkTmuHiFiBi(
    PAPPLE_USB4_PORT_STATE Port,
    uint64_t ParentRoute,
    uint8_t ParentDownLane,
    uint64_t ChildRoute,
    uint8_t ChildUpLane
)
{
    /*
     * On Gen 4 (80 Gbps) links such as Apple T6050 ACIO <-> Intel Barlow Ridge,
     * the downstream lane's upstream TS responder can stay half-open after cold
     * link-up if TMU is enabled directly. Quiescing TSPacketInterval=0 on both
     * routers, pulsing TMU_ADP_CS_6.DTS (1 -> 0) on both lane adapters, and then
     * arming Child before Parent cleanly resets the lane TMU FSMs and locks
     * Grandmaster TimeOffset / FreqOffset / PropagationDelay immediately.
     */
    (void)Usb4SetRouterTmuRate(Port, ParentRoute, NTASI_USB4_TMU_RATE_OFF);
    (void)Usb4SetRouterTmuRate(Port, ChildRoute, NTASI_USB4_TMU_RATE_OFF);
    Usb4SetLaneTmuDts(Port, ParentRoute, ParentDownLane, TRUE);
    Usb4SetLaneTmuDts(Port, ChildRoute, ChildUpLane, TRUE);
    for (int w = 0; w < 6; w++) {
        DelayUs(5000u);
        RtkitDrainMailbox(Port);
        Usb4DrainPendingRx(Port);
    }
    Usb4SetLaneTmuDts(Port, ParentRoute, ParentDownLane, FALSE);
    Usb4SetLaneTmuDts(Port, ChildRoute, ChildUpLane, FALSE);
    NTSTATUS sChild  = Usb4SetRouterTmuRate(Port, ChildRoute, NTASI_USB4_TMU_RATE_HIFI);
    NTSTATUS sParent = Usb4SetRouterTmuRate(Port, ParentRoute, NTASI_USB4_TMU_RATE_HIFI);

    uint32_t cOffLo = 0u, cOffHi = 0u, cDelay = 0u;
    if (NT_SUCCESS(sParent) && NT_SUCCESS(sChild)) {
        for (int w = 0; w < 6; w++) {
            DelayUs(5000u);
            RtkitDrainMailbox(Port);
            Usb4DrainPendingRx(Port);
        }
        uint16_t cCap = 0u;
        if (NT_SUCCESS(Usb4FindSwitchCap(Port, ChildRoute, NTASI_USB4_SWITCH_CAP_TMU, &cCap))) {
            (void)Usb4CfgRead32(Port, ChildRoute, NTASI_USB4_CFG_SWITCH, 0, (uint16_t)(cCap + 4u), &cOffLo);
            (void)Usb4CfgRead32(Port, ChildRoute, NTASI_USB4_CFG_SWITCH, 0, (uint16_t)(cCap + 5u), &cOffHi);
            (void)Usb4CfgRead32(Port, ChildRoute, NTASI_USB4_CFG_SWITCH, 0, (uint16_t)(cCap + 10u), &cDelay);
        }
    }
    USB4_LOG(DPFLTR_INFO_LEVEL,
             "port%u: TMU HiFi-Bi 0x%llx(adp%u)->0x%llx(adp%u) st=0x%08x/0x%08x off=%08x_%08x delay=0x%08x\n",
             Port->PortIndex, (unsigned long long)ParentRoute, ParentDownLane,
             (unsigned long long)ChildRoute, ChildUpLane,
             (uint32_t)sParent, (uint32_t)sChild, cOffHi, cOffLo, cDelay);
}

/* RouterCore callback glue */
static int RouterCoreSwitchRead(void *Context, uint64_t Route, uint8_t Space,
                                uint16_t Offset, uint8_t Length, uint32_t *Words)
{
    PAPPLE_USB4_PORT_STATE port = (PAPPLE_USB4_PORT_STATE)Context;
    return NT_SUCCESS(Usb4CfgRead(port, Route, Space, 0, Offset, Length, Words)) ? 0 : -1;
}

static int RouterCoreRead32(void *Context, uint64_t Route, uint8_t AdapterPort,
                            uint8_t Space, uint16_t Offset, uint32_t *Value)
{
    PAPPLE_USB4_PORT_STATE port = (PAPPLE_USB4_PORT_STATE)Context;
    return NT_SUCCESS(Usb4CfgRead32(port, Route, Space, AdapterPort, Offset, Value)) ? 0 : -1;
}

static int RouterCoreWrite32(void *Context, uint64_t Route, uint8_t AdapterPort,
                             uint8_t Space, uint16_t Offset, uint32_t Value)
{
    PAPPLE_USB4_PORT_STATE port = (PAPPLE_USB4_PORT_STATE)Context;
    return NT_SUCCESS(Usb4CfgWrite32(port, Route, Space, AdapterPort, Offset, Value)) ? 0 : -1;
}

static int RouterCorePoll32(void *Context, uint64_t Route, uint8_t AdapterPort,
                            uint8_t Space, uint16_t Offset, uint32_t Value, uint32_t Mask)
{
    PAPPLE_USB4_PORT_STATE port = (PAPPLE_USB4_PORT_STATE)Context;
    uint32_t cur = 0;
    for (int i = 0; i < 400; i++) {
        if (NT_SUCCESS(Usb4CfgRead32(port, Route, Space, AdapterPort, Offset, &cur))) {
            if ((cur & Mask) == (Value & Mask)) {
                return 0;
            }
        }
        DelayUs(5000);
    }
    return -1;
}

/* -------------------------------------------------------------------------
 * Connection Manager: Link Training, Lane Bonding, Router Enum & Tunnels
 * ------------------------------------------------------------------------- */

static void DecodeLaneStatus(PAPPLE_USB4_PORT_STATE Port, uint32_t Cs1)
{
    Port->LaneCs1 = Cs1;
    uint32_t state = (Cs1 >> LANE_CS1_STATE_SHIFT) & LANE_CS1_STATE_MASK;
    uint32_t spdCode = (Cs1 >> LANE_CS1_CUR_SPEED_SHIFT) & LANE_CS1_CUR_SPEED_MASK;
    uint32_t widthCode = (Cs1 >> LANE_CS1_CUR_WIDTH_SHIFT) & LANE_CS1_CUR_WIDTH_MASK;

    Port->LinkUp = (state == 2u) ? 1u : 0u; /* CL0 = 2 */
    uint32_t perLaneGbps = 0;
    if (spdCode == 0x8u) perLaneGbps = 10u;      /* Gen 2: 10 Gbps/lane */
    else if (spdCode == 0x4u) perLaneGbps = 20u; /* Gen 3: 20 Gbps/lane */
    else if (spdCode == 0x2u) perLaneGbps = 40u; /* Gen 4: 40 Gbps/lane */

    uint32_t lanes = (widthCode >= 2u) ? 2u : (widthCode == 1u ? 1u : 0u);
    Port->LinkWidth = lanes;
    Port->LinkBonded = (lanes >= 2u) ? 1u : 0u;
    Port->LinkSpeedGbps = perLaneGbps * lanes;
}

static NTSTATUS WriteHopEntryEx(
    PAPPLE_USB4_PORT_STATE Port,
    uint64_t Route,
    uint8_t InPort,
    uint16_t InHop,
    uint8_t OutPort,
    uint16_t OutHop,
    uint8_t Credits,
    uint8_t Priority,
    BOOLEAN IngressFc,
    BOOLEAN EgressFc,
    BOOLEAN SharedBuf,
    BOOLEAN Valid
)
{
    struct ntasi_usb4_hop_fields f;
    RtlZeroMemory(&f, sizeof(f));
    f.out_hop = OutHop;
    f.out_port = OutPort;
    f.initial_credits = Credits;
    f.priority = Priority;
    f.weight = 1u;
    f.valid = Valid ? 1u : 0u;
    f.ingress_flow_control = IngressFc ? 1u : 0u;
    f.egress_flow_control = EgressFc ? 1u : 0u;
    f.ingress_shared_buffering = SharedBuf ? 1u : 0u;
    f.egress_shared_buffering = SharedBuf ? 1u : 0u;

    uint8_t wire[8];
    if (ntasi_usb4_hop_encode(wire, &f) != NTASI_USB4_TUNNEL_OK) {
        return STATUS_INVALID_PARAMETER;
    }
    uint32_t words[2];
    words[0] = ((uint32_t)wire[0] << 24) | ((uint32_t)wire[1] << 16) |
               ((uint32_t)wire[2] << 8) | (uint32_t)wire[3];
    words[1] = ((uint32_t)wire[4] << 24) | ((uint32_t)wire[5] << 16) |
               ((uint32_t)wire[6] << 8) | (uint32_t)wire[7];
    return Usb4CfgWrite(Port, Route, NTASI_USB4_CFG_HOPS, InPort, (uint16_t)(InHop * 2u), 2u, words);
}

static NTSTATUS WriteHopEntry(
    PAPPLE_USB4_PORT_STATE Port,
    uint64_t Route,
    uint8_t InPort,
    uint16_t InHop,
    uint8_t OutPort,
    uint16_t OutHop,
    uint8_t Credits,
    BOOLEAN Valid
)
{
    return WriteHopEntryEx(Port, Route, InPort, InHop, OutPort, OutHop,
                           Credits, 3u, TRUE, TRUE, TRUE, Valid);
}

/* -------------------------------------------------------------------------
 * NHI Data Ring 1 & ThunderboltIP (USB4NET) High-Speed Data Plane
 * ------------------------------------------------------------------------- */

static void AcioNhiDataStop(PAPPLE_USB4_PORT_STATE Port, BOOLEAN DisableHops)
{
    KIRQL oldIrql;

    InterlockedExchange(&Port->Ring1Active, 0);

    /* Fence any in-flight SendEthernet / RecvEthernet calls on AppleUsb4Net */
    KeAcquireSpinLock(&Port->DataTxLock, &oldIrql);
    KeReleaseSpinLock(&Port->DataTxLock, oldIrql);
    KeAcquireSpinLock(&Port->DataRxLock, &oldIrql);
    Port->RxAsmActive = FALSE;
    Port->RxAsmLen = 0;
    KeReleaseSpinLock(&Port->DataRxLock, oldIrql);

    if (DisableHops && Port->NhiActive && Port->HostNhiPort != 0 && Port->HostLanePort != 0) {
        (void)WriteHopEntryEx(Port, 0, Port->HostNhiPort, TBIP_DATA_RING_HOP,
                              Port->HostLanePort, Port->LocalTxHop, 0, 5u, TRUE, TRUE, FALSE, FALSE);
        if (Port->RemoteTxHop >= 8u) {
            (void)WriteHopEntryEx(Port, 0, Port->HostLanePort, Port->RemoteTxHop,
                                  Port->HostNhiPort, TBIP_DATA_RING_HOP, 0, 5u, TRUE, FALSE, FALSE, FALSE);
        }
    }

    if (Port->Nhi != NULL && Port->Powered && Port->CioResetDone) {
        ULONG txOff = NHI_TX_RING_BASE + TBIP_DATA_RING_HOP * NHI_RING_STRIDE;
        ULONG rxOff = NHI_RX_RING_BASE + TBIP_DATA_RING_HOP * NHI_RING_STRIDE;
        RegWrite32(Port->Nhi, txOff + NHI_RING_OPTIONS, 0u);
        RegWrite32(Port->Nhi, rxOff + NHI_RING_OPTIONS, 0u);
    }
}

static NTSTATUS AcioNhiDataStart(PAPPLE_USB4_PORT_STATE Port)
{
    if (!Port->NhiActive || !Port->Nhi || !Port->DataTxRing || !Port->DataRxRing ||
        Port->HostNhiPort == 0 || Port->HostLanePort == 0 || Port->RemoteTxHop < 8u) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (InterlockedCompareExchange(&Port->Ring1Active, 0, 0) != 0) {
        return STATUS_SUCCESS;
    }

    ULONG txOff = NHI_TX_RING_BASE + TBIP_DATA_RING_HOP * NHI_RING_STRIDE;
    ULONG rxOff = NHI_RX_RING_BASE + TBIP_DATA_RING_HOP * NHI_RING_STRIDE;

    /* Reset Ring 1 before reprogramming */
    RegWrite32(Port->Nhi, txOff + NHI_RING_OPTIONS, 0u);
    RegWrite32(Port->Nhi, rxOff + NHI_RING_OPTIONS, 0u);

    RtlZeroMemory(Port->DataTxRing, USB4_DATA_RING_ENTRIES * sizeof(USB4_NHI_DESC));
    RtlZeroMemory(Port->DataRxRing, USB4_DATA_RING_ENTRIES * sizeof(USB4_NHI_DESC));
    Port->DataTxProd = 0;
    Port->DataTxCons = 0;
    Port->DataRxCons = 0;
    Port->DataRxProd = USB4_DATA_RING_ENTRIES - 1u;
    Port->RxAsmActive = FALSE;
    Port->RxAsmLen = 0;

    for (uint32_t i = 0; i < USB4_DATA_RING_ENTRIES; i++) {
        Port->DataRxRing[i].Address  = Port->DataRxBufsIova + (uint64_t)i * USB4_DATA_FRAME_SIZE;
        Port->DataRxRing[i].Metadata = NHI_DESC_REQ_STS;
        Port->DataRxRing[i].Reserved = 0;
    }
    KeMemoryBarrier();

    /* Enable E2E only if peer also advertised TBNET_E2E (bit 0) */
    BOOLEAN useE2e = ((Port->PeerPrtcstns & TBNET_E2E) != 0) ? TRUE : FALSE;
    Port->UseE2e = useE2e;

    /* Configure TX Ring 1 (Frame mode, 40 credits per Linux apple.c:1763) */
    RegWrite32(Port->Nhi, txOff + NHI_RING_DESC_LO, (uint32_t)(Port->DataTxRingIova & 0xFFFFFFFFULL));
    RegWrite32(Port->Nhi, txOff + NHI_RING_DESC_HI, (uint32_t)(Port->DataTxRingIova >> 32));
    RegWrite32(Port->Nhi, txOff + NHI_RING_SIZE_REG, USB4_DATA_RING_ENTRIES);
    RegWrite32(Port->Nhi, txOff + NHI_RING_PROD_CONS, 0u);
    RegWrite32(Port->Nhi, txOff + NHI_RING_PARAM, 40u);
    RegWrite32(Port->Nhi, txOff + NHI_RING_OPTIONS,
               NHI_OPT_VALID | (useE2e ? NHI_OPT_E2E_FLOW_CONTROL : 0u));

    /* Configure RX Ring 1 (Frame mode, frame_size=0 => 4096B, SOF=PDF1, EOF=PDF2) */
    uint32_t sofEofMask = ((1u << TBIP_PDF_FRAME_START) << 16) | (1u << TBIP_PDF_FRAME_END);
    RegWrite32(Port->Nhi, rxOff + NHI_RING_DESC_LO, (uint32_t)(Port->DataRxRingIova & 0xFFFFFFFFULL));
    RegWrite32(Port->Nhi, rxOff + NHI_RING_DESC_HI, (uint32_t)(Port->DataRxRingIova >> 32));
    RegWrite32(Port->Nhi, rxOff + NHI_RING_SIZE_REG, USB4_DATA_RING_ENTRIES); /* frame_size[27:16] = 0 => 4096 */
    RegWrite32(Port->Nhi, rxOff + NHI_RING_PARAM, sofEofMask);
    if (Port->Pdf != NULL && Port->PdfLen >= (TBIP_DATA_RING_HOP * 0x4000u + 4u)) {
        RegWrite32(Port->Pdf, TBIP_DATA_RING_HOP * 0x4000u, sofEofMask);
    }
    uint32_t rxOpts = NHI_OPT_VALID;
    if (useE2e) {
        rxOpts |= NHI_OPT_E2E_FLOW_CONTROL | (TBIP_DATA_RING_HOP << NHI_RX_OPT_E2E_HOP_SHIFT);
    }
    RegWrite32(Port->Nhi, rxOff + NHI_RING_OPTIONS, rxOpts);
    RegWrite32(Port->Nhi, rxOff + NHI_RING_PROD_CONS, Port->DataRxProd & 0xFFFFu);

    /* Read lane adapter total_buffers (ADP_CS_4[29:20]) to cap DMA credits safely */
    uint8_t dmaCredits = 14u;
    uint32_t laneCs4 = 0;
    if (NT_SUCCESS(Usb4CfgRead32(Port, 0, NTASI_USB4_CFG_PORT, Port->HostLanePort, ADP_CS_4, &laneCs4))) {
        uint32_t totalBufs = (laneCs4 >> 20) & 0x3FFu;
        if (totalBufs > 4u && (totalBufs - 4u) < dmaCredits) {
            dmaCredits = (uint8_t)(totalBufs - 4u);
        }
    }

    /* Program Host Router DMA paths (Linux tb_tunnel_alloc_dma):
     *   RX: HostLanePort (InHop=RemoteTxHop) -> HostNhiPort (OutHop=1), ingress_fc=1, egress_fc=0
     *   TX: HostNhiPort  (InHop=1)           -> HostLanePort (OutHop=LocalTxHop), ingress_fc=1, egress_fc=1 */
    NTSTATUS sRx = WriteHopEntryEx(Port, 0, Port->HostLanePort, Port->RemoteTxHop,
                                   Port->HostNhiPort, TBIP_DATA_RING_HOP,
                                   dmaCredits, 5u, TRUE, FALSE, FALSE, TRUE);
    NTSTATUS sTx = WriteHopEntryEx(Port, 0, Port->HostNhiPort, TBIP_DATA_RING_HOP,
                                   Port->HostLanePort, Port->LocalTxHop,
                                   dmaCredits, 5u, TRUE, TRUE, FALSE, TRUE);
    if (!NT_SUCCESS(sRx) || !NT_SUCCESS(sTx)) {
        USB4_LOG(DPFLTR_ERROR_LEVEL, "port%u: DMA Hop setup failed (rx=0x%08x tx=0x%08x)\n",
                 Port->PortIndex, sRx, sTx);
        AcioNhiDataStop(Port, TRUE);
        return !NT_SUCCESS(sRx) ? sRx : sTx;
    }

    InterlockedExchange(&Port->Ring1Active, 1);
    Port->TbIpState = APPLE_USB4_TBIP_CONNECTED;
    USB4_LOG(DPFLTR_INFO_LEVEL,
             "port%u: ThunderboltIP CONNECTED! nhiAdp=%u laneAdp=%u txHop=%u rxHop=%u credits=%u e2e=%u (%u Gbps)\n",
             Port->PortIndex, Port->HostNhiPort, Port->HostLanePort, Port->LocalTxHop,
             Port->RemoteTxHop, dmaCredits, useE2e ? 1u : 0u, Port->LinkSpeedGbps);
    return STATUS_SUCCESS;
}

static void Usb4ServiceTbIp(PAPPLE_USB4_PORT_STATE Port)
{
    if (!Port->NhiActive || !Port->LinkUp || !Port->PeerIsXDomain) {
        return;
    }

    uint64_t now = NowUs();
    if (Port->PeerUuid[0] == 0 && Port->PeerUuid[1] == 0) {
        Port->TbIpState = APPLE_USB4_TBIP_DISCOVERING;
        if (now - Port->LastXdpPropsReqUs > 1000000ULL) {
            Port->LastXdpPropsReqUs = now;
            Usb4SendXDomainUuidReq(Port);
        }
        return;
    }

    if (!Port->XDomainPropsChangedSent) {
        Port->XDomainPropsChangedSent = TRUE;
        Usb4SendXDomainPropsChanged(Port);
    }

    if (!Port->XDomainPeerPropsQueried && (now - Port->LastXdpPropsReqUs > 1000000ULL)) {
        Port->XDomainPeerPropsOffset = 0u;
        Port->XDomainPropsRetries++;
        Usb4SendXDomainPropsReq(Port, 0u);
    }

    if (InterlockedCompareExchange(&Port->Ring1Active, 0, 0) != 0) {
        Port->TbIpState = APPLE_USB4_TBIP_CONNECTED;
        Port->TbIpHalfOpenSinceUs = 0;
        return;
    }

    Port->TbIpState = APPLE_USB4_TBIP_LOGGING_IN;

    if (Port->TbIpLoginSent && !Port->TbIpLoginReceived) {
        /* Half-open state (e.g. after peer TBIP_LOGOUT where peer acknowledged
         * our TBIP_LOGIN but has not initiated its own TBIP_LOGIN yet): bump
         * our XDomain property generation and send PROPERTIES_CHANGED so the
         * peer re-discovers our network service and initiates bidirectional login. */
        if (Port->TbIpHalfOpenSinceUs == 0u) {
            Port->TbIpHalfOpenSinceUs = now;
        } else if (now - Port->TbIpHalfOpenSinceUs > 3000000ULL) {
            Port->TbIpHalfOpenSinceUs = now;
            Port->TbIpLoginSent = FALSE;
            Port->LastTbIpLoginUs = 0;
            Port->XDomainPropGen = (Port->XDomainPropGen ? Port->XDomainPropGen : 1u) + 1u;
            Usb4SendXDomainPropsChanged(Port);
            USB4_LOG(DPFLTR_INFO_LEVEL, "port%u: TBIP half-open recovery -> PROPERTIES_CHANGED (gen=%u)\n",
                     Port->PortIndex, Port->XDomainPropGen);
        }
    } else {
        Port->TbIpHalfOpenSinceUs = 0;
    }

    if (!Port->TbIpLoginSent && (now - Port->LastTbIpLoginUs > 1000000ULL)) {
        Usb4SendTbIpLogin(Port);
    }

    if (Port->TbIpLoginSent && Port->TbIpLoginReceived &&
        (Port->XDomainPeerPropsQueried || Port->XDomainPropsRetries >= 3u)) {
        (void)AcioNhiDataStart(Port);
    }
}

/* Kernel-mode direct-call interface for AppleUsb4Net.sys */
static PAPPLE_USB4_PORT_STATE FindActiveTbIpPort(PAPPLE_USB4_DEVICE_CONTEXT Ctx)
{
    for (uint32_t p = 0; p < APPLE_USB4_MAX_PORTS; p++) {
        PAPPLE_USB4_PORT_STATE port = &Ctx->Ports[p];
        if (port->Present && InterlockedCompareExchange(&port->Ring1Active, 0, 0) != 0) {
            return port;
        }
    }
    return NULL;
}

static BOOLEAN Usb4NetQueryLink(void *Context, BOOLEAN *OutConnected, uint32_t *OutSpeedGbps, uint8_t OutLocalMac[6])
{
    PAPPLE_USB4_DEVICE_CONTEXT ctx = (PAPPLE_USB4_DEVICE_CONTEXT)Context;
    PAPPLE_USB4_PORT_STATE port = FindActiveTbIpPort(ctx);
    if (!port) {
        if (OutConnected) *OutConnected = FALSE;
        if (OutSpeedGbps) *OutSpeedGbps = 0u;
        if (OutLocalMac) {
            /* Return first present port MAC as stable hardware MAC */
            for (uint32_t p = 0; p < APPLE_USB4_MAX_PORTS; p++) {
                if (ctx->Ports[p].Present) {
                    RtlCopyMemory(OutLocalMac, ctx->Ports[p].LocalMac, 6u);
                    break;
                }
            }
        }
        return TRUE;
    }
    if (OutConnected) *OutConnected = TRUE;
    if (OutSpeedGbps) *OutSpeedGbps = port->LinkSpeedGbps ? port->LinkSpeedGbps : 20u;
    if (OutLocalMac) RtlCopyMemory(OutLocalMac, port->LocalMac, 6u);
    return TRUE;
}

static NTSTATUS Usb4NetSendEthernet(void *Context, const uint8_t *Frame, uint32_t Length)
{
    PAPPLE_USB4_DEVICE_CONTEXT ctx = (PAPPLE_USB4_DEVICE_CONTEXT)Context;
    if (!ctx || ctx->Stopping) {
        return STATUS_DEVICE_NOT_READY;
    }
    PAPPLE_USB4_PORT_STATE port = FindActiveTbIpPort(ctx);
    if (!port || !port->Powered || !port->CioResetDone ||
        !Frame || Length < 14u || Length > USB4_TBIP_MAX_ETH_FRAME) {
        return STATUS_DEVICE_NOT_READY;
    }

    uint32_t nframes = (Length + USB4_DATA_MAX_PAYLOAD - 1u) / USB4_DATA_MAX_PAYLOAD;
    if (nframes == 0 || nframes >= USB4_DATA_RING_ENTRIES - 2u) {
        return STATUS_INVALID_PARAMETER;
    }

    KIRQL oldIrql;
    KeAcquireSpinLock(&port->DataTxLock, &oldIrql);
    if (InterlockedCompareExchange(&port->Ring1Active, 0, 0) == 0) {
        KeReleaseSpinLock(&port->DataTxLock, oldIrql);
        return STATUS_DEVICE_NOT_READY;
    }

    /* Reclaim completed TX descriptors */
    while (port->DataTxCons != port->DataTxProd) {
        uint32_t cidx = port->DataTxCons & (USB4_DATA_RING_ENTRIES - 1u);
        if ((port->DataTxRing[cidx].Metadata & NHI_DESC_COMPLETED) == 0) {
            break;
        }
        port->DataTxCons++;
    }

    uint32_t inFlight = port->DataTxProd - port->DataTxCons;
    if (inFlight + nframes >= USB4_DATA_RING_ENTRIES - 1u) {
        KeReleaseSpinLock(&port->DataTxLock, oldIrql);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    uint16_t frameId = (port->PeerPrtcstns & TBNET_MATCH_FRAGS_ID) ? port->TxFrameId++ : 0u;
    uint32_t remaining = Length;
    uint32_t srcOff = 0u;

    for (uint32_t f = 0; f < nframes; f++) {
        uint32_t chunk = (remaining > USB4_DATA_MAX_PAYLOAD) ? USB4_DATA_MAX_PAYLOAD : remaining;
        uint32_t idx = port->DataTxProd & (USB4_DATA_RING_ENTRIES - 1u);
        uint8_t *dst = port->DataTxBufs + (size_t)idx * USB4_DATA_FRAME_SIZE;

        TBIP_FRAME_HEADER *hdr = (TBIP_FRAME_HEADER *)dst;
        hdr->FrameSize  = chunk;
        hdr->FrameIndex = (uint16_t)f;
        hdr->FrameId    = frameId;
        hdr->FrameCount = nframes;
        RtlCopyMemory(dst + sizeof(TBIP_FRAME_HEADER), Frame + srcOff, chunk);

        uint32_t wireLen = chunk + (uint32_t)sizeof(TBIP_FRAME_HEADER);
        port->DataTxRing[idx].Address = port->DataTxBufsIova + (uint64_t)idx * USB4_DATA_FRAME_SIZE;
        port->DataTxRing[idx].Metadata = (wireLen & 0xFFFu) |
                                         (TBIP_PDF_FRAME_END << NHI_DESC_EOF_SHIFT) |
                                         (TBIP_PDF_FRAME_START << NHI_DESC_SOF_SHIFT) |
                                         NHI_DESC_REQ_STS;
        port->DataTxRing[idx].Reserved = 0;

        port->DataTxProd++;
        srcOff += chunk;
        remaining -= chunk;
    }

    KeMemoryBarrier();
    ULONG txOff = NHI_TX_RING_BASE + TBIP_DATA_RING_HOP * NHI_RING_STRIDE;
    RegWrite32(port->Nhi, txOff + NHI_RING_PROD_CONS,
               (port->DataTxProd & (USB4_DATA_RING_ENTRIES - 1u)) << 16);

    port->DataTxFrames += nframes;
    port->EthTxPackets++;
    port->EthTxBytes += Length;

    KeReleaseSpinLock(&port->DataTxLock, oldIrql);
    return STATUS_SUCCESS;
}

static BOOLEAN Usb4NetRecvEthernet(void *Context, uint8_t *OutBuf, uint32_t BufCap, uint32_t *OutLen)
{
    PAPPLE_USB4_DEVICE_CONTEXT ctx = (PAPPLE_USB4_DEVICE_CONTEXT)Context;
    if (!ctx || ctx->Stopping) {
        return FALSE;
    }
    PAPPLE_USB4_PORT_STATE port = FindActiveTbIpPort(ctx);
    if (!port || !port->Powered || !port->CioResetDone ||
        !OutBuf || !OutLen || BufCap < 64u) {
        return FALSE;
    }

    KIRQL oldIrql;
    BOOLEAN gotPacket = FALSE;
    uint32_t pktLen = 0;

    KeAcquireSpinLock(&port->DataRxLock, &oldIrql);
    if (InterlockedCompareExchange(&port->Ring1Active, 0, 0) == 0) {
        KeReleaseSpinLock(&port->DataRxLock, oldIrql);
        return FALSE;
    }

    ULONG rxOff = NHI_RX_RING_BASE + TBIP_DATA_RING_HOP * NHI_RING_STRIDE;
    uint32_t reposted = 0;

    for (uint32_t iter = 0; iter < 32u; iter++) {
        uint32_t idx = port->DataRxCons & (USB4_DATA_RING_ENTRIES - 1u);
        uint32_t meta = port->DataRxRing[idx].Metadata;
        if ((meta & NHI_DESC_COMPLETED) == 0) {
            break;
        }
        KeMemoryBarrier();

        uint32_t wireLen = meta & 0xFFFu;
        if (wireLen == 0) wireLen = USB4_DATA_FRAME_SIZE;
        port->DataRxFrames++;

        const uint8_t *src = port->DataRxBufs + (size_t)idx * USB4_DATA_FRAME_SIZE;
        if ((meta & (NHI_DESC_CRC_ERR | NHI_DESC_OVERRUN)) != 0 ||
            wireLen <= sizeof(TBIP_FRAME_HEADER)) {
            port->RxDrops++;
            port->RxAsmActive = FALSE;
            port->RxAsmLen = 0;
        } else {
            TBIP_FRAME_HEADER hdr;
            RtlCopyMemory(&hdr, src, sizeof(hdr));
            const uint8_t *pay = src + sizeof(TBIP_FRAME_HEADER);
            if (hdr.FrameSize == 0 || hdr.FrameSize > wireLen - sizeof(TBIP_FRAME_HEADER) ||
                hdr.FrameCount == 0 || hdr.FrameCount > 17u) {
                port->RxDrops++;
                port->RxAsmActive = FALSE;
                port->RxAsmLen = 0;
            } else if (hdr.FrameCount == 1u && hdr.FrameIndex == 0u) {
                /* Fast path: single-frame Ethernet packet */
                port->RxAsmActive = FALSE;
                port->RxAsmLen = 0;
                if (hdr.FrameSize <= BufCap) {
                    RtlCopyMemory(OutBuf, pay, hdr.FrameSize);
                    pktLen = hdr.FrameSize;
                    gotPacket = TRUE;
                } else {
                    port->RxDrops++;
                }
            } else if (hdr.FrameIndex == 0u) {
                /* Multi-frame start */
                if (port->RxAsmBuf && hdr.FrameSize <= USB4_TBIP_MAX_ETH_FRAME) {
                    RtlCopyMemory(port->RxAsmBuf, pay, hdr.FrameSize);
                    port->RxAsmLen = hdr.FrameSize;
                    port->RxAsmExpectedCount = hdr.FrameCount;
                    port->RxAsmNextIndex = 1u;
                    port->RxAsmFrameId = hdr.FrameId;
                    port->RxAsmActive = TRUE;
                } else {
                    port->RxDrops++;
                    port->RxAsmActive = FALSE;
                }
            } else if (port->RxAsmActive &&
                       hdr.FrameIndex == port->RxAsmNextIndex &&
                       hdr.FrameCount == port->RxAsmExpectedCount &&
                       hdr.FrameId == port->RxAsmFrameId &&
                       port->RxAsmLen + hdr.FrameSize <= USB4_TBIP_MAX_ETH_FRAME) {
                RtlCopyMemory(port->RxAsmBuf + port->RxAsmLen, pay, hdr.FrameSize);
                port->RxAsmLen += hdr.FrameSize;
                port->RxAsmNextIndex++;
                if (port->RxAsmNextIndex == port->RxAsmExpectedCount) {
                    port->RxAsmActive = FALSE;
                    if (port->RxAsmLen <= BufCap) {
                        RtlCopyMemory(OutBuf, port->RxAsmBuf, port->RxAsmLen);
                        pktLen = port->RxAsmLen;
                        gotPacket = TRUE;
                    } else {
                        port->RxDrops++;
                    }
                    port->RxAsmLen = 0;
                }
            } else {
                port->RxDrops++;
                port->RxAsmActive = FALSE;
                port->RxAsmLen = 0;
            }
        }

        /* Re-post RX descriptor immediately */
        port->DataRxRing[idx].Address  = port->DataRxBufsIova + (uint64_t)idx * USB4_DATA_FRAME_SIZE;
        port->DataRxRing[idx].Metadata = NHI_DESC_REQ_STS;
        port->DataRxRing[idx].Reserved = 0;
        port->DataRxCons++;
        port->DataRxProd = idx;
        reposted++;

        if (gotPacket) {
            port->EthRxPackets++;
            port->EthRxBytes += pktLen;
            break;
        }
    }

    if (reposted > 0) {
        KeMemoryBarrier();
        RegWrite32(port->Nhi, rxOff + NHI_RING_PROD_CONS, port->DataRxProd & 0xFFFFu);
    }

    KeReleaseSpinLock(&port->DataRxLock, oldIrql);
    if (gotPacket) {
        *OutLen = pktLen;
    }
    return gotPacket;
}

static void Usb4NetGetStats(void *Context, uint64_t *OutTxPkts, uint64_t *OutRxPkts,
                            uint64_t *OutTxBytes, uint64_t *OutRxBytes, uint64_t *OutRxDrops)
{
    PAPPLE_USB4_DEVICE_CONTEXT ctx = (PAPPLE_USB4_DEVICE_CONTEXT)Context;
    uint64_t txP = 0, rxP = 0, txB = 0, rxB = 0, drops = 0;
    for (uint32_t p = 0; p < APPLE_USB4_MAX_PORTS; p++) {
        if (ctx->Ports[p].Present) {
            txP   += ctx->Ports[p].EthTxPackets;
            rxP   += ctx->Ports[p].EthRxPackets;
            txB   += ctx->Ports[p].EthTxBytes;
            rxB   += ctx->Ports[p].EthRxBytes;
            drops += ctx->Ports[p].RxDrops;
        }
    }
    if (OutTxPkts)  *OutTxPkts  = txP;
    if (OutRxPkts)  *OutRxPkts  = rxP;
    if (OutTxBytes) *OutTxBytes = txB;
    if (OutRxBytes) *OutRxBytes = rxB;
    if (OutRxDrops) *OutRxDrops = drops;
}

static NTSTATUS EnableProtocolAdapter(
    PAPPLE_USB4_PORT_STATE Port,
    uint64_t Route,
    uint8_t AdapterPort,
    uint8_t CapId,
    BOOLEAN IsUsb3
)
{
    uint16_t cap = 0;
    NTSTATUS st = Usb4FindPortCap(Port, Route, AdapterPort, CapId, &cap);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    uint32_t v = 0;
    st = Usb4CfgRead32(Port, Route, NTASI_USB4_CFG_PORT, AdapterPort, cap, &v);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    if (IsUsb3) {
        /* USB3 ADP_USB_CS_0: Valid (BIT31) | PathEnable (BIT30) */
        v |= 0xC0000000u;
    } else {
        /* PCIe ADP_PCIE_CS_0: PathEnable (BIT31) */
        v |= 0x80000000u;
    }
    return Usb4CfgWrite32(Port, Route, NTASI_USB4_CFG_PORT, AdapterPort, cap, v);
}

static void Usb4ProbeDepth2Routers(PAPPLE_USB4_DEVICE_CONTEXT Ctx, PAPPLE_USB4_PORT_STATE Port)
{
    if (!Port->NhiActive || !Port->PeerEnumerated || Port->PeerIsXDomain ||
        Port->HostLanePort == 0u || Port->PeerMaxPort == 0u || !Port->PcieTunnelActive) {
        return;
    }

    uint64_t d1Route = (uint64_t)Port->HostLanePort;
    uint8_t d1PcieDown[4];
    uint8_t d1Usb3Down[4];
    uint32_t d1PcieDownCnt = 0u;
    uint32_t d1Usb3DownCnt = 0u;
    uint8_t d1ActiveLanes[6];
    uint16_t d1ActiveLaneCaps[6];
    uint32_t d1ActiveLaneCs0[6];
    uint32_t d1ActiveLaneCs1[6];
    uint32_t d1ActiveLaneCnt = 0u;

    /* 1. Scan Depth-1 router adapters: unlock downstream lanes and collect free PCIE_DOWN / USB3_DOWN adapters */
    for (uint8_t ap = 1u; ap <= Port->PeerMaxPort && ap < 64u; ap++) {
        uint32_t cs2 = 0u;
        if (!NT_SUCCESS(Usb4CfgRead32(Port, d1Route, NTASI_USB4_CFG_PORT, ap, ADP_CS_2, &cs2))) {
            continue;
        }
        uint32_t atype = cs2 & 0xFFFFFFu;
        if (atype == TB_TYPE_PCIE_DOWN && d1PcieDownCnt < 4u) {
            d1PcieDown[d1PcieDownCnt++] = ap;
        } else if (atype == TB_TYPE_USB3_DOWN && d1Usb3DownCnt < 4u) {
            d1Usb3Down[d1Usb3DownCnt++] = ap;
        } else if (atype == TB_TYPE_PORT && ap != Port->PeerUpLanePort && ap != (uint8_t)(Port->PeerUpLanePort + 1u)) {
            uint32_t cs4 = 0u;
            if (NT_SUCCESS(Usb4CfgRead32(Port, d1Route, NTASI_USB4_CFG_PORT, ap, ADP_CS_4, &cs4)) &&
                (cs4 & ADP_CS_4_LCK) != 0u) {
                (void)Usb4CfgWrite32(Port, d1Route, NTASI_USB4_CFG_PORT, ap, ADP_CS_4, cs4 & ~ADP_CS_4_LCK);
            }
            uint16_t lcap = 0u;
            uint32_t lcs0 = 0u, lcs1 = 0u;
            if (d1ActiveLaneCnt < 6u &&
                NT_SUCCESS(Usb4FindPortCap(Port, d1Route, ap, ADP_CAP_LANE, &lcap)) &&
                NT_SUCCESS(Usb4CfgRead32(Port, d1Route, NTASI_USB4_CFG_PORT, ap, (uint16_t)(lcap + LANE_ADP_CS_0), &lcs0)) &&
                NT_SUCCESS(Usb4CfgRead32(Port, d1Route, NTASI_USB4_CFG_PORT, ap, (uint16_t)(lcap + LANE_ADP_CS_1), &lcs1))) {
                uint32_t lst = (lcs1 >> LANE_CS1_STATE_SHIFT) & LANE_CS1_STATE_MASK;
                if (lst == 2u) { /* CL0 */
                    d1ActiveLanes[d1ActiveLaneCnt]    = ap;
                    d1ActiveLaneCaps[d1ActiveLaneCnt] = lcap;
                    d1ActiveLaneCs0[d1ActiveLaneCnt]  = lcs0;
                    d1ActiveLaneCs1[d1ActiveLaneCnt]  = lcs1;
                    d1ActiveLaneCnt++;
                }
            }
        }
    }
    Port->D1LanesUnlocked = TRUE;

    BOOLEAN anyNewPcieTunnel = FALSE;
    uint8_t skipPairedLane = 0u;

    /* 2. Enumerate any Depth-2 USB4/TBT3 router behind each CL0 downstream lane */
    for (uint32_t li = 0u; li < d1ActiveLaneCnt && Port->D2Count < 3u; li++) {
        uint8_t dl = d1ActiveLanes[li];
        if (dl == skipPairedLane) {
            continue;
        }
        uint64_t d2Route = ((uint64_t)dl << 8) | d1Route;

        /* Skip if this downstream lane (or its pair) was already enumerated */
        BOOLEAN already = FALSE;
        for (uint32_t k = 0u; k < Port->D2Count; k++) {
            if (Port->D2[k].Route == d2Route ||
                Port->D2[k].ParentDownLane == dl ||
                (uint8_t)(Port->D2[k].ParentDownLane + 1u) == dl) {
                already = TRUE;
                break;
            }
        }
        if (already) {
            continue;
        }

        uint32_t d2Cs[7];
        uint8_t d2UpPort = 0u;
        RtlZeroMemory(d2Cs, sizeof(d2Cs));
        if (!NT_SUCCESS(Usb4CfgReadEx(Port, d2Route, NTASI_USB4_CFG_SWITCH, 0, 0, 7u, d2Cs, &d2UpPort))) {
            continue;
        }

        uint16_t d2Vid = (uint16_t)(d2Cs[0] & 0xFFFFu);
        uint16_t d2Did = (uint16_t)(d2Cs[0] >> 16);
        uint8_t  d2UpLane = (d2UpPort != 0u) ? d2UpPort : (uint8_t)((d2Cs[1] >> 8) & 0x3Fu);
        uint8_t  d2MaxPort = (uint8_t)((d2Cs[1] >> 14) & 0x3Fu);
        uint8_t  d2Ver = (uint8_t)((d2Cs[4] >> 24) & 0xFFu);
        BOOLEAN  d2IsUsb4 = ((d2Ver >> 5) >= 1u) ? TRUE : FALSE;

        /* Paired Lane 1 (dl + 1) belongs to this same downstream link */
        skipPairedLane = (uint8_t)(dl + 1u);

        /* Enumerate Depth-2 router (ROUTER_CS_1..CS_4: depth=2, V=1, route=d2Route, CMUV/delay) */
        uint32_t d2Enum[4];
        d2Enum[0] = (d2Cs[1] & ~((0x3Fu << 8) | (0x7u << 20))) |
                    (((uint32_t)d2UpLane & 0x3Fu) << 8) | (2u << 20);
        d2Enum[1] = (uint32_t)(d2Route & 0xFFFFFFFFULL);
        d2Enum[2] = (uint32_t)((d2Route >> 32) & 0x7FFFFFFFULL) | 0x80000000u;
        if (d2IsUsb4) {
            uint32_t cmuv = ((d2Ver >> 5) >= 2u) ? 0x20u : 0x10u;
            d2Enum[3] = (d2Cs[4] & 0xFFFF0000u) | (cmuv << 8) | 0xFFu;
        } else {
            d2Enum[3] = (d2Cs[4] & 0xFFFFFF00u) | 0xFFu;
        }
        (void)Usb4CfgWrite(Port, d2Route, NTASI_USB4_CFG_SWITCH, 0, 1u, 4u, d2Enum);

        /* Attempt dual-lane bonding on Depth-1 dl <-> Depth-2 d2UpLane (20G -> 40G) */
        uint32_t curLcs1 = d1ActiveLaneCs1[li];
        uint32_t curWid = (curLcs1 >> LANE_CS1_CUR_WIDTH_SHIFT) & LANE_CS1_CUR_WIDTH_MASK;
        if (curWid < 2u && ((d1ActiveLaneCs0[li] >> 20) & 0x3Fu) >= 2u) {
            uint16_t d2LaneCap = 0u;
            uint32_t d2Lcs1 = 0u;
            if (NT_SUCCESS(Usb4FindPortCap(Port, d2Route, d2UpLane, ADP_CAP_LANE, &d2LaneCap)) &&
                NT_SUCCESS(Usb4CfgRead32(Port, d2Route, NTASI_USB4_CFG_PORT, d2UpLane,
                                         (uint16_t)(d2LaneCap + LANE_ADP_CS_1), &d2Lcs1))) {
                d2Lcs1 = (d2Lcs1 & ~LANE_CS1_TARGET_WIDTH_MASK) | LANE_CS1_TARGET_WIDTH_DUAL;
                (void)Usb4CfgWrite32(Port, d2Route, NTASI_USB4_CFG_PORT, d2UpLane,
                                     (uint16_t)(d2LaneCap + LANE_ADP_CS_1), d2Lcs1);
                uint32_t d1Lcs1 = (curLcs1 & ~LANE_CS1_TARGET_WIDTH_MASK) | LANE_CS1_TARGET_WIDTH_DUAL | LANE_CS1_LB;
                (void)Usb4CfgWrite32(Port, d1Route, NTASI_USB4_CFG_PORT, dl,
                                     (uint16_t)(d1ActiveLaneCaps[li] + LANE_ADP_CS_1), d1Lcs1);
                for (int w = 0; w < 40; w++) {
                    DelayUs(5000u);
                    if (NT_SUCCESS(Usb4CfgRead32(Port, d1Route, NTASI_USB4_CFG_PORT, dl,
                                                 (uint16_t)(d1ActiveLaneCaps[li] + LANE_ADP_CS_1), &curLcs1))) {
                        curWid = (curLcs1 >> LANE_CS1_CUR_WIDTH_SHIFT) & LANE_CS1_CUR_WIDTH_MASK;
                        if (curWid >= 2u) break;
                    }
                }
            }
        }

        uint32_t d2SpdCode = (curLcs1 >> LANE_CS1_CUR_SPEED_SHIFT) & LANE_CS1_CUR_SPEED_MASK;
        uint32_t d2PerLane = (d2SpdCode == 0x2u) ? 40u : (d2SpdCode == 0x4u ? 20u : (d2SpdCode == 0x8u ? 10u : 0u));
        uint8_t  d2Lanes   = (curWid >= 2u) ? 2u : 1u;

        if (d2IsUsb4) {
            struct ntasi_usb4_router_ops rops;
            rops.read32 = RouterCoreRead32;
            rops.write32 = RouterCoreWrite32;
            rops.poll32 = RouterCorePoll32;
            (void)ntasi_usb4_router_configure(&rops, Port, d2Route, 1);
            Usb4EnableLinkTmuHiFiBi(Port, d1Route, dl, d2Route, d2UpLane);
        }

        /* Scan Depth-2 router adapters for PCIE_UP, USB3_UP, and DP_OUT */
        uint8_t d2PcieUp = 0u, d2Usb3Up = 0u;
        uint8_t d2DpOut[2] = { 0u, 0u };
        uint8_t d2DpOutCnt = 0u;
        for (uint8_t ap = 1u; ap <= d2MaxPort && ap < 64u; ap++) {
            uint32_t at = 0u;
            if (!NT_SUCCESS(Usb4CfgRead32(Port, d2Route, NTASI_USB4_CFG_PORT, ap, ADP_CS_2, &at))) {
                continue;
            }
            at &= 0xFFFFFFu;
            if (at == TB_TYPE_PCIE_UP && d2PcieUp == 0u) d2PcieUp = ap;
            else if (at == TB_TYPE_USB3_UP && d2Usb3Up == 0u) d2Usb3Up = ap;
            else if (at == NTASI_USB4_TYPE_DP_OUT && d2DpOutCnt < 2u) d2DpOut[d2DpOutCnt++] = ap;
        }

        uint32_t idx = Port->D2Count++;
        RtlZeroMemory(&Port->D2[idx], sizeof(Port->D2[idx]));
        Port->D2[idx].Route          = d2Route;
        Port->D2[idx].VendorId       = d2Vid;
        Port->D2[idx].DeviceId       = d2Did;
        Port->D2[idx].Usb4Version    = d2Ver;
        Port->D2[idx].MaxPort        = d2MaxPort;
        Port->D2[idx].ParentDownLane = dl;
        Port->D2[idx].UpLane         = d2UpLane;
        Port->D2[idx].PcieUp         = d2PcieUp;
        Port->D2[idx].Usb3Up         = d2Usb3Up;
        Port->D2[idx].DpOutCount     = d2DpOutCnt;
        Port->D2[idx].DpOutPorts[0]  = d2DpOut[0];
        Port->D2[idx].DpOutPorts[1]  = d2DpOut[1];
        Port->D2[idx].LinkWidth      = d2Lanes;
        Port->D2[idx].LinkSpeedGbps  = (uint16_t)(d2PerLane * d2Lanes);

        /* Pick an unused Depth-1 PCIE_DOWN adapter and build Depth-2 PCIe tunnel (Hop 9 on link, Hop 8 on adapters) */
        if (d2PcieUp != 0u) {
            uint8_t pcieDown = 0u;
            for (uint32_t pi = 0u; pi < d1PcieDownCnt; pi++) {
                BOOLEAN used = FALSE;
                for (uint32_t k = 0u; k < idx; k++) {
                    if (Port->D2[k].ParentPcieDown == d1PcieDown[pi]) { used = TRUE; break; }
                }
                if (!used) { pcieDown = d1PcieDown[pi]; break; }
            }
            uint16_t d1Cap = 0u, d2Cap = 0u;
            if (pcieDown != 0u &&
                NT_SUCCESS(Usb4FindPortCap(Port, d1Route, pcieDown, ADP_CAP_PCIE, &d1Cap)) &&
                NT_SUCCESS(Usb4FindPortCap(Port, d2Route, d2PcieUp, ADP_CAP_PCIE, &d2Cap))) {
                Port->D2[idx].ParentPcieDown = pcieDown;

                uint32_t c1 = 0u, c2 = 0u;
                if (NT_SUCCESS(Usb4CfgRead32(Port, d1Route, NTASI_USB4_CFG_PORT, pcieDown, d1Cap, &c1))) {
                    (void)Usb4CfgWrite32(Port, d1Route, NTASI_USB4_CFG_PORT, pcieDown, d1Cap, c1 & ~0x80000000u);
                }
                if (NT_SUCCESS(Usb4CfgRead32(Port, d2Route, NTASI_USB4_CFG_PORT, d2PcieUp, d2Cap, &c2))) {
                    (void)Usb4CfgWrite32(Port, d2Route, NTASI_USB4_CFG_PORT, d2PcieUp, d2Cap, c2 & ~0x80000000u);
                }
                DelayUs(2000u);

                uint8_t laneWant = (d2Lanes >= 2u) ? 32u : 16u;
                uint8_t crD1Pcie = Usb4SafeHopCredits(Port, d1Route, pcieDown, 7u, FALSE);
                uint8_t crD2Lane = Usb4SafeHopCredits(Port, d2Route, d2UpLane, laneWant, TRUE);
                uint8_t crD2Pcie = Usb4SafeHopCredits(Port, d2Route, d2PcieUp, 7u, FALSE);
                uint8_t crD1Lane = Usb4SafeHopCredits(Port, d1Route, dl, laneWant, TRUE);

                NTSTATUS s1 = WriteHopEntryEx(Port, d1Route, pcieDown, 8u, dl, 9u, crD1Pcie, 3u, TRUE, TRUE, FALSE, TRUE);
                NTSTATUS s2 = WriteHopEntryEx(Port, d2Route, d2UpLane, 9u, d2PcieUp, 8u, crD2Lane, 3u, TRUE, FALSE, FALSE, TRUE);
                NTSTATUS s3 = WriteHopEntryEx(Port, d2Route, d2PcieUp, 8u, d2UpLane, 9u, crD2Pcie, 3u, TRUE, TRUE, FALSE, TRUE);
                NTSTATUS s4 = WriteHopEntryEx(Port, d1Route, dl, 9u, pcieDown, 8u, crD1Lane, 3u, TRUE, FALSE, FALSE, TRUE);

                if (NT_SUCCESS(s1) && NT_SUCCESS(s2) && NT_SUCCESS(s3) && NT_SUCCESS(s4)) {
                    BOOLEAN bothV2 = ((Port->PeerUsb4Version >> 5) >= 2u && (d2Ver >> 5) >= 2u) ? TRUE : FALSE;
                    if (bothV2) {
                        uint32_t x1 = 0u, x2 = 0u;
                        BOOLEAN wantEe = (d2SpdCode == 0x2u) ? TRUE : FALSE;
                        if (NT_SUCCESS(Usb4CfgRead32(Port, d1Route, NTASI_USB4_CFG_PORT, pcieDown, (uint16_t)(d1Cap + 1u), &x1)) &&
                            NT_SUCCESS(Usb4CfgRead32(Port, d2Route, NTASI_USB4_CFG_PORT, d2PcieUp, (uint16_t)(d2Cap + 1u), &x2))) {
                            (void)Usb4CfgWrite32(Port, d1Route, NTASI_USB4_CFG_PORT, pcieDown, (uint16_t)(d1Cap + 1u),
                                                 wantEe ? (x1 | 1u) : (x1 & ~1u));
                            (void)Usb4CfgWrite32(Port, d2Route, NTASI_USB4_CFG_PORT, d2PcieUp, (uint16_t)(d2Cap + 1u),
                                                 wantEe ? (x2 | 1u) : (x2 & ~1u));
                        }
                    }

                    /* Enable Depth-2 PCIE_UP PE FIRST, then Depth-1 PCIE_DOWN PE */
                    NTSTATUS e1 = Usb4CfgRead32(Port, d2Route, NTASI_USB4_CFG_PORT, d2PcieUp, d2Cap, &c2);
                    if (NT_SUCCESS(e1)) {
                        e1 = Usb4CfgWrite32(Port, d2Route, NTASI_USB4_CFG_PORT, d2PcieUp, d2Cap, c2 | 0x80000000u);
                    }
                    NTSTATUS e2 = Usb4CfgRead32(Port, d1Route, NTASI_USB4_CFG_PORT, pcieDown, d1Cap, &c1);
                    if (NT_SUCCESS(e2)) {
                        e2 = Usb4CfgWrite32(Port, d1Route, NTASI_USB4_CFG_PORT, pcieDown, d1Cap, c1 | 0x80000000u);
                    }
                    if (NT_SUCCESS(e1) && NT_SUCCESS(e2)) {
                        Port->D2[idx].PcieTunnelActive = 1u;
                        anyNewPcieTunnel = TRUE;
                    }
                }
            }
        }

        /* Optional Depth-2 USB3 tunnel (Hop 8) if Depth-2 exposes USB3_UP */
        if (!Port->ProxyUsb4Only && d2Usb3Up != 0u) {
            uint8_t usb3Down = 0u;
            for (uint32_t ui = 0u; ui < d1Usb3DownCnt; ui++) {
                BOOLEAN used = FALSE;
                for (uint32_t k = 0u; k < idx; k++) {
                    if (Port->D2[k].ParentUsb3Down == d1Usb3Down[ui]) { used = TRUE; break; }
                }
                if (!used) { usb3Down = d1Usb3Down[ui]; break; }
            }
            if (usb3Down != 0u) {
                Port->D2[idx].ParentUsb3Down = usb3Down;
                uint8_t uLaneWant = (d2Lanes >= 2u) ? 32u : 16u;
                uint8_t uCrD1Usb3 = Usb4SafeHopCredits(Port, d1Route, usb3Down, 7u, FALSE);
                uint8_t uCrD2Lane = Usb4SafeHopCredits(Port, d2Route, d2UpLane, uLaneWant, TRUE);
                uint8_t uCrD2Usb3 = Usb4SafeHopCredits(Port, d2Route, d2Usb3Up, 7u, FALSE);
                uint8_t uCrD1Lane = Usb4SafeHopCredits(Port, d1Route, dl, uLaneWant, TRUE);
                NTSTATUS u1 = WriteHopEntryEx(Port, d1Route, usb3Down, 8u, dl, 8u, uCrD1Usb3, 3u, TRUE, TRUE, FALSE, TRUE);
                NTSTATUS u2 = WriteHopEntryEx(Port, d2Route, d2UpLane, 8u, d2Usb3Up, 8u, uCrD2Lane, 3u, TRUE, FALSE, FALSE, TRUE);
                NTSTATUS u3 = WriteHopEntryEx(Port, d2Route, d2Usb3Up, 8u, d2UpLane, 8u, uCrD2Usb3, 3u, TRUE, TRUE, FALSE, TRUE);
                NTSTATUS u4 = WriteHopEntryEx(Port, d1Route, dl, 8u, usb3Down, 8u, uCrD1Lane, 3u, TRUE, FALSE, FALSE, TRUE);
                if (NT_SUCCESS(u1) && NT_SUCCESS(u2) && NT_SUCCESS(u3) && NT_SUCCESS(u4)) {
                    NTSTATUS eu1 = EnableProtocolAdapter(Port, d1Route, usb3Down, ADP_CAP_USB3, TRUE);
                    NTSTATUS eu2 = EnableProtocolAdapter(Port, d2Route, d2Usb3Up, ADP_CAP_USB3, TRUE);
                    if (NT_SUCCESS(eu1) && NT_SUCCESS(eu2)) {
                        Port->D2[idx].Usb3TunnelActive = 1u;
                    }
                }
            }
        }

        USB4_LOG(DPFLTR_INFO_LEVEL,
                 "port%u: Depth-2 router 0x%llx %04x:%04x v0x%02x (%u Gbps x%u) pcie=%u(%u->%u) usb3=%u(%u->%u)\n",
                 Port->PortIndex, (unsigned long long)d2Route, d2Vid, d2Did, d2Ver,
                 Port->D2[idx].LinkSpeedGbps, d2Lanes,
                 Port->D2[idx].PcieTunnelActive, Port->D2[idx].ParentPcieDown, d2PcieUp,
                 Port->D2[idx].Usb3TunnelActive, Port->D2[idx].ParentUsb3Down, d2Usb3Up);
    }

    if (anyNewPcieTunnel) {
        /* Wait 1000 ms for newly tunneled Depth-2 PCIe endpoint/switch (e.g. TB4 NVMe) to train behind dock */
        for (uint32_t s = 0u; s < 20u; s++) {
            DelayUs(50000u);
            RtkitDrainMailbox(Port);
        }
        AcioPcieBringUp(Ctx, Port);
    }
}

/* -------------------------------------------------------------------------
 * USB4 DisplayPort Tunneling (USB4 Chapter 10 & Apple T6050 atc{p}-dpin{k})
 * ------------------------------------------------------------------------- */

static NTSTATUS AcioDpInSetActive(
    PAPPLE_USB4_PORT_STATE Port,
    uint32_t DpInIndex,
    BOOLEAN Active
)
{
    if (!Port->Powered || !Port->CioResetDone ||
        DpInIndex >= NTASI_APPLE_DPIN_MAX_INSTANCES ||
        Port->DpInRegs[DpInIndex] == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }

    volatile uint8_t *dpin = Port->DpInRegs[DpInIndex];
    if (Active) {
        /* T6050 safety gate: never clear DPTX_INACTIVE while HPD is low. */
        if (!PollReg32(dpin, NTASI_APPLE_DPIN_REG_STATUS,
                       NTASI_APPLE_DPIN_STATUS_HPD,
                       NTASI_APPLE_DPIN_STATUS_HPD, 100000u)) {
            USB4_LOG(DPFLTR_WARNING_LEVEL,
                     "port%u: dpin%u activate refused: HPD low (sts=0x%x ctrl=0x%x ack=0x%x)\n",
                     Port->PortIndex, DpInIndex,
                     RegRead32(dpin, NTASI_APPLE_DPIN_REG_STATUS),
                     RegRead32(dpin, NTASI_APPLE_DPIN_REG_CTRL),
                     RegRead32(dpin, NTASI_APPLE_DPIN_REG_ACK));
            return STATUS_DEVICE_NOT_CONNECTED;
        }
        uint32_t ctrl = RegRead32(dpin, NTASI_APPLE_DPIN_REG_CTRL);
        RegWrite32(dpin, NTASI_APPLE_DPIN_REG_CTRL, ctrl & ~NTASI_APPLE_DPIN_CTRL_INACTIVE);
        if (!PollReg32(dpin, NTASI_APPLE_DPIN_REG_ACK,
                       NTASI_APPLE_DPIN_ACK_INACTIVE, 0u, 200000u)) {
            USB4_LOG(DPFLTR_WARNING_LEVEL,
                     "port%u: dpin%u activate ACK timeout (sts=0x%x ctrl=0x%x ack=0x%x)\n",
                     Port->PortIndex, DpInIndex,
                     RegRead32(dpin, NTASI_APPLE_DPIN_REG_STATUS),
                     RegRead32(dpin, NTASI_APPLE_DPIN_REG_CTRL),
                     RegRead32(dpin, NTASI_APPLE_DPIN_REG_ACK));
            return STATUS_IO_TIMEOUT;
        }
    } else {
        uint32_t ctrl = RegRead32(dpin, NTASI_APPLE_DPIN_REG_CTRL);
        RegWrite32(dpin, NTASI_APPLE_DPIN_REG_CTRL, ctrl | NTASI_APPLE_DPIN_CTRL_INACTIVE);
        if (!PollReg32(dpin, NTASI_APPLE_DPIN_REG_ACK,
                       NTASI_APPLE_DPIN_ACK_INACTIVE,
                       NTASI_APPLE_DPIN_ACK_INACTIVE, 200000u)) {
            USB4_LOG(DPFLTR_WARNING_LEVEL,
                     "port%u: dpin%u deactivate ACK timeout (sts=0x%x ctrl=0x%x ack=0x%x)\n",
                     Port->PortIndex, DpInIndex,
                     RegRead32(dpin, NTASI_APPLE_DPIN_REG_STATUS),
                     RegRead32(dpin, NTASI_APPLE_DPIN_REG_CTRL),
                     RegRead32(dpin, NTASI_APPLE_DPIN_REG_ACK));
            return STATUS_IO_TIMEOUT;
        }
    }
    return STATUS_SUCCESS;
}

static void Usb4DpServiceBwRequests(PAPPLE_USB4_PORT_STATE Port)
{
    if (!Port->DpTunnel.BwAllocMode || Port->DpTunnel.HostDpInPort == 0u ||
        Port->DpTunnel.HostDpCap == 0u) {
        return;
    }

    uint16_t cap = Port->DpTunnel.HostDpCap;
    uint8_t adp = Port->DpTunnel.HostDpInPort;
    uint32_t cs8 = 0u;
    if (!NT_SUCCESS(Usb4CfgRead32(Port, 0u, NTASI_USB4_CFG_PORT, adp,
                                  (uint16_t)(cap + NTASI_USB4_ADP_DP_CS_8), &cs8))) {
        return;
    }

    if ((cs8 & NTASI_USB4_ADP_DP_CS_8_DR) != 0u) {
        if (!Port->DpTunnel.BwHeldAck) {
            uint32_t reqUnits = cs8 & NTASI_USB4_ADP_DP_CS_8_REQ_BW_MASK;
            uint32_t allocUnits = (reqUnits <= Port->DpTunnel.BwEstimatedUnits)
                                      ? reqUnits
                                      : Port->DpTunnel.BwEstimatedUnits;
            uint32_t stWord = 0u, cs2 = 0u;
            if (NT_SUCCESS(Usb4CfgRead32(Port, 0u, NTASI_USB4_CFG_PORT, adp,
                                         (uint16_t)(cap + NTASI_USB4_DP_STATUS), &stWord))) {
                stWord = ntasi_usb4_dp_pack_alloc_bw_status(stWord, (uint8_t)allocUnits);
                (void)Usb4CfgWrite32(Port, 0u, NTASI_USB4_CFG_PORT, adp,
                                     (uint16_t)(cap + NTASI_USB4_DP_STATUS), stWord);
                Port->DpTunnel.BwAllocatedUnits = allocUnits;
            }
            if (NT_SUCCESS(Usb4CfgRead32(Port, 0u, NTASI_USB4_CFG_PORT, adp,
                                         (uint16_t)(cap + NTASI_USB4_ADP_DP_CS_2), &cs2))) {
                (void)Usb4CfgWrite32(Port, 0u, NTASI_USB4_CFG_PORT, adp,
                                     (uint16_t)(cap + NTASI_USB4_ADP_DP_CS_2),
                                     cs2 | NTASI_USB4_ADP_DP_CS_2_CA);
                BOOLEAN cleared = FALSE;
                for (int w = 0; w < 25; w++) {
                    DelayUs(1000u);
                    if (NT_SUCCESS(Usb4CfgRead32(Port, 0u, NTASI_USB4_CFG_PORT, adp,
                                                 (uint16_t)(cap + NTASI_USB4_ADP_DP_CS_8), &cs8)) &&
                        (cs8 & NTASI_USB4_ADP_DP_CS_8_DR) == 0u) {
                        cleared = TRUE;
                        break;
                    }
                }
                if (cleared) {
                    (void)Usb4CfgWrite32(Port, 0u, NTASI_USB4_CFG_PORT, adp,
                                         (uint16_t)(cap + NTASI_USB4_ADP_DP_CS_2),
                                         cs2 & ~NTASI_USB4_ADP_DP_CS_2_CA);
                    Port->DpTunnel.BwHeldAck = FALSE;
                } else {
                    /* Apple Silicon held-ack behavior: keep CA high until DR drops. */
                    Port->DpTunnel.BwHeldAck = TRUE;
                }
                Port->DpTunnel.BwRequestsHandled++;
            }
        }
    } else if (Port->DpTunnel.BwHeldAck) {
        uint32_t cs2 = 0u;
        if (NT_SUCCESS(Usb4CfgRead32(Port, 0u, NTASI_USB4_CFG_PORT, adp,
                                     (uint16_t)(cap + NTASI_USB4_ADP_DP_CS_2), &cs2))) {
            (void)Usb4CfgWrite32(Port, 0u, NTASI_USB4_CFG_PORT, adp,
                                 (uint16_t)(cap + NTASI_USB4_ADP_DP_CS_2),
                                 cs2 & ~NTASI_USB4_ADP_DP_CS_2_CA);
        }
        Port->DpTunnel.BwHeldAck = FALSE;
    }
}

static void Usb4DpTunnelTeardown(
    PAPPLE_USB4_PORT_STATE Port,
    BOOLEAN RouterAlive
)
{
    BOOLEAN wasActive = Port->DpTunnel.Active;
    BOOLEAN hadNotified = Port->DpTunnel.NotifiedTypeC;
    uint32_t dpInIdx = Port->DpTunnel.DpInIndex;

    if (hadNotified) {
        (void)NotifyTypecDpTunnel(Port->PortIndex, FALSE, dpInIdx, 0u, 0u, FALSE);
        Port->DpTunnel.NotifiedTypeC = FALSE;
    }

    if (wasActive && Port->Powered && Port->CioResetDone &&
        dpInIdx < NTASI_APPLE_DPIN_MAX_INSTANCES && Port->DpInRegs[dpInIdx] != NULL) {
        (void)AcioDpInSetActive(Port, dpInIdx, FALSE);
        RegWrite32(Port->DpInRegs[dpInIdx], NTASI_APPLE_DPIN_REG_IRQ_ENABLE, 0u);
    }

    if (RouterAlive && Port->NhiActive && Port->LinkUp) {
        uint32_t v = 0u;
        if (Port->DpTunnel.PeerDpOutPort != 0u && Port->DpTunnel.PeerDpCap != 0u) {
            if (NT_SUCCESS(Usb4CfgRead32(Port, Port->DpTunnel.PeerRoute, NTASI_USB4_CFG_PORT,
                                         Port->DpTunnel.PeerDpOutPort, Port->DpTunnel.PeerDpCap, &v))) {
                (void)Usb4CfgWrite32(Port, Port->DpTunnel.PeerRoute, NTASI_USB4_CFG_PORT,
                                     Port->DpTunnel.PeerDpOutPort, Port->DpTunnel.PeerDpCap,
                                     v & ~(NTASI_USB4_ADP_DP_CS_0_AE | NTASI_USB4_ADP_DP_CS_0_VE));
            }
        }
        if (Port->DpTunnel.HostDpInPort != 0u && Port->DpTunnel.HostDpCap != 0u) {
            if (NT_SUCCESS(Usb4CfgRead32(Port, 0u, NTASI_USB4_CFG_PORT,
                                         Port->DpTunnel.HostDpInPort, Port->DpTunnel.HostDpCap, &v))) {
                (void)Usb4CfgWrite32(Port, 0u, NTASI_USB4_CFG_PORT,
                                     Port->DpTunnel.HostDpInPort, Port->DpTunnel.HostDpCap,
                                     v & ~(NTASI_USB4_ADP_DP_CS_0_AE | NTASI_USB4_ADP_DP_CS_0_VE));
            }
            if (NT_SUCCESS(Usb4CfgRead32(Port, 0u, NTASI_USB4_CFG_PORT,
                                         Port->DpTunnel.HostDpInPort,
                                         (uint16_t)(Port->DpTunnel.HostDpCap + NTASI_USB4_ADP_DP_CS_3), &v))) {
                (void)Usb4CfgWrite32(Port, 0u, NTASI_USB4_CFG_PORT,
                                     Port->DpTunnel.HostDpInPort,
                                     (uint16_t)(Port->DpTunnel.HostDpCap + NTASI_USB4_ADP_DP_CS_3),
                                     (v & ~NTASI_USB4_ADP_DP_CS_3_HPD_PROPAGATE) | NTASI_USB4_ADP_DP_CS_3_HPDC);
            }
        }
        /* Deactivate programmed hops and return NFC credits. */
        for (uint32_t i = 0u; i < Port->DpTunnel.Plan.hop_count && i < NTASI_USB4_DP_MAX_HOPS; i++) {
            const struct ntasi_usb4_dp_hop_spec *h = &Port->DpTunnel.Plan.hops[i];
            (void)WriteHopEntryEx(Port, h->route, h->in_port, h->in_hop,
                                  h->out_port, h->out_hop, 0u, h->priority,
                                  h->ingress_fc != 0u, h->egress_fc != 0u, FALSE, FALSE);
            if (Port->DpTunnel.AllocatedNfcCredits[i] != 0u) {
                uint32_t cs4 = 0u;
                if (NT_SUCCESS(Usb4CfgRead32(Port, h->route, NTASI_USB4_CFG_PORT,
                                             h->in_port, ADP_CS_4, &cs4))) {
                    uint32_t nextCs4 = ntasi_usb4_dp_apply_nfc_delta(
                        cs4, -(int32_t)Port->DpTunnel.AllocatedNfcCredits[i]);
                    (void)Usb4CfgWrite32(Port, h->route, NTASI_USB4_CFG_PORT,
                                         h->in_port, ADP_CS_4, nextCs4);
                }
                Port->DpTunnel.AllocatedNfcCredits[i] = 0u;
            }
        }
    }

    if (wasActive) {
        USB4_LOG(DPFLTR_INFO_LEVEL, "port%u: DP tunnel torn down (dpin%u, routerAlive=%u)\n",
                 Port->PortIndex, dpInIdx, RouterAlive ? 1u : 0u);
    }
    RtlZeroMemory(&Port->DpTunnel, sizeof(Port->DpTunnel));
}

static void Usb4DpTunnelProbeAndService(PAPPLE_USB4_PORT_STATE Port)
{
    if (!Port->NhiActive || !Port->LinkUp || !Port->PeerEnumerated || Port->PeerIsXDomain) {
        return;
    }
    if (Port->HostDpInCount == 0u || Port->HostLanePort == 0u || Port->PeerUpLanePort == 0u) {
        return;
    }

    /* If a DP tunnel is active, service BW requests and watch DP OUT HPD. */
    if (Port->DpTunnel.Active) {
        Usb4DpServiceBwRequests(Port);
        if (Port->DpTunnel.DpInIndex < NTASI_APPLE_DPIN_MAX_INSTANCES &&
            Port->DpInRegs[Port->DpTunnel.DpInIndex] != NULL &&
            Port->Powered && Port->CioResetDone) {
            uint32_t irqSt = RegRead32(Port->DpInRegs[Port->DpTunnel.DpInIndex],
                                       NTASI_APPLE_DPIN_REG_IRQ_STATUS);
            if (irqSt != 0u) {
                RegWrite32(Port->DpInRegs[Port->DpTunnel.DpInIndex],
                           NTASI_APPLE_DPIN_REG_IRQ_STATUS, irqSt);
            }
        }
        uint32_t outCs2 = 0u;
        if (NT_SUCCESS(Usb4CfgRead32(Port, Port->DpTunnel.PeerRoute, NTASI_USB4_CFG_PORT,
                                     Port->DpTunnel.PeerDpOutPort,
                                     (uint16_t)(Port->DpTunnel.PeerDpCap + NTASI_USB4_ADP_DP_CS_2),
                                     &outCs2))) {
            if ((outCs2 & NTASI_USB4_ADP_DP_CS_2_HPD) == 0u) {
                Port->DpTunnel.HpdDropStreak++;
                if (Port->DpTunnel.HpdDropStreak >= 3u) {
                    USB4_LOG(DPFLTR_INFO_LEVEL,
                             "port%u: peer DP OUT %u HPD dropped; tearing down DP tunnel\n",
                             Port->PortIndex, Port->DpTunnel.PeerDpOutPort);
                    Usb4DpTunnelTeardown(Port, TRUE);
                }
            } else {
                Port->DpTunnel.HpdDropStreak = 0u;
            }
        }
        return;
    }

    if (Port->DpTunnel.RetryCooldownTicks > 0u) {
        Port->DpTunnel.RetryCooldownTicks--;
        return;
    }

    /* Search Depth-1 DP OUT adapters first, then Depth-2 DP OUT adapters for active HPD. */
    uint64_t d1Route = (uint64_t)Port->HostLanePort;
    uint64_t targetRoute = 0u;
    uint8_t  targetDepth = 0u;
    uint8_t  targetDpOut = 0u;
    uint16_t targetDpCap = 0u;
    uint8_t  targetD1DownLane = 0u;
    uint8_t  targetD2UpLane = 0u;

    for (uint8_t i = 0u; i < Port->PeerDpOutCount && targetDpOut == 0u; i++) {
        uint8_t ap = Port->PeerDpOutPorts[i];
        uint16_t cap = 0u;
        uint32_t cs2 = 0u;
        if (NT_SUCCESS(Usb4FindPortCap(Port, d1Route, ap, NTASI_USB4_ADP_CAP_DP, &cap)) &&
            NT_SUCCESS(Usb4CfgRead32(Port, d1Route, NTASI_USB4_CFG_PORT, ap,
                                     (uint16_t)(cap + NTASI_USB4_ADP_DP_CS_2), &cs2)) &&
            (cs2 & NTASI_USB4_ADP_DP_CS_2_HPD) != 0u) {
            targetRoute = d1Route;
            targetDepth = 1u;
            targetDpOut = ap;
            targetDpCap = cap;
        }
    }
    for (uint32_t d = 0u; d < Port->D2Count && targetDpOut == 0u; d++) {
        for (uint8_t i = 0u; i < Port->D2[d].DpOutCount && targetDpOut == 0u; i++) {
            uint8_t ap = Port->D2[d].DpOutPorts[i];
            uint16_t cap = 0u;
            uint32_t cs2 = 0u;
            if (NT_SUCCESS(Usb4FindPortCap(Port, Port->D2[d].Route, ap, NTASI_USB4_ADP_CAP_DP, &cap)) &&
                NT_SUCCESS(Usb4CfgRead32(Port, Port->D2[d].Route, NTASI_USB4_CFG_PORT, ap,
                                         (uint16_t)(cap + NTASI_USB4_ADP_DP_CS_2), &cs2)) &&
                (cs2 & NTASI_USB4_ADP_DP_CS_2_HPD) != 0u) {
                targetRoute = Port->D2[d].Route;
                targetDepth = 2u;
                targetDpOut = ap;
                targetDpCap = cap;
                targetD1DownLane = Port->D2[d].ParentDownLane;
                targetD2UpLane = Port->D2[d].UpLane;
            }
        }
    }

    if (targetDpOut == 0u) {
        return; /* No monitor connected to any downstream DP OUT adapter yet. */
    }

    uint8_t hostDpIn = Port->HostDpInPorts[0];
    uint32_t dpInIdx = 0u;
    (void)ntasi_usb4_dp_dpin_index_from_port(Port->HostDpInPorts, Port->HostDpInCount, hostDpIn, &dpInIdx);
    uint16_t hostDpCap = 0u;
    NTSTATUS st = Usb4FindPortCap(Port, 0u, hostDpIn, NTASI_USB4_ADP_CAP_DP, &hostDpCap);
    if (!NT_SUCCESS(st)) {
        Port->DpTunnel.FailStage = 1u;
        Port->DpTunnel.LastError = (uint32_t)st;
        Port->DpTunnel.RetryCooldownTicks = 10u;
        return;
    }

    RtlZeroMemory(&Port->DpTunnel, sizeof(Port->DpTunnel));
    Port->DpTunnel.DpInIndex     = dpInIdx;
    Port->DpTunnel.HostDpInPort  = hostDpIn;
    Port->DpTunnel.HostDpCap     = hostDpCap;
    Port->DpTunnel.PeerDpOutPort = targetDpOut;
    Port->DpTunnel.PeerDpCap     = targetDpCap;
    Port->DpTunnel.PeerDepth     = targetDepth;
    Port->DpTunnel.PeerRoute     = targetRoute;
    Port->DpTunnel.D1DownLane    = targetD1DownLane;
    Port->DpTunnel.D2UpLane      = targetD2UpLane;

    /* 0. Ensure USB4 HiFi Bi-Directional TMU is active along the DP tunnel path
     * (USB4 Spec 7.5 & 10.2: DP OUT discards video packets if Router TMU is off/unsynced). */
    Usb4EnableLinkTmuHiFiBi(Port, 0u, Port->HostLanePort, d1Route, Port->PeerUpLanePort);
    if (targetDepth == 2u) {
        Usb4EnableLinkTmuHiFiBi(Port, d1Route, targetD1DownLane, targetRoute, targetD2UpLane);
    }

    /* 1. Apple SSC offset (1500) on Peer DP OUT TMU capability word +6 */
    {
        uint16_t tmuCap = 0u;
        uint32_t tmuHdr = 0u, tmuW6 = 0u;
        if (NT_SUCCESS(Usb4FindPortCap(Port, targetRoute, targetDpOut, NTASI_USB4_ADP_CAP_TMU, &tmuCap)) &&
            NT_SUCCESS(Usb4CfgRead32(Port, targetRoute, NTASI_USB4_CFG_PORT, targetDpOut, tmuCap, &tmuHdr))) {
            uint32_t nextCap = tmuHdr & 0xFFu;
            if ((nextCap == 0u || nextCap > (uint32_t)tmuCap + 6u) &&
                NT_SUCCESS(Usb4CfgRead32(Port, targetRoute, NTASI_USB4_CFG_PORT, targetDpOut,
                                         (uint16_t)(tmuCap + 6u), &tmuW6))) {
                (void)Usb4CfgWrite32(Port, targetRoute, NTASI_USB4_CFG_PORT, targetDpOut,
                                     (uint16_t)(tmuCap + 6u),
                                     (tmuW6 & 0xFFFF0000u) | NTASI_USB4_DP_APPLE_SSC_OFFSET);
            }
        }
    }

    /* 2. USB4 CM Handshake (UF | CMHS) on Peer DP OUT */
    if ((Port->HostUsb4Version >> 5) >= 1u && (Port->PeerUsb4Version >> 5) >= 1u) {
        uint32_t sc = 0u;
        st = Usb4CfgRead32(Port, targetRoute, NTASI_USB4_CFG_PORT, targetDpOut,
                           (uint16_t)(targetDpCap + NTASI_USB4_DP_STATUS_CTRL), &sc);
        if (NT_SUCCESS(st)) {
            st = Usb4CfgWrite32(Port, targetRoute, NTASI_USB4_CFG_PORT, targetDpOut,
                                (uint16_t)(targetDpCap + NTASI_USB4_DP_STATUS_CTRL),
                                sc | NTASI_USB4_DP_STATUS_CTRL_UF | NTASI_USB4_DP_STATUS_CTRL_CMHS);
        }
        if (NT_SUCCESS(st)) {
            BOOLEAN hsDone = FALSE;
            for (int w = 0; w < 600; w++) {
                DelayUs(5000u);
                RtkitDrainMailbox(Port);
                if (NT_SUCCESS(Usb4CfgRead32(Port, targetRoute, NTASI_USB4_CFG_PORT, targetDpOut,
                                             (uint16_t)(targetDpCap + NTASI_USB4_DP_STATUS_CTRL), &sc)) &&
                    (sc & NTASI_USB4_DP_STATUS_CTRL_CMHS) == 0u) {
                    hsDone = TRUE;
                    break;
                }
            }
            if (!hsDone) {
                USB4_LOG(DPFLTR_WARNING_LEVEL, "port%u: DP CMHS timeout (sc=0x%08x)\n", Port->PortIndex, sc);
                Port->DpTunnel.FailStage = 2u;
                Port->DpTunnel.LastError = (uint32_t)STATUS_IO_TIMEOUT;
                Port->DpTunnel.RetryCooldownTicks = 10u;
                return;
            }
        }
    }

    /* 3. Capability exchange (Host LOCAL <-> Peer REMOTE, Peer LOCAL <-> Host REMOTE) */
    uint32_t hostCap = 0u, peerCap = 0u, commonCap = 0u;
    st = Usb4CfgRead32(Port, 0u, NTASI_USB4_CFG_PORT, hostDpIn,
                       (uint16_t)(hostDpCap + NTASI_USB4_DP_LOCAL_CAP), &hostCap);
    if (NT_SUCCESS(st)) {
        st = Usb4CfgRead32(Port, targetRoute, NTASI_USB4_CFG_PORT, targetDpOut,
                           (uint16_t)(targetDpCap + NTASI_USB4_DP_LOCAL_CAP), &peerCap);
    }
    if (!NT_SUCCESS(st)) {
        Port->DpTunnel.FailStage = 3u;
        Port->DpTunnel.LastError = (uint32_t)st;
        Port->DpTunnel.RetryCooldownTicks = 10u;
        return;
    }
    Port->DpTunnel.HostLocalCap = hostCap;
    Port->DpTunnel.PeerLocalCap = peerCap;
    (void)Usb4CfgWrite32(Port, targetRoute, NTASI_USB4_CFG_PORT, targetDpOut,
                         (uint16_t)(targetDpCap + NTASI_USB4_DP_REMOTE_CAP), hostCap);
    (void)Usb4CfgWrite32(Port, 0u, NTASI_USB4_CFG_PORT, hostDpIn,
                         (uint16_t)(hostDpCap + NTASI_USB4_DP_REMOTE_CAP), peerCap);
    (void)Usb4CfgRead32(Port, 0u, NTASI_USB4_CFG_PORT, hostDpIn,
                        (uint16_t)(hostDpCap + NTASI_USB4_DP_COMMON_CAP), &commonCap);
    Port->DpTunnel.CommonCap = commonCap;

    /* 4. Configure USB4 Bandwidth Allocation Mode & Non-Reduced Rate/Lanes if supported by Host DP IN */
    if ((hostCap & NTASI_USB4_DP_CAP_BW_MODE) != 0u) {
        uint32_t inCs2 = 0u, inSt = 0u;
        uint32_t initCap = (commonCap != 0u) ? commonCap : (hostCap & peerCap);
        if (NT_SUCCESS(Usb4CfgRead32(Port, 0u, NTASI_USB4_CFG_PORT, hostDpIn,
                                     (uint16_t)(hostDpCap + NTASI_USB4_ADP_DP_CS_2), &inCs2))) {
            uint32_t gran = ntasi_usb4_dp_bw_granularity_mbps(inCs2);
            uint32_t est = ntasi_usb4_dp_estimate_bw_units(Port->LinkSpeedGbps, gran);
            uint32_t nextCs2 = ntasi_usb4_dp_pack_bw_cs2(inCs2, 1u, 1u, (uint8_t)est);
            nextCs2 = ntasi_usb4_dp_pack_nrd_cs2(nextCs2, initCap);
            if (NT_SUCCESS(Usb4CfgWrite32(Port, 0u, NTASI_USB4_CFG_PORT, hostDpIn,
                                          (uint16_t)(hostDpCap + NTASI_USB4_ADP_DP_CS_2), nextCs2))) {
                Port->DpTunnel.BwAllocMode       = TRUE;
                Port->DpTunnel.BwGranularityMbps = gran;
                Port->DpTunnel.BwEstimatedUnits  = est;
                if (NT_SUCCESS(Usb4CfgRead32(Port, 0u, NTASI_USB4_CFG_PORT, hostDpIn,
                                             (uint16_t)(hostDpCap + NTASI_USB4_DP_STATUS), &inSt))) {
                    inSt = ntasi_usb4_dp_pack_alloc_bw_status(inSt, (uint8_t)est);
                    (void)Usb4CfgWrite32(Port, 0u, NTASI_USB4_CFG_PORT, hostDpIn,
                                         (uint16_t)(hostDpCap + NTASI_USB4_DP_STATUS), inSt);
                    Port->DpTunnel.BwAllocatedUnits = est;
                }
            }
        }
    }

    /* 5. Build and program Video (NFC) + AUX TX + AUX RX hop table entries */
    struct ntasi_usb4_dp_route_params rp;
    RtlZeroMemory(&rp, sizeof(rp));
    rp.tunnel_slot       = 0u;
    rp.depth             = targetDepth;
    rp.host_dpin_port    = hostDpIn;
    rp.host_lane_port    = Port->HostLanePort;
    rp.d1_route          = d1Route;
    rp.d1_up_lane_port   = Port->PeerUpLanePort;
    rp.d1_down_lane_port = targetD1DownLane;
    rp.d2_route          = targetRoute;
    rp.d2_up_lane_port   = targetD2UpLane;
    rp.peer_dpout_port   = targetDpOut;
    rp.aux_credits       = NTASI_USB4_DP_AUX_CREDITS;

    if (ntasi_usb4_dp_hop_plan_build(&rp, &Port->DpTunnel.Plan) != NTASI_USB4_DP_OK) {
        Port->DpTunnel.FailStage = 5u;
        Port->DpTunnel.LastError = (uint32_t)STATUS_INVALID_PARAMETER;
        Port->DpTunnel.RetryCooldownTicks = 10u;
        return;
    }

    for (uint32_t i = 0u; i < Port->DpTunnel.Plan.hop_count; i++) {
        const struct ntasi_usb4_dp_hop_spec *h = &Port->DpTunnel.Plan.hops[i];
        if (h->needs_nfc_credits != 0u) {
            uint32_t cs4 = 0u;
            uint32_t nfcAdd = 0u;
            st = Usb4CfgRead32(Port, h->route, NTASI_USB4_CFG_PORT, h->in_port, ADP_CS_4, &cs4);
            if (!NT_SUCCESS(st)) {
                Port->DpTunnel.FailStage = 51u;
                Port->DpTunnel.LastError = (uint32_t)st;
                Usb4DpTunnelTeardown(Port, TRUE);
                Port->DpTunnel.RetryCooldownTicks = 10u;
                return;
            }
            if (h->is_apple_host_dpin != 0u) {
                nfcAdd = NTASI_USB4_DP_APPLE_HOST_NFC_CREDITS;
            } else if (ntasi_usb4_dp_compute_lane_nfc_credits(cs4, 0u, &nfcAdd) != NTASI_USB4_DP_OK) {
                Port->DpTunnel.FailStage = 52u;
                Port->DpTunnel.LastError = (uint32_t)STATUS_INSUFFICIENT_RESOURCES;
                Usb4DpTunnelTeardown(Port, TRUE);
                Port->DpTunnel.RetryCooldownTicks = 10u;
                return;
            }
            st = Usb4CfgWrite32(Port, h->route, NTASI_USB4_CFG_PORT, h->in_port, ADP_CS_4,
                                ntasi_usb4_dp_apply_nfc_delta(cs4, (int32_t)nfcAdd));
            if (!NT_SUCCESS(st)) {
                Port->DpTunnel.FailStage = 53u;
                Port->DpTunnel.LastError = (uint32_t)st;
                Usb4DpTunnelTeardown(Port, TRUE);
                Port->DpTunnel.RetryCooldownTicks = 10u;
                return;
            }
            Port->DpTunnel.AllocatedNfcCredits[i] = nfcAdd;
        }
        st = WriteHopEntryEx(Port, h->route, h->in_port, h->in_hop,
                             h->out_port, h->out_hop, h->initial_credits, h->priority,
                             h->ingress_fc != 0u, h->egress_fc != 0u, FALSE, TRUE);
        if (!NT_SUCCESS(st)) {
            Port->DpTunnel.FailStage = 54u;
            Port->DpTunnel.LastError = (uint32_t)st;
            Usb4DpTunnelTeardown(Port, TRUE);
            Port->DpTunnel.RetryCooldownTicks = 10u;
            return;
        }
    }

    /* 6. Program Video (9) and AUX TX/RX (8/8) HopIDs on Host DP IN and Peer DP OUT */
    uint32_t hCs0 = 0u, hCs1 = 0u, pCs0 = 0u, pCs1 = 0u;
    st = Usb4CfgRead32(Port, 0u, NTASI_USB4_CFG_PORT, hostDpIn, hostDpCap, &hCs0);
    if (NT_SUCCESS(st)) st = Usb4CfgRead32(Port, 0u, NTASI_USB4_CFG_PORT, hostDpIn, (uint16_t)(hostDpCap + 1u), &hCs1);
    if (NT_SUCCESS(st)) st = Usb4CfgRead32(Port, targetRoute, NTASI_USB4_CFG_PORT, targetDpOut, targetDpCap, &pCs0);
    if (NT_SUCCESS(st)) st = Usb4CfgRead32(Port, targetRoute, NTASI_USB4_CFG_PORT, targetDpOut, (uint16_t)(targetDpCap + 1u), &pCs1);
    if (!NT_SUCCESS(st)) {
        Port->DpTunnel.FailStage = 6u;
        Port->DpTunnel.LastError = (uint32_t)st;
        Usb4DpTunnelTeardown(Port, TRUE);
        Port->DpTunnel.RetryCooldownTicks = 10u;
        return;
    }

    hCs0 = ntasi_usb4_dp_pack_cs0_hop(hCs0 & ~(NTASI_USB4_ADP_DP_CS_0_AE | NTASI_USB4_ADP_DP_CS_0_VE),
                                      NTASI_USB4_DP_ADP_VIDEO_HOP_ID);
    hCs1 = ntasi_usb4_dp_pack_cs1_hops(hCs1, NTASI_USB4_DP_ADP_AUX_HOP_ID, NTASI_USB4_DP_ADP_AUX_HOP_ID);
    pCs0 = ntasi_usb4_dp_pack_cs0_hop(pCs0 & ~(NTASI_USB4_ADP_DP_CS_0_AE | NTASI_USB4_ADP_DP_CS_0_VE),
                                      NTASI_USB4_DP_ADP_VIDEO_HOP_ID);
    pCs1 = ntasi_usb4_dp_pack_cs1_hops(pCs1, NTASI_USB4_DP_ADP_AUX_HOP_ID, NTASI_USB4_DP_ADP_AUX_HOP_ID);
    (void)Usb4CfgWrite32(Port, 0u, NTASI_USB4_CFG_PORT, hostDpIn, hostDpCap, hCs0);
    (void)Usb4CfgWrite32(Port, 0u, NTASI_USB4_CFG_PORT, hostDpIn, (uint16_t)(hostDpCap + 1u), hCs1);
    (void)Usb4CfgWrite32(Port, targetRoute, NTASI_USB4_CFG_PORT, targetDpOut, targetDpCap, pCs0);
    (void)Usb4CfgWrite32(Port, targetRoute, NTASI_USB4_CFG_PORT, targetDpOut, (uint16_t)(targetDpCap + 1u), pCs1);

    /* 7. Prevent Peer DP OUT from starting autonomous link training behind DCP */
    {
        uint32_t pCs3 = 0u;
        if (NT_SUCCESS(Usb4CfgRead32(Port, targetRoute, NTASI_USB4_CFG_PORT, targetDpOut,
                                     (uint16_t)(targetDpCap + NTASI_USB4_ADP_DP_CS_3), &pCs3))) {
            (void)Usb4CfgWrite32(Port, targetRoute, NTASI_USB4_CFG_PORT, targetDpOut,
                                 (uint16_t)(targetDpCap + NTASI_USB4_ADP_DP_CS_3),
                                 pCs3 | NTASI_USB4_ADP_DP_CS_3_NO_AUTO_LT);
        }
    }

    /* 8. Enable AUX + Video on Host DP IN first, then Peer DP OUT */
    st = Usb4CfgWrite32(Port, 0u, NTASI_USB4_CFG_PORT, hostDpIn, hostDpCap,
                        hCs0 | NTASI_USB4_ADP_DP_CS_0_AE | NTASI_USB4_ADP_DP_CS_0_VE);
    if (NT_SUCCESS(st)) {
        st = Usb4CfgWrite32(Port, targetRoute, NTASI_USB4_CFG_PORT, targetDpOut, targetDpCap,
                            pCs0 | NTASI_USB4_ADP_DP_CS_0_AE | NTASI_USB4_ADP_DP_CS_0_VE);
    }
    if (!NT_SUCCESS(st)) {
        Port->DpTunnel.FailStage = 8u;
        Port->DpTunnel.LastError = (uint32_t)st;
        Usb4DpTunnelTeardown(Port, TRUE);
        Port->DpTunnel.RetryCooldownTicks = 10u;
        return;
    }

    /* 9. Apple Host DP IN HPD propagation pulse (10 ms) & wait for Host DP IN HPD */
    {
        uint32_t hCs3 = 0u, hCs2 = 0u;
        if (NT_SUCCESS(Usb4CfgRead32(Port, 0u, NTASI_USB4_CFG_PORT, hostDpIn,
                                     (uint16_t)(hostDpCap + NTASI_USB4_ADP_DP_CS_3), &hCs3))) {
            hCs3 = (hCs3 & ~NTASI_USB4_ADP_DP_CS_3_HPDC) | NTASI_USB4_ADP_DP_CS_3_HPD_PROPAGATE;
            (void)Usb4CfgWrite32(Port, 0u, NTASI_USB4_CFG_PORT, hostDpIn,
                                 (uint16_t)(hostDpCap + NTASI_USB4_ADP_DP_CS_3), hCs3);
            DelayUs(10000u);
            hCs3 &= ~NTASI_USB4_ADP_DP_CS_3_HPD_PROPAGATE;
            (void)Usb4CfgWrite32(Port, 0u, NTASI_USB4_CFG_PORT, hostDpIn,
                                 (uint16_t)(hostDpCap + NTASI_USB4_ADP_DP_CS_3), hCs3);
        }
        BOOLEAN hpdSeen = FALSE;
        for (int w = 0; w < 200; w++) {
            DelayUs(10000u);
            RtkitDrainMailbox(Port);
            Usb4DpServiceBwRequests(Port);
            if (NT_SUCCESS(Usb4CfgRead32(Port, 0u, NTASI_USB4_CFG_PORT, hostDpIn,
                                         (uint16_t)(hostDpCap + NTASI_USB4_ADP_DP_CS_2), &hCs2)) &&
                (hCs2 & NTASI_USB4_ADP_DP_CS_2_HPD) != 0u) {
                hpdSeen = TRUE;
                break;
            }
        }
        /* Brief DPRX_DONE wait (keep tunnel even if firmware defers DPRX read until DCP activates) */
        for (int w = 0; w < 20; w++) {
            if (NT_SUCCESS(Usb4CfgRead32(Port, 0u, NTASI_USB4_CFG_PORT, hostDpIn,
                                         (uint16_t)(hostDpCap + NTASI_USB4_DP_COMMON_CAP), &commonCap))) {
                Port->DpTunnel.CommonCap = commonCap;
                if ((commonCap & NTASI_USB4_DP_CAP_DPRX_DONE) != 0u) {
                    break;
                }
            }
            DelayUs(25000u);
            RtkitDrainMailbox(Port);
            Usb4DpServiceBwRequests(Port);
        }
        if (!hpdSeen) {
            USB4_LOG(DPFLTR_WARNING_LEVEL,
                     "port%u: Host DP IN %u HPD not seen after propagate pulse (cs2=0x%08x)\n",
                     Port->PortIndex, hostDpIn, hCs2);
        }
    }

    uint32_t effCap = (Port->DpTunnel.CommonCap != 0u) ? Port->DpTunnel.CommonCap : (hostCap & peerCap);
    uint32_t maxRate = 8100u, maxLanes = 4u;
    ntasi_usb4_dp_decode_caps(effCap, &maxRate, &maxLanes);
    Port->DpTunnel.MaxLinkRateMbps = maxRate;
    Port->DpTunnel.MaxLanes        = maxLanes;

    if (Port->DpTunnel.BwAllocMode) {
        uint32_t curCs2 = 0u;
        if (NT_SUCCESS(Usb4CfgRead32(Port, 0u, NTASI_USB4_CFG_PORT, hostDpIn,
                                     (uint16_t)(hostDpCap + NTASI_USB4_ADP_DP_CS_2), &curCs2))) {
            uint32_t updCs2 = ntasi_usb4_dp_pack_nrd_cs2(curCs2, effCap);
            if (updCs2 != curCs2) {
                (void)Usb4CfgWrite32(Port, 0u, NTASI_USB4_CFG_PORT, hostDpIn,
                                     (uint16_t)(hostDpCap + NTASI_USB4_ADP_DP_CS_2), updCs2);
            }
        }
    }

    /* 10. Prepare atc{p}-dpin{k} IRQs while KEEPING DPTX_INACTIVE=1 (DCP activates later!) */
    if (dpInIdx < NTASI_APPLE_DPIN_MAX_INSTANCES && Port->DpInRegs[dpInIdx] != NULL &&
        Port->Powered && Port->CioResetDone) {
        volatile uint8_t *dpin = Port->DpInRegs[dpInIdx];
        uint32_t ctrl = RegRead32(dpin, NTASI_APPLE_DPIN_REG_CTRL);
        if ((ctrl & NTASI_APPLE_DPIN_CTRL_INACTIVE) == 0u) {
            RegWrite32(dpin, NTASI_APPLE_DPIN_REG_CTRL, ctrl | NTASI_APPLE_DPIN_CTRL_INACTIVE);
        }
        uint32_t irqSt = RegRead32(dpin, NTASI_APPLE_DPIN_REG_IRQ_STATUS);
        if (irqSt != 0u) {
            RegWrite32(dpin, NTASI_APPLE_DPIN_REG_IRQ_STATUS, irqSt);
        }
        RegWrite32(dpin, NTASI_APPLE_DPIN_REG_IRQ_ENABLE,
                   NTASI_APPLE_DPIN_IRQ_HPD_CHANGE | NTASI_APPLE_DPIN_IRQ_SINK_IRQ);
    }

    for (int s = 0; s < 10; s++) {
        DelayUs(10000u);
        RtkitDrainMailbox(Port);
        Usb4DpServiceBwRequests(Port);
    }

    Port->DpTunnel.Active = TRUE;
    Port->State = APPLE_USB4_STATE_TUNNELS_UP;

    /* 11. Notify AppleTypeC so AppleDisplayExt sees the tunneled DP sink */
    if (NT_SUCCESS(NotifyTypecDpTunnel(Port->PortIndex, TRUE, dpInIdx, maxRate, maxLanes, TRUE))) {
        Port->DpTunnel.NotifiedTypeC = TRUE;
    }

    USB4_LOG(DPFLTR_INFO_LEVEL,
             "port%u: DP tunnel ACTIVE (dpin%u adp=%u -> route=0x%llx adp=%u depth=%u max=%uMbpsx%u bw=%u common=0x%08x notified=%u)\n",
             Port->PortIndex, dpInIdx, hostDpIn, (unsigned long long)targetRoute,
             targetDpOut, targetDepth, maxRate, maxLanes,
             Port->DpTunnel.BwAllocMode ? 1u : 0u, Port->DpTunnel.CommonCap,
             Port->DpTunnel.NotifiedTypeC ? 1u : 0u);
}

static void Usb4ProbeLinkAndTunnels(PAPPLE_USB4_DEVICE_CONTEXT Ctx, PAPPLE_USB4_PORT_STATE Port)
{
    if (!Port->NhiActive || Port->HostLanePort == 0 || Port->HostLaneCap == 0) {
        return;
    }

    uint32_t cs0 = 0, cs1 = 0;
    if (!NT_SUCCESS(Usb4CfgRead32(Port, 0, NTASI_USB4_CFG_PORT, Port->HostLanePort,
                                  (uint16_t)(Port->HostLaneCap + LANE_ADP_CS_0), &cs0)) ||
        !NT_SUCCESS(Usb4CfgRead32(Port, 0, NTASI_USB4_CFG_PORT, Port->HostLanePort,
                                  (uint16_t)(Port->HostLaneCap + LANE_ADP_CS_1), &cs1))) {
        return;
    }
    Port->LaneCs0 = cs0;
    DecodeLaneStatus(Port, cs1);
    if (!Port->LinkUp) {
        if (Port->DpTunnel.Active || Port->DpTunnel.NotifiedTypeC) {
            Usb4DpTunnelTeardown(Port, FALSE);
        }
        /* When a dock is powered off while its USB-C cable remains plugged in,
         * USB4 CL0 drops before AppleTypeC exits Mode 4. Fence T6050 apciec
         * BAR64/BAR32 to EL2 UR guard and trigger surprise removal immediately. */
        if (Ctx->ChipId == 0x6050u &&
            (Port->PcieTunnelActive != 0u || Port->PcieLinkUp != 0u ||
             Port->PcieEnum.EndpointCount > 0u || Port->LastRescannedBdfCount > 0u)) {
            if (Port->ApciecPort0 != NULL && Port->ApciecPort0Len >= 0x1090u &&
                Port->Powered && Port->CioResetDone &&
                (RegRead32(Port->ApciecPort0, APCIEC_PORT_STATUS) & APCIEC_PORT_STATUS_READY) != 0u) {
                RegWrite32(Port->ApciecPort0, APCIEC_PORT_LTSSMCTL,
                           RegRead32(Port->ApciecPort0, APCIEC_PORT_LTSSMCTL) & ~APCIEC_PORT_LTSSMCTL_START);
                (void)PollReg32(Port->ApciecPort0, APCIEC_PORT_LINKSTS, APCIEC_PORT_LINKSTS_UP, 0u, 20000u);
            }
            if (Port->ApciecEcam != NULL && Port->ApciecEcamLen >= 0x100004u) {
                (void)RegRead32(Port->ApciecEcam, 0x100000u);
            }
            RtlZeroMemory(&Port->PcieEnum, sizeof(Port->PcieEnum));
            Port->LastRescannedBdfCount = 0u;
            Port->PcieLinkUp = 0;
            Port->PcieTunnelActive = 0;
            Port->Usb3TunnelActive = 0;
            if (!Ctx->Stopping) {
                AcioRescanHostPciBridge(Ctx, Port);
            }
        }
        if (Port->PeerIsXDomain || Port->TbIpState != APPLE_USB4_TBIP_OFF ||
            InterlockedCompareExchange(&Port->Ring1Active, 0, 0) != 0) {
            AcioNhiDataStop(Port, TRUE);
            Port->PendingXDomainTlw = 0;
            Port->PendingXDomainTls = 0;
            Port->XDomainProbeSent = FALSE;
            Port->XDomainPropsChangedSent = FALSE;
            Port->XDomainPeerPropsQueried = FALSE;
            Port->XDomainPeerPropsOffset = 0;
            Port->XDomainPeerPropsLen = 0;
            Port->XDomainPropsRetries = 0;
            Port->XDomainPropGen = 1u;
            Port->PeerHasNetwork = FALSE;
            Port->PeerPrtcstns = 0;
            Port->TbIpState = APPLE_USB4_TBIP_OFF;
            Port->TbIpLoginSent = FALSE;
            Port->TbIpLoginReceived = FALSE;
            Port->LastTbIpLoginUs = 0;
            Port->TbIpHalfOpenSinceUs = 0;
            Port->LastXdpPropsReqUs = 0;
            Port->RemoteTxHop = 0;
            Port->UseE2e = FALSE;
            RtlZeroMemory(Port->PeerUuid, sizeof(Port->PeerUuid));
        }
        Port->PeerPresent = 0;
        Port->PeerIsXDomain = 0;
        Port->PeerEnumerated = FALSE;
        Port->PeerDpOutCount = 0u;
        Port->BondAttempted = FALSE;
        Port->D1LanesUnlocked = FALSE;
        Port->D2Count = 0u;
        return;
    }
    if (Port->State < APPLE_USB4_STATE_LINK_UP) {
        Port->State = APPLE_USB4_STATE_LINK_UP;
    }

    /* Apply deferred XDomain LINK_STATE_CHANGE target width/speed for dual-lane bonding (40 Gbps) */
    if (Port->PendingXDomainTlw != 0) {
        uint32_t newCs1 = (cs1 & ~LANE_CS1_TARGET_WIDTH_MASK) |
                          (((uint32_t)Port->PendingXDomainTlw << 4) & LANE_CS1_TARGET_WIDTH_MASK);
        if (Port->PendingXDomainTls != 0) {
            newCs1 = (newCs1 & ~0xFu) | (Port->PendingXDomainTls & 0xFu);
        }
        if (NT_SUCCESS(Usb4CfgWrite32(Port, 0, NTASI_USB4_CFG_PORT, Port->HostLanePort,
                                      (uint16_t)(Port->HostLaneCap + LANE_ADP_CS_1), newCs1))) {
            Port->LaneCs1 = newCs1;
            Port->PendingXDomainTlw = 0;
            Port->PendingXDomainTls = 0;
            USB4_LOG(DPFLTR_INFO_LEVEL, "port%u: applied XDomain target width/speed CS1=0x%08x\n",
                     Port->PortIndex, newCs1);
        }
    }

    if (Port->PeerIsXDomain) {
        Port->State = APPLE_USB4_STATE_XDOMAIN;
        if (!Port->XDomainProbeSent) {
            Port->XDomainProbeSent = TRUE;
            Usb4SendXDomainUuidReq(Port);
        }
        Usb4ServiceTbIp(Port);
        return;
    }

    /* Probe & enumerate downstream router once per link-up; avoid re-running
     * router_configure + 63-adapter scans on every 200 ms poll tick. */
    uint64_t peerRoute = (uint64_t)Port->HostLanePort;
    BOOLEAN needUsb3Tunnel = (!Port->ProxyUsb4Only && Port->HostUsb3Port != 0 &&
                              Port->PeerUsb3UpPort != 0 && !Port->Usb3TunnelActive);
    BOOLEAN needPcieTunnel = (Port->HostPciePort != 0 && Port->PeerPcieUpPort != 0 &&
                              !Port->PcieTunnelActive);
    BOOLEAN needD2Probe = (Port->PeerEnumerated && !Port->PeerIsXDomain &&
                           Port->PcieTunnelActive && !Port->D1LanesUnlocked);
    if (Port->PeerEnumerated && !needUsb3Tunnel && !needPcieTunnel && !needD2Probe) {
        Usb4DpTunnelProbeAndService(Port);
        return;
    }

    if (!Port->PeerEnumerated) {
        uint32_t peerCs[7];
        uint8_t peerUpPort = 0;
        RtlZeroMemory(peerCs, sizeof(peerCs));
        NTSTATUS st = Usb4CfgReadEx(Port, peerRoute, NTASI_USB4_CFG_SWITCH, 0, 0, 7u, peerCs, &peerUpPort);
        if (!NT_SUCCESS(st)) {
            if (Port->PeerVendorId != 0) {
                /* Already identified as a downstream router (e.g. transient retrain timeout). */
                return;
            }
            /* Link is up at CL0, but downstream did not answer router config reads -> XDomain peer (another host) */
            Port->PeerPresent = 1u;
            Port->PeerIsXDomain = 1u;
            Port->State = APPLE_USB4_STATE_XDOMAIN;
            if (!Port->XDomainProbeSent) {
                Port->XDomainProbeSent = TRUE;
                Usb4SendXDomainUuidReq(Port);
            }
            Usb4ServiceTbIp(Port);
            USB4_LOG(DPFLTR_INFO_LEVEL, "port%u: USB4 CL0 link UP (%u Gbps, x%u) -> XDomain peer!\n",
                     Port->PortIndex, Port->LinkSpeedGbps, Port->LinkWidth);
            return;
        }

        Port->PeerPresent = 1u;
        Port->PeerIsXDomain = 0u;
        Port->PeerVendorId = (uint16_t)(peerCs[0] & 0xFFFFu);
        Port->PeerDeviceId = (uint16_t)(peerCs[0] >> 16);
        Port->PeerUpLanePort = (peerUpPort != 0) ? peerUpPort : (uint8_t)((peerCs[1] >> 8) & 0x3Fu);
        Port->PeerMaxPort = (uint8_t)((peerCs[1] >> 14) & 0x3Fu);
        Port->PeerUsb4Version = (uint8_t)((peerCs[4] >> 24) & 0xFFu);
        BOOLEAN peerIsUsb4 = ((Port->PeerUsb4Version >> 5) >= 1u);
        (void)Usb4CfgRead(Port, peerRoute, NTASI_USB4_CFG_SWITCH, 0, 7u, 4u, Port->PeerUuid);

        /* Enumerate downstream router (ROUTER_CS_1..CS_4: up_port, route, depth=1, enabled=1, cmuv/delay) */
        uint32_t peerEnum[4];
        peerEnum[0] = (peerCs[1] & ~((0x3Fu << 8) | (0x7u << 20))) |
                      (((uint32_t)Port->PeerUpLanePort & 0x3Fu) << 8) | (1u << 20);
        peerEnum[1] = (uint32_t)(peerRoute & 0xFFFFFFFFULL);
        peerEnum[2] = (uint32_t)((peerRoute >> 32) & 0x7FFFFFFFULL) | 0x80000000u;
        if (peerIsUsb4) {
            uint32_t peerCmuv = ((Port->PeerUsb4Version >> 5) >= 2u) ? 0x20u : 0x10u;
            peerEnum[3] = (peerCs[4] & 0xFFFF0000u) | (peerCmuv << 8) | 0xFFu;
        } else {
            /* TBT3 (e.g. Titan Ridge v0x10): preserve upper bytes and set plug delay. */
            peerEnum[3] = (peerCs[4] & 0xFFFFFF00u) | 0xFFu;
        }
        (void)Usb4CfgWrite(Port, peerRoute, NTASI_USB4_CFG_SWITCH, 0, 1u, 4u, peerEnum);

        USB4_LOG(DPFLTR_INFO_LEVEL,
                 "port%u: downstream %s router %04x:%04x v0x%02x maxPort=%u upPort=%u (%u Gbps x%u)\n",
                 Port->PortIndex, peerIsUsb4 ? "USB4" : "TBT3",
                 Port->PeerVendorId, Port->PeerDeviceId, Port->PeerUsb4Version,
                 Port->PeerMaxPort, Port->PeerUpLanePort, Port->LinkSpeedGbps, Port->LinkWidth);

        /* Attempt dual-lane bonding (20G -> 40G) once on USB4 peers if supported and currently single-lane */
        if (peerIsUsb4 && !Port->BondAttempted && !Port->LinkBonded && ((cs0 >> 20) & 0x3Fu) >= 2u) {
            Port->BondAttempted = TRUE;
            uint16_t peerLaneCap = 0;
            if (NT_SUCCESS(Usb4FindPortCap(Port, peerRoute, Port->PeerUpLanePort, ADP_CAP_LANE, &peerLaneCap))) {
                uint32_t peerLcs1 = 0;
                if (NT_SUCCESS(Usb4CfgRead32(Port, peerRoute, NTASI_USB4_CFG_PORT, Port->PeerUpLanePort,
                                             (uint16_t)(peerLaneCap + LANE_ADP_CS_1), &peerLcs1))) {
                    peerLcs1 = (peerLcs1 & ~LANE_CS1_TARGET_WIDTH_MASK) | LANE_CS1_TARGET_WIDTH_DUAL;
                    (void)Usb4CfgWrite32(Port, peerRoute, NTASI_USB4_CFG_PORT, Port->PeerUpLanePort,
                                         (uint16_t)(peerLaneCap + LANE_ADP_CS_1), peerLcs1);
                    uint32_t hostLcs1 = (cs1 & ~LANE_CS1_TARGET_WIDTH_MASK) | LANE_CS1_TARGET_WIDTH_DUAL | LANE_CS1_LB;
                    (void)Usb4CfgWrite32(Port, 0, NTASI_USB4_CFG_PORT, Port->HostLanePort,
                                         (uint16_t)(Port->HostLaneCap + LANE_ADP_CS_1), hostLcs1);
                    for (int w = 0; w < 40; w++) {
                        DelayUs(5000);
                        if (NT_SUCCESS(Usb4CfgRead32(Port, 0, NTASI_USB4_CFG_PORT, Port->HostLanePort,
                                                     (uint16_t)(Port->HostLaneCap + LANE_ADP_CS_1), &cs1))) {
                            DecodeLaneStatus(Port, cs1);
                            if (Port->LinkBonded) {
                                USB4_LOG(DPFLTR_INFO_LEVEL, "port%u: dual-lane bonding succeeded -> %u Gbps!\n",
                                         Port->PortIndex, Port->LinkSpeedGbps);
                                break;
                            }
                        }
                    }
                }
            }
        }

        /* Configure downstream router (CM_UV / CV / RR are USB4 v1.0+ only) */
        if (peerIsUsb4) {
            struct ntasi_usb4_router_ops rops;
            rops.read32 = RouterCoreRead32;
            rops.write32 = RouterCoreWrite32;
            rops.poll32 = RouterCorePoll32;
            int rcfg = ntasi_usb4_router_configure(&rops, Port, peerRoute, 1);
            uint32_t pCs5 = 0u, pCs6 = 0u;
            (void)Usb4CfgRead32(Port, peerRoute, NTASI_USB4_CFG_SWITCH, 0, 5u, &pCs5);
            (void)Usb4CfgRead32(Port, peerRoute, NTASI_USB4_CFG_SWITCH, 0, 6u, &pCs6);
            USB4_LOG(DPFLTR_INFO_LEVEL,
                     "port%u: peer router_configure rc=%d cs5=0x%08x cs6=0x%08x\n",
                     Port->PortIndex, rcfg, pCs5, pCs6);
            Usb4EnableLinkTmuHiFiBi(Port, 0u, Port->HostLanePort, peerRoute, Port->PeerUpLanePort);
        }

        /* Scan downstream router adapters for USB3 Upstream, PCIe Upstream, and DP OUT */
        if (Port->PeerUsb3UpPort == 0 && Port->PeerPcieUpPort == 0) {
            Port->PeerDpOutCount = 0u;
            for (uint8_t ap = 1; ap <= Port->PeerMaxPort && ap < 64u; ap++) {
                uint32_t adpType = 0;
                NTSTATUS adpSt = Usb4CfgRead32(Port, peerRoute, NTASI_USB4_CFG_PORT, ap, ADP_CS_2, &adpType);
                if (!NT_SUCCESS(adpSt)) {
                    if (adpSt == STATUS_IO_TIMEOUT || adpSt == STATUS_DEVICE_NOT_READY) {
                        Port->PeerUsb3UpPort = 0;
                        Port->PeerPcieUpPort = 0;
                        Port->PeerDpOutCount = 0u;
                        return; /* Link dropped mid-scan; do not stall on remaining adapters */
                    }
                    continue;
                }
                adpType &= 0xFFFFFFu;
                if (adpType == TB_TYPE_USB3_UP && Port->PeerUsb3UpPort == 0) {
                    Port->PeerUsb3UpPort = ap;
                } else if (adpType == TB_TYPE_PCIE_UP && Port->PeerPcieUpPort == 0) {
                    Port->PeerPcieUpPort = ap;
                } else if (adpType == NTASI_USB4_TYPE_DP_OUT &&
                           Port->PeerDpOutCount < ARRAYSIZE(Port->PeerDpOutPorts)) {
                    Port->PeerDpOutPorts[Port->PeerDpOutCount++] = ap;
                }
            }
        }
        Port->PeerEnumerated = TRUE;
    }

    /* Establish USB3 Tunnel (Hop 8) if both host & downstream USB3 adapters exist.
     * Match USB4 spec / tb_usb3_init_path: EgressFc on source hops only, SharedBuf=FALSE,
     * 32/16 credits on lane adapters, 7 credits on USB3 protocol adapters.
     * On proxy-shared USB4-only ports, Aura owns usb-drd/PIPEHANDLER -> skip USB3 tunnel! */
    if (!Port->ProxyUsb4Only && Port->HostUsb3Port != 0 && Port->PeerUsb3UpPort != 0 && !Port->Usb3TunnelActive) {
        uint8_t uLaneWant = Port->LinkBonded ? 32u : 16u;
        uint8_t cHostUsb3 = Usb4SafeHopCredits(Port, 0, Port->HostUsb3Port, 7u, FALSE);
        uint8_t cPeerLane = Usb4SafeHopCredits(Port, peerRoute, Port->PeerUpLanePort, uLaneWant, TRUE);
        uint8_t cPeerUsb3 = Usb4SafeHopCredits(Port, peerRoute, Port->PeerUsb3UpPort, 7u, FALSE);
        uint8_t cHostLane = Usb4SafeHopCredits(Port, 0, Port->HostLanePort, uLaneWant, TRUE);
        NTSTATUS s1 = WriteHopEntryEx(Port, 0, Port->HostUsb3Port, 8u, Port->HostLanePort, 8u,
                                      cHostUsb3, 3u, TRUE, TRUE, FALSE, TRUE);
        NTSTATUS s2 = WriteHopEntryEx(Port, peerRoute, Port->PeerUpLanePort, 8u, Port->PeerUsb3UpPort, 8u,
                                      cPeerLane, 3u, TRUE, FALSE, FALSE, TRUE);
        NTSTATUS s3 = WriteHopEntryEx(Port, peerRoute, Port->PeerUsb3UpPort, 8u, Port->PeerUpLanePort, 8u,
                                      cPeerUsb3, 3u, TRUE, TRUE, FALSE, TRUE);
        NTSTATUS s4 = WriteHopEntryEx(Port, 0, Port->HostLanePort, 8u, Port->HostUsb3Port, 8u,
                                      cHostLane, 3u, TRUE, FALSE, FALSE, TRUE);
        if (NT_SUCCESS(s1) && NT_SUCCESS(s2) && NT_SUCCESS(s3) && NT_SUCCESS(s4)) {
            NTSTATUS e1 = EnableProtocolAdapter(Port, 0, Port->HostUsb3Port, ADP_CAP_USB3, TRUE);
            NTSTATUS e2 = EnableProtocolAdapter(Port, peerRoute, Port->PeerUsb3UpPort, ADP_CAP_USB3, TRUE);
            if (NT_SUCCESS(e1) && NT_SUCCESS(e2)) {
                Port->Usb3TunnelActive = 1u;
                Port->State = APPLE_USB4_STATE_TUNNELS_UP;
                /* Notify AppleTypeC to switch PIPEHANDLER MUX_CTRL -> 0x21 (routed USB4) */
                if (NT_SUCCESS(SetTypecPipeTarget(Port->PortIndex, APPLE_TYPEC_PIPE_USB4))) {
                    Port->PipeRoutedUsb4 = 1u;
                }
                USB4_LOG(DPFLTR_INFO_LEVEL,
                         "port%u: USB3 tunnel ACTIVE (host adp=%u <-> peer adp=%u, cr=%u/%u/%u/%u, pipe_usb4=%u)\n",
                         Port->PortIndex, Port->HostUsb3Port, Port->PeerUsb3UpPort,
                         cHostUsb3, cPeerLane, cPeerUsb3, cHostLane, Port->PipeRoutedUsb4);
            }
        }
    }

    /* Establish PCIe Tunnel (Hop 9) if both host & downstream PCIe adapters exist */
    if (Port->HostPciePort != 0 && Port->PeerPcieUpPort != 0 && !Port->PcieTunnelActive) {
        if (NT_SUCCESS(Usb4ConfigurePcieTunnel(Port, TRUE, TRUE, NULL))) {
            Port->PcieTunnelActive = 1u;
            Port->State = APPLE_USB4_STATE_TUNNELS_UP;
            if (Ctx->ChipId == 0x6050u) {
                (void)AcioT6050ApciecStartTunnelLink(Ctx, Port, NULL);
            }
            AcioPcieBringUp(Ctx, Port);
            USB4_LOG(DPFLTR_INFO_LEVEL,
                     "port%u: PCIe tunnel ACTIVE (host adp=%u <-> peer adp=%u, ecam=%08x/%08x, iommu=%u, egpu=%u)\n",
                     Port->PortIndex, Port->HostPciePort, Port->PeerPcieUpPort,
                     Port->PcieRootId, Port->PcieDownstreamId,
                     (unsigned)Port->DartApciecState.ActiveMode,
                     (unsigned)Port->PcieEnum.EgpuPresent);
        }
    }

    /* Unlock Depth-1 downstream lanes & enumerate/tunnel Depth-2 routers (e.g., TB4 NVMe behind TB5 dock) */
    if (Port->PeerEnumerated && !Port->PeerIsXDomain && Port->PcieTunnelActive && !Port->D1LanesUnlocked) {
        Usb4ProbeDepth2Routers(Ctx, Port);
    }

    /* Establish or service USB4 DisplayPort tunnel if a downstream DP OUT sink is attached */
    Usb4DpTunnelProbeAndService(Port);
}

/* -------------------------------------------------------------------------
 * Full ACIO Bring-Up & Teardown
 * ------------------------------------------------------------------------- */

static void AcioLstxSetMux(PAPPLE_USB4_DEVICE_CONTEXT Ctx, uint32_t PortIndex,
                           BOOLEAN ToRouter, BOOLEAN HoldHigh,
                           uint32_t *OutBefore, uint32_t *OutAfter)
{
    const APPLE_USB4_SOC_PROFILE *prof = Ctx->Profile;
    volatile uint8_t *gpio = Ctx->AopGpioBase;
    BOOLEAN mappedLocally = FALSE;
    if (!gpio) {
        if (prof->HasAopGpioInCrs || prof->FallbackAopGpioPa == 0ULL) {
            return;
        }
        PHYSICAL_ADDRESS pa;
        pa.QuadPart = (LONGLONG)prof->FallbackAopGpioPa;
        gpio = (volatile uint8_t *)MmMapIoSpaceEx(pa, prof->FallbackAopGpioSize, PAGE_READWRITE | PAGE_NOCACHE);
        if (!gpio) {
            return;
        }
        mappedLocally = TRUE;
    }
    uint32_t pin = prof->LstxPins[PortIndex < APPLE_USB4_MAX_PORTS ? PortIndex : 0u];
    uint32_t off = 4u * pin;
    uint32_t cur = RegRead32(gpio, off);
    if (OutBefore) *OutBefore = cur;
    uint32_t next;
    if (ToRouter) {
        /* Switch AOP LSTX pin to peripheral function 1 (matches pinctrl-apple-gpio.c:205) */
        next = (cur & ~(APPLE_GPIO_PERIPH_MASK | APPLE_GPIO_INPUT_ENABLE)) |
               APPLE_GPIO_PERIPH_FUNC1 | APPLE_GPIO_INPUT_ENABLE;
    } else {
        /* Hold LSTX as GPIO output while router is off (matches apple_cio_lstx_hold) */
        next = (cur & ~(APPLE_GPIO_PERIPH_MASK | APPLE_GPIO_MODE_MASK | APPLE_GPIO_DATA)) |
               APPLE_GPIO_MODE_OUT | (HoldHigh ? APPLE_GPIO_DATA : 0u);
    }
    RegWrite32(gpio, off, next);
    uint32_t rb = RegRead32(gpio, off);
    if (OutAfter) *OutAfter = rb;
    if (mappedLocally) {
        MmUnmapIoSpace((PVOID)gpio, prof->FallbackAopGpioSize);
    }
}

static void AcioStopPort(PAPPLE_USB4_DEVICE_CONTEXT Ctx, PAPPLE_USB4_PORT_STATE Port)
{
    if (Port->DpTunnel.Active || Port->DpTunnel.NotifiedTypeC) {
        Usb4DpTunnelTeardown(Port, FALSE);
    }
    BOOLEAN hadT6050Pcie = (Ctx->ChipId == 0x6050u &&
                            (Port->PcieTunnelActive != 0u ||
                             Port->PcieLinkUp != 0u ||
                             Port->PcieEnum.EndpointCount > 0u ||
                             Port->LastRescannedBdfCount > 0u ||
                             Port->DartApciecState.Active != 0u)) ? TRUE : FALSE;

    if (Port->PipeRoutedUsb4 && !Port->ProxyUsb4Only) {
        (void)SetTypecPipeTarget(Port->PortIndex, APPLE_TYPEC_PIPE_DUMMY);
        Port->PipeRoutedUsb4 = 0;
    }
    if (hadT6050Pcie) {
        /* Stop LTSSM while APPCLK and ATC_PCIE are still active, then read
         * downstream ECAM 01:00.0 so EL2 fences BAR64/BAR32 back to its UR
         * guard hook across all CPUs before APPCLK or PMGR_PS_OFF can wedge
         * any in-flight USBXHCI/stornvme BAR access. Queue a BusRelations
         * rescan so Windows pci.sys cleanly surprise-removes the children. */
        if (Port->ApciecPort0 != NULL && Port->ApciecPort0Len >= 0x1090u &&
            Port->Powered && Port->CioResetDone &&
            (RegRead32(Port->ApciecPort0, APCIEC_PORT_STATUS) & APCIEC_PORT_STATUS_READY) != 0u) {
            RegWrite32(Port->ApciecPort0, APCIEC_PORT_LTSSMCTL,
                       RegRead32(Port->ApciecPort0, APCIEC_PORT_LTSSMCTL) & ~APCIEC_PORT_LTSSMCTL_START);
            (void)PollReg32(Port->ApciecPort0, APCIEC_PORT_LINKSTS, APCIEC_PORT_LINKSTS_UP, 0u, 20000u);
        }
        if (Port->ApciecEcam != NULL && Port->ApciecEcamLen >= 0x100004u) {
            (void)RegRead32(Port->ApciecEcam, 0x100000u);
        }
        RtlZeroMemory(&Port->PcieEnum, sizeof(Port->PcieEnum));
        Port->LastRescannedBdfCount = 0u;
        Port->PcieLinkUp = 0;
        Port->PcieTunnelActive = 0;
        if (!Ctx->Stopping) {
            AcioRescanHostPciBridge(Ctx, Port);
        }
    }
    /* Quiesce T6050 tunneled PCIe-C while NHI is still alive so the tunnel reset handshake completes. */
    AcioT6050ApciecStopTunnel(Ctx, Port);
    {
        uint32_t ridOff = AcioApciecRid2SidOffset(Ctx);
        uint32_t ridSlots = AcioApciecRid2SidSlots(Ctx);
        if (Port->ApciecPort0 && Port->ApciecPort0Len >= ridOff + 4u * ridSlots &&
            Port->Powered && Port->CioResetDone) {
            static const APPLE_USB4_MMIO_OPS kPort0Ops = {
                KernelMmioRead32,
                KernelMmioWrite32,
            };
            USB4_MMIO_WINDOW_CTX port0Ctx = { Port->ApciecPort0, Port->ApciecPort0Len };
            apple_usb4_apciec_clear_rid2sid_at(&kPort0Ops, &port0Ctx,
                                               (uint32_t)Port->ApciecPort0Len,
                                               ridOff, ridSlots);
        }
    }
    if (Port->DartApciec && Port->DartApciecState.Active && Port->Powered && Port->CioResetDone) {
        static const APPLE_USB4_MMIO_OPS kMmioOps = {
            KernelMmioRead32,
            KernelMmioWrite32,
        };
        USB4_MMIO_WINDOW_CTX dartCtx = { Port->DartApciec, Port->DartApciecLen };
        apple_usb4_dart_apciec_disable(&kMmioOps, &dartCtx, (uint32_t)Port->DartApciecLen,
                                       &Port->DartApciecState);
    }
    RtlZeroMemory(&Port->PcieEnum, sizeof(Port->PcieEnum));
    AcioNhiStop(Port);
    AcioDartStop(Port);
    BOOLEAN lstxHigh = (Port->Powered && Port->CioResetDone && Port->Rc != NULL &&
                        (RegRead32(Port->Rc, ACIO_M3_CTRL) & ACIO_LSTX_CTRL_LEVEL) != 0);
    AcioRtkitShutdown(Port);
    if (Ctx->Profile->CpuRunStore && Port->CpuRunning && Port->Powered &&
        Port->CioResetDone && Port->Cpu != NULL) {
        RegWrite32(Port->Cpu, APPLE_MXWRAP_CPU_CTRL, 0u);
        Port->CpuRunning = FALSE;
    }
    if (Ctx->Profile->HoldLstxOnStop &&
        ((Port->Powered && Port->CioResetDone) || Ctx->Profile->HoldLstxFromProbe)) {
        AcioLstxSetMux(Ctx, Port->PortIndex, FALSE, lstxHigh, NULL, NULL);
    }
    AcioPowerDown(Ctx, Port);

    Port->State = APPLE_USB4_STATE_OFF;
    Port->CableInfo = 0;
    Port->LinkUp = 0;
    Port->LinkSpeedGbps = 0;
    Port->LinkWidth = 0;
    Port->LinkBonded = 0;
    Port->PeerPresent = 0;
    Port->PeerIsXDomain = 0;
    Port->PeerEnumerated = FALSE;
    Port->BondAttempted = FALSE;
    Port->PeerVendorId = 0;
    Port->PeerDeviceId = 0;
    Port->PeerUsb3UpPort = 0;
    Port->PeerPcieUpPort = 0;
    Port->PeerDpOutCount = 0u;
    RtlZeroMemory(Port->PeerDpOutPorts, sizeof(Port->PeerDpOutPorts));
    Port->HostDpInCount = 0u;
    RtlZeroMemory(Port->HostDpInPorts, sizeof(Port->HostDpInPorts));
    RtlZeroMemory(&Port->DpTunnel, sizeof(Port->DpTunnel));
    Port->PendingXDomainTlw = 0;
    Port->PendingXDomainTls = 0;
    Port->XDomainProbeSent = FALSE;
    Port->XDomainPropsChangedSent = FALSE;
    Port->XDomainPeerPropsQueried = FALSE;
    Port->XDomainPeerPropsOffset = 0;
    Port->XDomainPeerPropsLen = 0;
    Port->XDomainPropsRetries = 0;
    Port->XDomainPropGen = 1u;
    Port->XDomainRxActivity = FALSE;
    Port->PeerHasNetwork = FALSE;
    Port->PeerPrtcstns = 0;
    Port->TbIpState = APPLE_USB4_TBIP_OFF;
    Port->TbIpLoginSent = FALSE;
    Port->TbIpLoginReceived = FALSE;
    Port->LastTbIpLoginUs = 0;
    Port->TbIpHalfOpenSinceUs = 0;
    Port->LastXdpPropsReqUs = 0;
    Port->TbIpLoginRxCount = 0;
    Port->TbIpLoginRespRxCount = 0;
    Port->TbIpLogoutRxCount = 0;
    Port->TbIpStatusRxCount = 0;
    RtlZeroMemory(Port->DiagLoginRx, sizeof(Port->DiagLoginRx));
    RtlZeroMemory(Port->DiagLoginRespRx, sizeof(Port->DiagLoginRespRx));
    Port->DiagLoginRespMacLen = 0;
    Port->RemoteTxHop = 0;
    Port->UseE2e = FALSE;
    Port->Usb3TunnelActive = 0;
    Port->PcieTunnelActive = 0;
    Port->PcieLinkUp = 0;
    Port->LastRescannedBdfCount = 0u;
    Port->D1LanesUnlocked = FALSE;
    Port->D2Count = 0u;
    RtlZeroMemory(Port->D2, sizeof(Port->D2));
}

static NTSTATUS AcioStartPort(
    PAPPLE_USB4_DEVICE_CONTEXT Ctx,
    PAPPLE_USB4_PORT_STATE Port,
    uint32_t CableInfo
)
{
    if (!Port->Present || CableInfo == 0) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Port->State != APPLE_USB4_STATE_OFF) {
        AcioStopPort(Ctx, Port);
    }

    Port->State = APPLE_USB4_STATE_STARTING;
    Port->LastError = 0;
    Port->FailStage = 0;
    Port->CableInfo = CableInfo;
    Port->StartCount++;

    /* 1. Power up ATC{p}_CIO, ATC{p}_CIO_PCIE, ATC{p}_CIO_USB */
    NTSTATUS st = AcioPowerUp(Ctx, Port);
    if (!NT_SUCCESS(st)) {
        Port->FailStage = 1;
        goto fail;
    }

    /* 2. Deassert CIO reset (on T6031, CIO_RESET starts the M3 coprocessor directly
     *    and brings RC/MBOX/NHI/DART onto the fabric; touching RC before CIO_RESET
     *    triggers a Synchronous External Abort). */
    st = AcioCioResetDeassert(Ctx, Port->PortIndex);
    if (!NT_SUCCESS(st)) {
        Port->FailStage = 2;
        goto fail;
    }
    Port->CioResetDone = TRUE;

    const APPLE_USB4_SOC_PROFILE *prof = Ctx->Profile;
    if (prof->CpuRunStore && Port->Cpu != NULL) {
        /* Plain store of RUN after two-phase CIO reset completes (no RMW). */
        RegWrite32(Port->Cpu, APPLE_MXWRAP_CPU_CTRL, APPLE_MXWRAP_CPU_CTRL_RUN);
        Port->CpuRunning = TRUE;
    }

    /* 3. Record M3_CTRL before RTKit boot:
     *    - T6031 (t6031-dieX.dtsi -> apple,t8103-usb4-acio): CIO reset already starts
     *      the M3 coprocessor with MxWrap CPU_CTRL=0 (do NOT write MxWrap RUN!); preserve
     *      existing M3_CTRL bits while ensuring LSTX_CTRL_ENABLE (BIT 1) and route the
     *      AOP GPIO LSTX pin to peripheral function 1.
     *    - T8142 (type7): CIO reset starts the CPU; LSTX handoff happens right after RTKit boot.
     *    - T6050 (type7 + CpuRunStore): plain store to MxWrap RUN above; LSTX after RTKit boot. */
    uint32_t m3CtrlBefore = RegRead32(Port->Rc, ACIO_M3_CTRL);
    uint32_t m3CtrlAfter = m3CtrlBefore;
    uint32_t gpioBefore = 0, gpioAfter = 0;

    if (prof->LstxBeforeRtkit) {
        RegWrite32(Port->Rc, ACIO_M3_CTRL, m3CtrlBefore | ACIO_LSTX_CTRL_ENABLE);
        AcioLstxSetMux(Ctx, Port->PortIndex, TRUE, FALSE, &gpioBefore, &gpioAfter);
        m3CtrlAfter = RegRead32(Port->Rc, ACIO_M3_CTRL);
        USB4_LOG(DPFLTR_INFO_LEVEL, "port%u: ACIO started via CIO_RESET (m3ctrl=0x%x->0x%x gpio=0x%x->0x%x)\n",
                 Port->PortIndex, m3CtrlBefore, m3CtrlAfter, gpioBefore, gpioAfter);
    }

    /* 4. Boot M3 RTKit over ASC v4 mailbox */
    st = AcioRtkitBoot(Port);
    if (!NT_SUCCESS(st)) {
        Port->FailStage = 4;
        goto fail;
    }
    Port->State = APPLE_USB4_STATE_RTKIT_UP;

    /* 4b. Hand LSTX sideband pin from AOP GPIO over to the router after RTKit boot when required */
    if (!prof->LstxBeforeRtkit) {
        RegWrite32(Port->Rc, ACIO_M3_CTRL, ACIO_LSTX_CTRL_ENABLE);
        AcioLstxSetMux(Ctx, Port->PortIndex, TRUE, FALSE, &gpioBefore, &gpioAfter);
        m3CtrlAfter = RegRead32(Port->Rc, ACIO_M3_CTRL);
        USB4_LOG(DPFLTR_INFO_LEVEL, "port%u: LSTX release m3ctrl=0x%x->0x%x aop_gpio=0x%x->0x%x\n",
                 Port->PortIndex, m3CtrlBefore, m3CtrlAfter, gpioBefore, gpioAfter);
    }

    /* 5. Wait for M3_STAT ready (strict_fw_ready fails immediately on BIT(31) assert) */
    if (prof->StrictFwReadyCheck) {
        BOOLEAN ready = FALSE;
        uint32_t m3Stat = 0;
        ULONG elapsed = 0;
        while (elapsed <= 500000u) {
            m3Stat = RegRead32(Port->Rc, ACIO_M3_STAT);
            if ((m3Stat & ACIO_M3_STAT_CODE_VALID) != 0) {
                USB4_LOG(DPFLTR_ERROR_LEVEL, "port%u: M3 firmware assert code=0x%06x (M3_STAT=0x%08x)\n",
                         Port->PortIndex, m3Stat & ACIO_M3_STAT_CODE_MASK, m3Stat);
                st = STATUS_DEVICE_HARDWARE_ERROR;
                Port->FailStage = 5;
                goto fail;
            }
            if ((m3Stat & ACIO_M3_STAT_STATE_MASK) == ACIO_M3_STAT_READY) {
                ready = TRUE;
                break;
            }
            DelayUs(100);
            elapsed += 100;
        }
        if (!ready) {
            USB4_LOG(DPFLTR_ERROR_LEVEL, "port%u: M3_STAT ready timeout (0x%08x)\n",
                     Port->PortIndex, RegRead32(Port->Rc, ACIO_M3_STAT));
            st = STATUS_IO_TIMEOUT;
            Port->FailStage = 5;
            goto fail;
        }
    } else if (!PollReg32(Port->Rc, ACIO_M3_STAT, ACIO_M3_STAT_STATE_MASK, ACIO_M3_STAT_READY, 500000)) {
        USB4_LOG(DPFLTR_ERROR_LEVEL, "port%u: M3_STAT ready timeout (0x%08x)\n",
                 Port->PortIndex, RegRead32(Port->Rc, ACIO_M3_STAT));
        st = STATUS_IO_TIMEOUT;
        Port->FailStage = 5;
        goto fail;
    }

    /* 6. Apply live iBoot ADT tunables from 'AUCT' handoff */
    ULONG nRc = ApplyHandoffSection(Ctx, AURA_USBC_SEC_ACIO_RC, (uint16_t)Port->PortIndex,
                                    Port->Rc, Port->RcLen);
    ULONG nPa = ApplyHandoffSection(Ctx, AURA_USBC_SEC_ACIO_PCIE_ADAPTER, (uint16_t)Port->PortIndex,
                                    Port->PcieAdapter, Port->PcieAdapterLen);
    ULONG nFw = ApplyHandoffSection(Ctx, AURA_USBC_SEC_ACIO_ROUTER_AP_FW, (uint16_t)Port->PortIndex,
                                    Port->RouterApFw, Port->RouterApFwLen);
    Port->DromLength = GetHandoffRawSectionSize(Ctx, AURA_USBC_SEC_ACIO_DROM, (uint16_t)Port->PortIndex);
    USB4_LOG(DPFLTR_INFO_LEVEL, "port%u: applied ACIO tunables (rc=%lu pcie_adp=%lu ap_fw=%lu drom=%uB)\n",
             Port->PortIndex, nRc, nPa, nFw, Port->DromLength);

    /* 7. Start dart-acio IOMMU */
    st = AcioDartStart(Ctx, Port);
    if (!NT_SUCCESS(st)) {
        Port->FailStage = 7;
        goto fail;
    }

    /* 8. Start NHI control ring 0 */
    st = AcioNhiStart(Ctx, Port);
    if (!NT_SUCCESS(st)) {
        Port->FailStage = 8;
        goto fail;
    }
    Port->State = APPLE_USB4_STATE_NHI_UP;

    /* 9. Read host router config space (route 0), unlock ports, find Apple VSE & write cable_info */
    uint32_t hostCs[7];
    RtlZeroMemory(hostCs, sizeof(hostCs));
    st = Usb4CfgRead(Port, 0, NTASI_USB4_CFG_SWITCH, 0, 0, 7u, hostCs);
    if (!NT_SUCCESS(st)) {
        USB4_LOG(DPFLTR_ERROR_LEVEL, "port%u: host router CS read failed 0x%08x\n", Port->PortIndex, st);
        Port->FailStage = 9;
        goto fail;
    }
    Port->HostVendorId = (uint16_t)(hostCs[0] & 0xFFFFu);
    Port->HostDeviceId = (uint16_t)(hostCs[0] >> 16);
    Port->HostMaxPort = (uint8_t)((hostCs[1] >> 14) & 0x3Fu);
    Port->HostUsb4Version = (uint8_t)((hostCs[4] >> 24) & 0xFFu);

    /* Enumerate host router (tb_switch_configure: ROUTER_CS_1..CS_4 with V=1, CMUV, plug delay) */
    uint32_t hostEnum[4];
    hostEnum[0] = hostCs[1] & ~(0x7u << 20); /* depth = 0 */
    hostEnum[1] = 0u;                        /* route_lo = 0 */
    hostEnum[2] = 0x80000000u;               /* route_hi = 0 | ROUTER_CS_3_V (enabled=1) */
    uint32_t hostCmuv = ((Port->HostUsb4Version >> 5) >= 2u) ? 0x20u : 0x10u;
    hostEnum[3] = (hostCs[4] & 0xFFFF0000u) | (hostCmuv << 8) | 0xFFu;
    (void)Usb4CfgWrite(Port, 0, NTASI_USB4_CFG_SWITCH, 0, 1u, 4u, hostEnum);
    if ((Port->HostUsb4Version >> 5) >= 1u) {
        struct ntasi_usb4_router_ops hrops;
        hrops.read32 = RouterCoreRead32;
        hrops.write32 = RouterCoreWrite32;
        hrops.poll32 = RouterCorePoll32;
        (void)ntasi_usb4_router_configure(&hrops, Port, 0, 1);
    }
    (void)Usb4CfgRead(Port, 0, NTASI_USB4_CFG_SWITCH, 0, 7u, 4u, Port->HostUuid);
    if (Port->HostUuid[0] == 0 && Port->HostUuid[1] == 0) {
        /* Stash LSTX bring-up diagnostics when host router UUID is uninitialized (all zeros) */
        Port->HostUuid[0] = m3CtrlBefore;
        Port->HostUuid[1] = m3CtrlAfter;
        Port->HostUuid[2] = gpioBefore;
        Port->HostUuid[3] = gpioAfter;
    }

    uint16_t firstCap = (uint16_t)(hostCs[1] & 0xFFu);
    uint16_t vseApple = 0;
    if (ntasi_usb4_find_switch_vse(RouterCoreSwitchRead, Port, 0, firstCap,
                                   NTASI_USB4_APPLE_VSE, &vseApple) != NTASI_USB4_CFG_OK) {
        USB4_LOG(DPFLTR_ERROR_LEVEL, "port%u: Apple VSE capability not found\n", Port->PortIndex);
        st = STATUS_NOT_FOUND;
        Port->FailStage = 10;
        goto fail;
    }
    Port->HostVseAppleCap = vseApple;

    /* Scan host router adapters & unlock lane ports (apple.c:2786) */
    Port->HostLanePort = 0;
    Port->HostLaneSecPort = 0;
    Port->HostUsb3Port = 0;
    Port->HostPciePort = 0;
    Port->HostNhiPort = 0;
    Port->HostDpInCount = 0u;
    RtlZeroMemory(Port->HostDpInPorts, sizeof(Port->HostDpInPorts));
    for (uint8_t ap = 1; ap <= Port->HostMaxPort && ap < 32u; ap++) {
        uint32_t adpType = 0;
        if (!NT_SUCCESS(Usb4CfgRead32(Port, 0, NTASI_USB4_CFG_PORT, ap, ADP_CS_2, &adpType))) {
            continue;
        }
        adpType &= 0xFFFFFFu;
        if (adpType == TB_TYPE_NHI && Port->HostNhiPort == 0) {
            Port->HostNhiPort = ap;
        } else if (adpType == TB_TYPE_PORT) {
            uint32_t cs4 = 0;
            if (NT_SUCCESS(Usb4CfgRead32(Port, 0, NTASI_USB4_CFG_PORT, ap, ADP_CS_4, &cs4))) {
                if ((cs4 & ADP_CS_4_LCK) != 0) {
                    (void)Usb4CfgWrite32(Port, 0, NTASI_USB4_CFG_PORT, ap, ADP_CS_4, cs4 & ~ADP_CS_4_LCK);
                }
            }
            if (Port->HostLanePort == 0) {
                Port->HostLanePort = ap;
                (void)Usb4FindPortCap(Port, 0, ap, ADP_CAP_LANE, &Port->HostLaneCap);
            } else if (Port->HostLaneSecPort == 0) {
                Port->HostLaneSecPort = ap;
            }
        } else if (adpType == TB_TYPE_USB3_DOWN && Port->HostUsb3Port == 0) {
            Port->HostUsb3Port = ap;
        } else if (adpType == TB_TYPE_PCIE_DOWN && Port->HostPciePort == 0) {
            Port->HostPciePort = ap;
        } else if (adpType == NTASI_USB4_TYPE_DP_IN &&
                   Port->HostDpInCount < NTASI_APPLE_DPIN_MAX_INSTANCES) {
            Port->HostDpInPorts[Port->HostDpInCount++] = ap;
        }
    }

    /* Probe host Gen4 support before passing the Gen4 cable bit (router takes Gen4 alone, no 20G bit). */
    if ((CableInfo & APPLE_CABLE_GEN4) != 0u) {
        uint32_t hostLaneCs0 = 0u;
        BOOLEAN hostGen4 = FALSE;
        if (Port->HostLanePort != 0u && Port->HostLaneCap != 0u &&
            NT_SUCCESS(Usb4CfgRead32(Port, 0, NTASI_USB4_CFG_PORT, Port->HostLanePort,
                                     (uint16_t)(Port->HostLaneCap + LANE_ADP_CS_0), &hostLaneCs0))) {
            hostGen4 = ((((hostLaneCs0 >> LANE_CS0_SUP_SPEED_SHIFT) & 0xFu) &
                         LANE_CS0_SUP_SPEED_GEN4) != 0u);
        }
        if (!hostGen4) {
            CableInfo = (CableInfo & ~APPLE_CABLE_GEN4) | APPLE_CABLE_20_GBPS;
            Port->CableInfo = CableInfo;
        }
    }

    /* Write Apple VSE cable_info to initiate USB4/TBT link training! */
    st = Usb4CfgWrite32(Port, 0, NTASI_USB4_CFG_SWITCH, 0,
                        (uint16_t)(vseApple + NTASI_USB4_APPLE_VSE_CABLE_INFO), CableInfo);
    if (!NT_SUCCESS(st)) {
        USB4_LOG(DPFLTR_ERROR_LEVEL, "port%u: VSE cable_info write failed 0x%08x\n", Port->PortIndex, st);
        Port->FailStage = 11;
        goto fail;
    }

    USB4_LOG(DPFLTR_INFO_LEVEL,
             "port%u: host router %04x:%04x v0x%02x (maxPort=%u lane=%u usb3=%u pcie=%u vse=0x%x cable=0x%x)\n",
             Port->PortIndex, Port->HostVendorId, Port->HostDeviceId, Port->HostUsb4Version,
             Port->HostMaxPort, Port->HostLanePort, Port->HostUsb3Port, Port->HostPciePort,
             vseApple, CableInfo);

    /* Poll up to 1.5s for CL0 link training */
    for (int w = 0; w < 30; w++) {
        DelayUs(50000);
        RtkitDrainMailbox(Port);
        Usb4ProbeLinkAndTunnels(Ctx, Port);
        if (Port->LinkUp) {
            break;
        }
    }
    return STATUS_SUCCESS;

fail:
    if (Port->RtkitActive && Port->Rc) {
        Port->LastM3Stat = RegRead32(Port->Rc, ACIO_M3_STAT);
    }
    if (Port->DartActive && Port->DartAcio) {
        if (Port->DartIsV24) {
            uint32_t derr = RegRead32(Port->DartAcio, DART_V24_ERR_IRQ_STATUS);
            if (derr != 0) Port->DartFaultCount++;
        } else {
            uint32_t derr = RegRead32(Port->DartAcio, DART_T8110_ERROR);
            if ((derr & DART_T8110_ERROR_FLAG) != 0) Port->DartFaultCount++;
        }
    }
    Port->LastError = (uint32_t)st;
    AcioStopPort(Ctx, Port);
    Port->State = APPLE_USB4_STATE_ERROR;
    Port->LastError = (uint32_t)st;
    return st;
}

/* -------------------------------------------------------------------------
 * Periodic Poll: Sync with AppleTypeC & Service Link/RTKit
 * ------------------------------------------------------------------------- */

static uint32_t BuildCableInfoFromTypec(const APPLE_TYPEC_PORT_STATUS *Tp)
{
    if (!Tp->PlugPresent || (!Tp->Usb4Conn && !Tp->TbtConn)) {
        return 0;
    }
    uint32_t info = APPLE_CABLE_PRESENT;
    if (Tp->Flipped) {
        info |= APPLE_CABLE_FLIPPED;
    }
    if (Tp->TbtConn && !Tp->Usb4Conn) {
        info |= APPLE_CABLE_TBT2_3;
    }
    if (Tp->CableSpeed >= 4u && !Tp->TbtConn) {
        info |= APPLE_CABLE_GEN4;
    } else if (Tp->CableSpeed >= 3u) {
        info |= APPLE_CABLE_20_GBPS;
    }
    return info;
}

static ULONG PollAllPorts(PAPPLE_USB4_DEVICE_CONTEXT Ctx)
{
    LONG preQuiesceGen[APPLE_USB4_MAX_PORTS];
    for (uint32_t p = 0; p < APPLE_USB4_MAX_PORTS; p++) {
        preQuiesceGen[p] = InterlockedCompareExchange(&Ctx->Ports[p].QuiesceGen, 0, 0);
    }

    APPLE_TYPEC_STATUS_RESPONSE typec;
    BOOLEAN haveTypec = NT_SUCCESS(QueryTypecStatus(&typec));
    ULONG nextPollMs = APPLE_USB4_POLL_IDLE_MS;

    WdfWaitLockAcquire(Ctx->Lock, NULL);
    if (Ctx->Stopping) {
        WdfWaitLockRelease(Ctx->Lock);
        return 0u;
    }
    Ctx->PollTicks++;

    for (uint32_t p = 0; p < APPLE_USB4_MAX_PORTS; p++) {
        PAPPLE_USB4_PORT_STATE port = &Ctx->Ports[p];
        if (!port->Present) {
            continue;
        }

        if (port->RtkitActive) {
            RtkitDrainMailbox(port);
        }

        if (haveTypec && !port->ManualOverride && typec.Ports[p].Present &&
            InterlockedCompareExchange(&port->QuiesceGen, 0, 0) == preQuiesceGen[p]) {
            const APPLE_TYPEC_PORT_STATUS *tp = &typec.Ports[p];
            uint32_t wantCable = 0;
            if (tp->ActivePhyMode == APPLE_TYPEC_MODE_USB4) {
                wantCable = BuildCableInfoFromTypec(tp);
            }

            if (wantCable != 0 && port->State == APPLE_USB4_STATE_OFF) {
                (void)AcioStartPort(Ctx, port, wantCable);
            } else if (wantCable == 0 && port->State != APPLE_USB4_STATE_OFF) {
                if (port->State == APPLE_USB4_STATE_ERROR) {
                    port->State = APPLE_USB4_STATE_OFF;
                } else {
                    AcioStopPort(Ctx, port);
                }
            }
        }

        port->XDomainRxActivity = FALSE;
        if (port->NhiActive) {
            uint8_t rxPdf = 0;
            uint8_t rxWire[USB4_FRAME_STRIDE];
            uint32_t rxLen = 0;
            for (int k = 0; k < 16 && NhiRxPop(port, &rxPdf, rxWire, &rxLen); k++) {
                Usb4HandleUnsolicitedRx(port, rxPdf, rxWire, rxLen);
            }
            Usb4ProbeLinkAndTunnels(Ctx, port);
        }
        if (port->DartApciec && port->DartApciecState.Active && port->Powered && port->CioResetDone) {
            static const APPLE_USB4_MMIO_OPS kMmioOps = {
                KernelMmioRead32,
                KernelMmioWrite32,
            };
            USB4_MMIO_WINDOW_CTX dartCtx = { port->DartApciec, port->DartApciecLen };
            (void)apple_usb4_dart_apciec_poll_faults(&kMmioOps, &dartCtx,
                                                     (uint32_t)port->DartApciecLen,
                                                     &port->DartApciecState);
        }

        /* Adaptive cadence:
         *  - 50 ms burst follow-up while DP BW allocation mode is active, or
         *    after XDomain/TBIP Ring 0 RX activity / pending lane-bonding change.
         *  - 200 ms for active bring-up and XDomain/TBIP sessions (backing off
         *    polled Ring 0 to 500 ms causes macOS IOThunderboltXDomainLink
         *    control timeouts, triggering TBIP_LOGOUT + link retrain).
         *  - 500 ms for steady-state downstream tunnels (TUNNELS_UP).
         *  - 1000 ms when all ports are OFF. */
        if (port->State != APPLE_USB4_STATE_OFF && port->State != APPLE_USB4_STATE_ERROR) {
            ULONG portPollMs;
            if ((port->DpTunnel.Active && port->DpTunnel.BwAllocMode) ||
                port->XDomainRxActivity || port->PendingXDomainTlw != 0u) {
                portPollMs = APPLE_USB4_POLL_BURST_MS;
            } else if (port->State == APPLE_USB4_STATE_TUNNELS_UP && port->PeerEnumerated) {
                portPollMs = APPLE_USB4_POLL_ACTIVE_MS;
            } else {
                portPollMs = APPLE_USB4_POLL_FAST_MS;
            }
            if (portPollMs < nextPollMs) {
                nextPollMs = portPollMs;
            }
        }
    }

    WdfWaitLockRelease(Ctx->Lock);
    return nextPollMs;
}

VOID AppleUsb4EvtPollWorkItem(WDFWORKITEM WorkItem)
{
    PAPPLE_USB4_DEVICE_CONTEXT ctx = AppleUsb4GetContext(WdfWorkItemGetParentObject(WorkItem));
    if (!ctx->Stopping) {
        ULONG nextMs = PollAllPorts(ctx);
        if (nextMs != 0u && !ctx->Stopping &&
            InterlockedCompareExchange(&ctx->DisplayOff, 0, 0) == 0 &&
            ctx->PollTimer != NULL) {
            WdfTimerStart(ctx->PollTimer, WDF_REL_TIMEOUT_IN_MS(nextMs));
        }
    }
}

VOID AppleUsb4EvtPollTimer(WDFTIMER Timer)
{
    PAPPLE_USB4_DEVICE_CONTEXT ctx = AppleUsb4GetContext(WdfTimerGetParentObject(Timer));
    if (!ctx->Stopping &&
        InterlockedCompareExchange(&ctx->DisplayOff, 0, 0) == 0 &&
        ctx->PollWorkItem) {
        WdfWorkItemEnqueue(ctx->PollWorkItem);
    }
}

/* -------------------------------------------------------------------------
 * Interrupt Handling
 * ------------------------------------------------------------------------- */

BOOLEAN AppleUsb4EvtInterruptIsr(WDFINTERRUPT Interrupt, ULONG MessageID)
{
    UNREFERENCED_PARAMETER(MessageID);
    PAPPLE_USB4_DEVICE_CONTEXT ctx = AppleUsb4GetContext(WdfInterruptGetDevice(Interrupt));

    for (uint32_t p = 0; p < APPLE_USB4_MAX_PORTS; p++) {
        PAPPLE_USB4_PORT_STATE port = &ctx->Ports[p];
        if (!port->Present) continue;

        if (port->NhiActive && port->Nhi) {
            uint32_t isr = RegRead32(port->Nhi, NHI_IRQ_STATUS);
            if (isr != 0) {
                RegWrite32(port->Nhi, NHI_IRQ_STATUS, isr);
                InterlockedIncrement(&port->IrqCount);
            }
        }
        if (InterlockedCompareExchange(&port->ApciecIrqActive, 0, 0) != 0 &&
            port->Powered && port->CioResetDone &&
            port->ApciecPort0 != NULL && port->ApciecPort0Len >= 0x108u) {
            uint32_t pint = RegRead32(port->ApciecPort0, APCIEC_PORT_INTSTAT);
            uint32_t pmsk = RegRead32(port->ApciecPort0, APCIEC_PORT_INTMSK);
            uint32_t unmasked = pint & ~pmsk;
            if (unmasked != 0u) {
                RegWrite32(port->ApciecPort0, APCIEC_PORT_INTSTAT, unmasked);
                InterlockedIncrement(&port->IrqCount);
            }
        }
        if (port->DartActive && port->DartAcio) {
            if (port->DartIsV24) {
                uint32_t derr = RegRead32(port->DartAcio, DART_V24_ERR_IRQ_STATUS);
                if (derr != 0) {
                    RegWrite32(port->DartAcio, DART_V24_ERR_IRQ_STATUS, derr);
                    port->DartFaultCount++;
                    InterlockedIncrement(&port->IrqCount);
                }
            } else {
                uint32_t derr = RegRead32(port->DartAcio, DART_T8110_ERROR);
                if ((derr & DART_T8110_ERROR_FLAG) != 0) {
                    RegWrite32(port->DartAcio, DART_T8110_ERROR, derr);
                    port->DartFaultCount++;
                    InterlockedIncrement(&port->IrqCount);
                }
            }
        }
    }
    WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

VOID AppleUsb4EvtInterruptDpc(WDFINTERRUPT Interrupt, WDFOBJECT AssociatedObject)
{
    UNREFERENCED_PARAMETER(AssociatedObject);
    PAPPLE_USB4_DEVICE_CONTEXT ctx = AppleUsb4GetContext(WdfInterruptGetDevice(Interrupt));
    if (!ctx->Stopping && ctx->PollWorkItem) {
        WdfWorkItemEnqueue(ctx->PollWorkItem);
    }
}

/* -------------------------------------------------------------------------
 * IOCTL Handler (\DosDevices\AppleUsb4)
 * ------------------------------------------------------------------------- */

static void FillStatusResponse(PAPPLE_USB4_DEVICE_CONTEXT Ctx, APPLE_USB4_STATUS_RESPONSE *Resp)
{
    RtlZeroMemory(Resp, sizeof(*Resp));
    Resp->Version = 2u;
    Resp->ChipId = Ctx->ChipId;
    Resp->BoardId = Ctx->BoardId;
    Resp->GuestPortMask = Ctx->GuestPortMask;
    Resp->HandoffValid = Ctx->HandoffValid ? 1u : 0u;
    Resp->HandoffSections = Ctx->HandoffSections;
    Resp->PollTicks = Ctx->PollTicks;
    Resp->PolicyFromHandoff = Ctx->PciePolicyFromHandoff ? 1u : 0u;
    Resp->PolicyIommuMode = Ctx->PciePolicy.IommuMode;
    Resp->PolicyRebarEnable = Ctx->PciePolicy.ResizableBarEnable;
    Resp->PolicyDramBase = Ctx->PciePolicy.DramBase;
    Resp->PolicyDramSize = Ctx->PciePolicy.DramSize;

    for (uint32_t p = 0; p < APPLE_USB4_MAX_PORTS; p++) {
        PAPPLE_USB4_PORT_STATE src = &Ctx->Ports[p];
        APPLE_USB4_PORT_STATUS *dst = &Resp->Ports[p];
        dst->Present = src->Present ? (src->ProxyUsb4Only ? 2u : 1u) : 0u;
        dst->PortIndex = p;
        if (!src->Present) {
            continue;
        }
        dst->State = src->State;
        dst->LastError = src->LastError;
        dst->FailStage = src->FailStage;
        dst->CableInfo = src->CableInfo;
        dst->HopCount = src->HopCount;
        dst->RtkitVersion = src->RtkitVersion;
        if (!Ctx->Stopping && src->RtkitActive && src->Rc) {
            dst->M3Stat = RegRead32(src->Rc, ACIO_M3_STAT);
        } else {
            dst->M3Stat = src->LastM3Stat;
        }
        if (!Ctx->Stopping && src->DartActive && src->DartAcio) {
            dst->DartParams1 = RegRead32(src->DartAcio, DART_PARAMS1);
            dst->DartParams2 = RegRead32(src->DartAcio, DART_PARAMS2);
            dst->DartParams3 = RegRead32(src->DartAcio, DART_PARAMS3);
        } else {
            dst->DartParams1 = src->LastDartP1;
            dst->DartParams2 = src->LastDartP2;
            dst->DartParams3 = src->LastDartP3;
        }
        dst->DartFaultCount = src->DartFaultCount;

        dst->HostVendorId = src->HostVendorId;
        dst->HostDeviceId = src->HostDeviceId;
        dst->HostMaxPort = src->HostMaxPort;
        dst->HostUsb4Version = src->HostUsb4Version;
        dst->HostLanePort = src->HostLanePort;
        dst->HostUsb3Port = src->HostUsb3Port;
        dst->HostPciePort = src->HostPciePort;
        RtlCopyMemory(dst->HostUuid, src->HostUuid, sizeof(dst->HostUuid));

        dst->LaneCapOffset = src->HostLaneCap;
        dst->LaneCs0 = src->LaneCs0;
        dst->LaneCs1 = src->LaneCs1;
        dst->LinkSpeedGbps = src->LinkSpeedGbps;
        dst->LinkWidth = src->LinkWidth;
        dst->LinkBonded = src->LinkBonded;
        dst->LinkUp = src->LinkUp;

        dst->PeerPresent = src->PeerPresent;
        dst->PeerIsXDomain = src->PeerIsXDomain;
        dst->PeerVendorId = src->PeerVendorId;
        dst->PeerDeviceId = src->PeerDeviceId;
        dst->PeerMaxPort = src->PeerMaxPort;
        dst->PeerUsb4Version = src->PeerUsb4Version;
        dst->PeerUsb3UpPort = src->PeerUsb3UpPort;
        dst->PeerPcieUpPort = src->PeerPcieUpPort;
        RtlCopyMemory(dst->PeerUuid, src->PeerUuid, sizeof(dst->PeerUuid));

        dst->Usb3TunnelActive = src->Usb3TunnelActive;
        dst->PcieTunnelActive = src->PcieTunnelActive;
        dst->PipeRoutedUsb4 = src->PipeRoutedUsb4;
        dst->PcieLinkUp = src->PcieLinkUp;
        dst->PcieRootId = src->PcieRootId;
        dst->PcieDownstreamId = src->PcieDownstreamId;

        dst->TxPackets = src->TxPackets;
        dst->RxPackets = src->RxPackets;
        dst->IrqCount = (uint32_t)src->IrqCount;
        dst->StartCount = src->StartCount;
        dst->DromLength = src->DromLength;

        dst->IommuRequestedMode      = src->DartApciecState.Active
                                           ? src->DartApciecState.RequestedMode
                                           : Ctx->PciePolicy.IommuMode;
        dst->IommuActiveMode         = src->DartApciecState.ActiveMode;
        dst->IommuActive             = src->DartApciecState.Active;
        dst->IommuBypassFallback     = src->DartApciecState.BypassFallback;
        dst->IommuFourLevel          = src->DartApciecState.FourLevel;
        dst->RebarPolicyEnabled      = Ctx->PciePolicy.ResizableBarEnable;
        dst->EgpuPresent             = src->PcieEnum.EgpuPresent;
        dst->EgpuRebarSupported      = src->PcieEnum.EgpuRebarSupported;
        dst->EgpuRebarActive         = src->PcieEnum.EgpuRebarActive;
        dst->EgpuRebarBarIndex       = src->PcieEnum.EgpuRebarBarIndex;
        dst->EgpuBdf                 = src->PcieEnum.EgpuBdf;
        dst->EgpuVendorId            = src->PcieEnum.EgpuVendorId;
        dst->EgpuDeviceId            = src->PcieEnum.EgpuDeviceId;
        dst->EgpuClassCode           = src->PcieEnum.EgpuClassCode;
        dst->EgpuRebarBarSizeMiB     = src->PcieEnum.EgpuRebarBarSizeMiB;
        dst->EgpuRebarMaxSupportedMiB = src->PcieEnum.EgpuRebarMaxSupportedMiB;
        dst->IommuFaultCount         = src->DartApciecState.FaultCount;
        dst->IommuMappedMiB          = src->DartApciecState.MappedMiB;
        dst->EgpuVramBarBase         = src->PcieEnum.EgpuVramBarBase;
        if (p < AURA_USB4_MAX_POLICY_PORTS) {
            dst->PortMmio64Base = Ctx->PciePolicy.Ports[p].Mmio64Base;
            dst->PortMmio64Size = Ctx->PciePolicy.Ports[p].Mmio64Size;
        }
    }
}

VOID AppleUsb4EvtIoDeviceControl(
    WDFQUEUE Queue,
    WDFREQUEST Request,
    size_t OutputBufferLength,
    size_t InputBufferLength,
    ULONG IoControlCode
)
{
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);
    PAPPLE_USB4_DEVICE_CONTEXT ctx = AppleUsb4GetContext(WdfIoQueueGetDevice(Queue));
    NTSTATUS st = STATUS_INVALID_DEVICE_REQUEST;
    size_t info = 0;

    switch (IoControlCode) {
    case IOCTL_APPLE_USB4_GET_STATUS: {
        APPLE_USB4_STATUS_RESPONSE *resp = NULL;
        st = WdfRequestRetrieveOutputBuffer(Request, sizeof(*resp), (PVOID *)&resp, NULL);
        if (NT_SUCCESS(st)) {
            WdfWaitLockAcquire(ctx->Lock, NULL);
            FillStatusResponse(ctx, resp);
            WdfWaitLockRelease(ctx->Lock);
            info = sizeof(*resp);
        }
        break;
    }

    case IOCTL_APPLE_USB4_START: {
        APPLE_USB4_PORT_REQUEST *req = NULL;
        st = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (NT_SUCCESS(st)) {
            if (req->PortIndex >= APPLE_USB4_MAX_PORTS || !ctx->Ports[req->PortIndex].Present) {
                st = STATUS_INVALID_PARAMETER;
            } else {
                uint32_t cable = req->CableInfoOverride;
                if (cable == 0) {
                    APPLE_TYPEC_STATUS_RESPONSE tc;
                    if (NT_SUCCESS(QueryTypecStatus(&tc))) {
                        cable = BuildCableInfoFromTypec(&tc.Ports[req->PortIndex]);
                    }
                    if (cable == 0) {
                        cable = APPLE_CABLE_PRESENT | APPLE_CABLE_20_GBPS;
                    }
                }
                WdfWaitLockAcquire(ctx->Lock, NULL);
                if (ctx->Stopping) {
                    st = STATUS_DEVICE_NOT_READY; /* README U5 */
                } else {
                    ctx->Ports[req->PortIndex].ManualOverride =
                        (req->CableInfoOverride != 0u) ? TRUE : FALSE;
                    st = AcioStartPort(ctx, &ctx->Ports[req->PortIndex], cable);
                    if (NT_SUCCESS(st) && ctx->PollTimer != NULL &&
                        InterlockedCompareExchange(&ctx->DisplayOff, 0, 0) == 0) {
                        WdfTimerStart(ctx->PollTimer,
                                      WDF_REL_TIMEOUT_IN_MS(APPLE_USB4_POLL_FAST_MS));
                    }
                }
                WdfWaitLockRelease(ctx->Lock);
            }
        }
        break;
    }

    case IOCTL_APPLE_USB4_STOP: {
        APPLE_USB4_PORT_REQUEST *req = NULL;
        st = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (NT_SUCCESS(st)) {
            if (req->PortIndex >= APPLE_USB4_MAX_PORTS || !ctx->Ports[req->PortIndex].Present) {
                st = STATUS_INVALID_PARAMETER;
            } else {
                WdfWaitLockAcquire(ctx->Lock, NULL);
                if (ctx->Stopping) {
                    st = STATUS_DEVICE_NOT_READY; /* README U5 */
                } else {
                    ctx->Ports[req->PortIndex].ManualOverride = TRUE;
                    AcioStopPort(ctx, &ctx->Ports[req->PortIndex]);
                    st = STATUS_SUCCESS;
                }
                WdfWaitLockRelease(ctx->Lock);
            }
        }
        break;
    }

    case IOCTL_APPLE_USB4_QUIESCE: {
        /* Synchronous pre-PHY-poweroff teardown requested by AppleTypeC.sys.
         * Clear ManualOverride so subsequent hotplug / peer-reboot re-attach
         * resumes automatic USB4 bring-up. */
        APPLE_USB4_PORT_REQUEST *req = NULL;
        st = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (NT_SUCCESS(st)) {
            if (req->PortIndex >= APPLE_USB4_MAX_PORTS || !ctx->Ports[req->PortIndex].Present) {
                st = STATUS_INVALID_PARAMETER;
            } else {
                WdfWaitLockAcquire(ctx->Lock, NULL);
                ctx->Ports[req->PortIndex].ManualOverride = FALSE;
                /* Bump QuiesceGen under Lock so any concurrent PollAllPorts
                 * holding a pre-quiesce QueryTypecStatus snapshot cannot
                 * restart ACIO onto a powered-off ATCPHY. */
                InterlockedIncrement(&ctx->Ports[req->PortIndex].QuiesceGen);
                /* While Stopping the port was already stopped by D0Exit (README U4). */
                if (!ctx->Stopping && ctx->Ports[req->PortIndex].State != APPLE_USB4_STATE_OFF) {
                    AcioStopPort(ctx, &ctx->Ports[req->PortIndex]);
                }
                WdfWaitLockRelease(ctx->Lock);
                st = STATUS_SUCCESS;
            }
        }
        break;
    }

    case IOCTL_APPLE_USB4_PROBE_LINK: {
        APPLE_USB4_PORT_REQUEST *req = NULL;
        st = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (NT_SUCCESS(st)) {
            if (req->PortIndex >= APPLE_USB4_MAX_PORTS || !ctx->Ports[req->PortIndex].Present) {
                st = STATUS_INVALID_PARAMETER;
            } else {
                WdfWaitLockAcquire(ctx->Lock, NULL);
                if (ctx->Stopping) {
                    st = STATUS_DEVICE_NOT_READY; /* README U5 */
                } else {
                    ctx->Ports[req->PortIndex].D1LanesUnlocked = FALSE;
                    Usb4ProbeLinkAndTunnels(ctx, &ctx->Ports[req->PortIndex]);
                    if (ctx->PollTimer != NULL &&
                        InterlockedCompareExchange(&ctx->DisplayOff, 0, 0) == 0) {
                        WdfTimerStart(ctx->PollTimer,
                                      WDF_REL_TIMEOUT_IN_MS(APPLE_USB4_POLL_FAST_MS));
                    }
                    st = STATUS_SUCCESS;
                }
                WdfWaitLockRelease(ctx->Lock);
            }
        }
        break;
    }

    case IOCTL_APPLE_USB4_APCIEC_DIAG: {
        APPLE_USB4_PORT_REQUEST *req = NULL;
        APPLE_USB4_APCIEC_DIAG *resp = NULL;
        st = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (NT_SUCCESS(st)) {
            APPLE_USB4_PORT_REQUEST copy = *req;
            st = WdfRequestRetrieveOutputBuffer(Request, sizeof(*resp), (PVOID *)&resp, NULL);
            if (NT_SUCCESS(st)) {
                if (copy.PortIndex >= APPLE_USB4_MAX_PORTS || !ctx->Ports[copy.PortIndex].Present) {
                    st = STATUS_INVALID_PARAMETER;
                } else {
                    WdfWaitLockAcquire(ctx->Lock, NULL);
                    if (ctx->Stopping) {
                        st = STATUS_DEVICE_NOT_READY;
                    } else {
                        AcioApciecDiagRun(ctx, &ctx->Ports[copy.PortIndex], copy.Flags, resp);
                        st = STATUS_SUCCESS;
                        info = sizeof(*resp);
                    }
                    WdfWaitLockRelease(ctx->Lock);
                }
            }
        }
        break;
    }

    case IOCTL_APPLE_USB4_CFG_READ:
    case IOCTL_APPLE_USB4_CFG_WRITE: {
        APPLE_USB4_CFG_REQUEST *req = NULL;
        APPLE_USB4_CFG_RESPONSE *resp = NULL;
        st = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (NT_SUCCESS(st)) {
            st = WdfRequestRetrieveOutputBuffer(Request, sizeof(*resp), (PVOID *)&resp, NULL);
        }
        if (NT_SUCCESS(st)) {
            APPLE_USB4_CFG_REQUEST localReq = *req;
            if (localReq.PortIndex >= APPLE_USB4_MAX_PORTS || !ctx->Ports[localReq.PortIndex].Present) {
                st = STATUS_INVALID_PARAMETER;
            } else {
                RtlZeroMemory(resp, sizeof(*resp));
                WdfWaitLockAcquire(ctx->Lock, NULL);
                if (ctx->Stopping) {
                    st = STATUS_DEVICE_NOT_READY; /* README U5 */
                } else if (IoControlCode == IOCTL_APPLE_USB4_CFG_READ) {
                    st = Usb4CfgRead32(&ctx->Ports[localReq.PortIndex], localReq.Route,
                                       localReq.Space, localReq.AdapterPort, localReq.Offset, &resp->Value);
                } else if (localReq.Space == NTASI_USB4_CFG_HOPS) {
                    /* Space 0 hop entries must be written atomically as 2-dword pairs. */
                    st = STATUS_INVALID_PARAMETER;
                } else {
                    st = Usb4CfgWrite32(&ctx->Ports[localReq.PortIndex], localReq.Route,
                                        localReq.Space, localReq.AdapterPort, localReq.Offset, localReq.Value);
                    resp->Value = localReq.Value;
                }
                WdfWaitLockRelease(ctx->Lock);
                resp->Status = (uint32_t)st;
                info = sizeof(*resp);
                st = STATUS_SUCCESS;
            }
        }
        break;
    }

    case IOCTL_APPLE_USB4_GET_NET_STATUS: {
        APPLE_USB4_NET_STATUS_RESPONSE *resp = NULL;
        st = WdfRequestRetrieveOutputBuffer(Request, sizeof(*resp), (PVOID *)&resp, NULL);
        if (NT_SUCCESS(st)) {
            RtlZeroMemory(resp, sizeof(*resp));
            resp->Version = 1u;
            resp->ProxyUsb4PortMask = ctx->ProxyUsb4PortMask;
            resp->ActiveNetPort = 0xFFFFFFFFu;
            WdfWaitLockAcquire(ctx->Lock, NULL);
            for (uint32_t p = 0; p < APPLE_USB4_MAX_PORTS; p++) {
                PAPPLE_USB4_PORT_STATE src = &ctx->Ports[p];
                APPLE_USB4_PORT_NET_STATUS *dst = &resp->Ports[p];
                dst->Present = src->Present ? 1u : 0u;
                dst->ProxyUsb4Only = src->ProxyUsb4Only ? 1u : 0u;
                if (!src->Present) continue;
                dst->TbIpState = src->TbIpState;
                dst->HostNhiPort = src->HostNhiPort;
                dst->LocalTxHop = src->LocalTxHop;
                dst->RemoteTxHop = src->RemoteTxHop;
                dst->UseE2e = src->UseE2e ? 1u : 0u;
                dst->PeerPrtcstns = src->PeerPrtcstns;
                dst->PeerHasNetwork = src->PeerHasNetwork ? 1u : 0u;
                dst->LoginSent = src->TbIpLoginSent ? 1u : 0u;
                dst->LoginReceived = src->TbIpLoginReceived ? 1u : 0u;
                dst->Ring1Active = (InterlockedCompareExchange(&src->Ring1Active, 0, 0) != 0) ? 1u : 0u;
                dst->LinkSpeedGbps = src->LinkSpeedGbps;
                RtlCopyMemory(dst->LocalMac, src->LocalMac, 6u);
                RtlCopyMemory(dst->PeerMac, src->PeerMac, 6u);
                dst->DataTxFrames = src->DataTxFrames;
                dst->DataRxFrames = src->DataRxFrames;
                dst->EthTxPackets = src->EthTxPackets;
                dst->EthRxPackets = src->EthRxPackets;
                dst->EthTxBytes = src->EthTxBytes;
                dst->EthRxBytes = src->EthRxBytes;
                dst->RxDrops = src->RxDrops;
                dst->PropsQueried = src->XDomainPeerPropsQueried ? 1u : 0u;
                dst->PropsLen = src->XDomainPeerPropsLen;
                dst->LoginRxCount = src->TbIpLoginRxCount;
                dst->LoginRespRxCount = src->TbIpLoginRespRxCount;
                dst->LogoutRxCount = src->TbIpLogoutRxCount;
                dst->StatusRxCount = src->TbIpStatusRxCount;
                RtlCopyMemory(dst->DiagLoginRx, src->DiagLoginRx, sizeof(dst->DiagLoginRx));
                RtlCopyMemory(dst->DiagLoginRespRx, src->DiagLoginRespRx, sizeof(dst->DiagLoginRespRx));
                dst->DiagLoginRespMacLen = src->DiagLoginRespMacLen;
                if (dst->Ring1Active && resp->ActiveNetPort == 0xFFFFFFFFu) {
                    resp->ActiveNetPort = p;
                }
            }
            WdfWaitLockRelease(ctx->Lock);
            info = sizeof(*resp);
            st = STATUS_SUCCESS;
        }
        break;
    }

    case IOCTL_APPLE_USB4_NET_GET_IFACE: {
        if (WdfRequestGetRequestorMode(Request) != KernelMode) {
            st = STATUS_ACCESS_DENIED;
            break;
        }
        /* Copy optional 6-byte NDIS MAC input BEFORE writing the METHOD_BUFFERED
         * output buffer (both alias SystemBuffer). */
        BOOLEAN haveNdisMac = FALSE;
        uint8_t adoptedMac[6] = { 0 };
        if (InputBufferLength >= 6u) {
            uint8_t *inMac = NULL;
            size_t inLen = 0;
            if (NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request, 6u, (PVOID *)&inMac, &inLen)) &&
                inLen >= 6u && (inMac[0] & 0x01u) == 0u &&
                (inMac[0] | inMac[1] | inMac[2] | inMac[3] | inMac[4] | inMac[5]) != 0u) {
                RtlCopyMemory(adoptedMac, inMac, 6u);
                haveNdisMac = TRUE;
            }
        }
        APPLE_USB4_NET_INTERFACE *iface = NULL;
        st = WdfRequestRetrieveOutputBuffer(Request, sizeof(*iface), (PVOID *)&iface, NULL);
        if (NT_SUCCESS(st)) {
            if (haveNdisMac) {
                WdfWaitLockAcquire(ctx->Lock, NULL);
                for (uint32_t p = 0; p < APPLE_USB4_MAX_PORTS; p++) {
                    PAPPLE_USB4_PORT_STATE port = &ctx->Ports[p];
                    if (!port->Present) continue;
                    BOOLEAN changed = !RtlEqualMemory(port->LocalMac, adoptedMac, 6u);
                    RtlCopyMemory(port->LocalMac, adoptedMac, 6u);
                    if (changed && !ctx->Stopping && port->NhiActive && port->LinkUp &&
                        port->PeerIsXDomain && (port->TbIpLoginReceived || port->TbIpLoginSent)) {
                        AcioNhiDataStop(port, TRUE);
                        port->TbIpLoginSent = FALSE;
                        port->TbIpLoginReceived = FALSE;
                        port->TbIpHalfOpenSinceUs = 0;
                        port->LastTbIpLoginUs = 0;
                        port->TbIpState = APPLE_USB4_TBIP_DISCOVERING;
                        port->XDomainPropGen = (port->XDomainPropGen ? port->XDomainPropGen : 1u) + 1u;
                        Usb4SendXDomainPropsChanged(port);
                    }
                }
                WdfWaitLockRelease(ctx->Lock);
            }
            RtlZeroMemory(iface, sizeof(*iface));
            iface->Version      = APPLE_USB4_NET_IFACE_VERSION;
            iface->Size         = sizeof(*iface);
            iface->Context      = ctx;
            iface->QueryLink    = Usb4NetQueryLink;
            iface->SendEthernet = Usb4NetSendEthernet;
            iface->RecvEthernet = Usb4NetRecvEthernet;
            iface->GetStats     = Usb4NetGetStats;
            info = sizeof(*iface);
            st = STATUS_SUCCESS;
        }
        break;
    }

    case IOCTL_APPLE_USB4_DP_SET_ACTIVE: {
        APPLE_USB4_DP_ACTIVE_REQUEST *req = NULL;
        st = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (NT_SUCCESS(st)) {
            APPLE_USB4_DP_ACTIVE_REQUEST localReq = *req;
            if (localReq.PortIndex >= APPLE_USB4_MAX_PORTS ||
                !ctx->Ports[localReq.PortIndex].Present ||
                localReq.DpInIndex >= NTASI_APPLE_DPIN_MAX_INSTANCES) {
                st = STATUS_INVALID_PARAMETER;
            } else {
                WdfWaitLockAcquire(ctx->Lock, NULL);
                if (ctx->Stopping) {
                    st = STATUS_DEVICE_NOT_READY;
                } else {
                    st = AcioDpInSetActive(&ctx->Ports[localReq.PortIndex],
                                           localReq.DpInIndex,
                                           localReq.Active != 0u ? TRUE : FALSE);
                    if (NT_SUCCESS(st) && ctx->Ports[localReq.PortIndex].DpTunnel.Active) {
                        Usb4DpServiceBwRequests(&ctx->Ports[localReq.PortIndex]);
                    }
                }
                WdfWaitLockRelease(ctx->Lock);
            }
        }
        break;
    }

    case IOCTL_APPLE_USB4_GET_DP_STATUS: {
        APPLE_USB4_DP_STATUS_RESPONSE *resp = NULL;
        st = WdfRequestRetrieveOutputBuffer(Request, sizeof(*resp), (PVOID *)&resp, NULL);
        if (NT_SUCCESS(st)) {
            RtlZeroMemory(resp, sizeof(*resp));
            resp->Version = 1u;
            WdfWaitLockAcquire(ctx->Lock, NULL);
            for (uint32_t p = 0u; p < APPLE_USB4_MAX_PORTS; p++) {
                PAPPLE_USB4_PORT_STATE src = &ctx->Ports[p];
                APPLE_USB4_PORT_DP_STATUS *dst = &resp->Ports[p];
                dst->Present = src->Present ? 1u : 0u;
                if (!src->Present) continue;
                dst->TunnelActive      = src->DpTunnel.Active ? 1u : 0u;
                dst->DpInIndex         = src->DpTunnel.DpInIndex;
                dst->HostDpInPort      = src->DpTunnel.HostDpInPort;
                dst->PeerDpOutPort     = src->DpTunnel.PeerDpOutPort;
                dst->PeerDepth         = src->DpTunnel.PeerDepth;
                dst->BwAllocMode       = src->DpTunnel.BwAllocMode ? 1u : 0u;
                dst->PeerRoute         = src->DpTunnel.PeerRoute;
                dst->HostDpInCount     = src->HostDpInCount;
                dst->PeerDpOutCount    = src->PeerDpOutCount;
                dst->MaxLinkRateMbps   = src->DpTunnel.MaxLinkRateMbps;
                dst->MaxLanes          = src->DpTunnel.MaxLanes;
                dst->HostLocalCap      = src->DpTunnel.HostLocalCap;
                dst->PeerLocalCap      = src->DpTunnel.PeerLocalCap;
                dst->CommonCap         = src->DpTunnel.CommonCap;
                dst->BwGranularityMbps = src->DpTunnel.BwGranularityMbps;
                dst->BwEstimatedUnits  = src->DpTunnel.BwEstimatedUnits;
                dst->BwAllocatedUnits  = src->DpTunnel.BwAllocatedUnits;
                dst->BwRequestsHandled = src->DpTunnel.BwRequestsHandled;
                dst->FailStage         = src->DpTunnel.FailStage;
                dst->LastError         = src->DpTunnel.LastError;
                uint32_t dIdx = src->DpTunnel.DpInIndex;
                if (!ctx->Stopping && src->Powered && src->CioResetDone &&
                    dIdx < NTASI_APPLE_DPIN_MAX_INSTANCES && src->DpInRegs[dIdx] != NULL) {
                    dst->DpinStatus = RegRead32(src->DpInRegs[dIdx], NTASI_APPLE_DPIN_REG_STATUS);
                    dst->DpinCtrl   = RegRead32(src->DpInRegs[dIdx], NTASI_APPLE_DPIN_REG_CTRL);
                    dst->DpinAck    = RegRead32(src->DpInRegs[dIdx], NTASI_APPLE_DPIN_REG_ACK);
                }
            }
            WdfWaitLockRelease(ctx->Lock);
            info = sizeof(*resp);
            st = STATUS_SUCCESS;
        }
        break;
    }

    case IOCTL_APPLE_USB4_DP_DIAG: {
        APPLE_USB4_PORT_REQUEST *req = NULL;
        APPLE_USB4_DP_DIAG *resp = NULL;
        st = WdfRequestRetrieveInputBuffer(Request, sizeof(*req), (PVOID *)&req, NULL);
        if (NT_SUCCESS(st)) {
            APPLE_USB4_PORT_REQUEST localReq = *req;
            st = WdfRequestRetrieveOutputBuffer(Request, sizeof(*resp), (PVOID *)&resp, NULL);
            if (NT_SUCCESS(st)) {
                if (localReq.PortIndex >= APPLE_USB4_MAX_PORTS || !ctx->Ports[localReq.PortIndex].Present) {
                    st = STATUS_INVALID_PARAMETER;
                } else {
                    RtlZeroMemory(resp, sizeof(*resp));
                    resp->Version   = 1u;
                    resp->PortIndex = localReq.PortIndex;
                    resp->Flags     = localReq.Flags;
                    WdfWaitLockAcquire(ctx->Lock, NULL);
                    if (ctx->Stopping) {
                        st = STATUS_DEVICE_NOT_READY;
                    } else {
                        PAPPLE_USB4_PORT_STATE port = &ctx->Ports[localReq.PortIndex];
                        resp->TunnelActive = port->DpTunnel.Active ? 1u : 0u;
                        uint32_t dIdx = port->DpTunnel.DpInIndex;
                        if (port->Powered && port->CioResetDone &&
                            dIdx < NTASI_APPLE_DPIN_MAX_INSTANCES && port->DpInRegs[dIdx] != NULL) {
                            for (uint32_t i = 0u; i < 16u; i++) {
                                resp->DpinRegs[i] = RegRead32(port->DpInRegs[dIdx], i * 4u);
                            }
                        }
                        if (port->NhiActive && port->PeerPresent && !port->PeerIsXDomain) {
                            uint64_t d1Route = (uint64_t)port->HostLanePort;
                            uint16_t hTmu = 0u, pTmu = 0u;
                            BOOLEAN haveHTmu = NT_SUCCESS(Usb4FindSwitchCap(port, 0u, NTASI_USB4_SWITCH_CAP_TMU, &hTmu));
                            BOOLEAN havePTmu = NT_SUCCESS(Usb4FindSwitchCap(port, d1Route, NTASI_USB4_SWITCH_CAP_TMU, &pTmu));
                            if (localReq.Flags == 3u) {
                                struct ntasi_usb4_router_ops rops;
                                rops.read32 = RouterCoreRead32;
                                rops.write32 = RouterCoreWrite32;
                                rops.poll32 = RouterCorePoll32;
                                resp->RouterCfgRc = ntasi_usb4_router_configure(&rops, port, d1Route, 1);
                            }
                            (void)Usb4CfgRead32(port, 0u, NTASI_USB4_CFG_SWITCH, 0, 5u, &resp->HostRouterCs5);
                            (void)Usb4CfgRead32(port, 0u, NTASI_USB4_CFG_SWITCH, 0, 6u, &resp->HostRouterCs6);
                            (void)Usb4CfgRead32(port, d1Route, NTASI_USB4_CFG_SWITCH, 0, 5u, &resp->PeerRouterCs5);
                            (void)Usb4CfgRead32(port, d1Route, NTASI_USB4_CFG_SWITCH, 0, 6u, &resp->PeerRouterCs6);
                            if (haveHTmu) {
                                (void)Usb4CfgRead(port, 0u, NTASI_USB4_CFG_SWITCH, 0, hTmu, 4u, resp->HostTmuCs);
                            }
                            if (havePTmu) {
                                (void)Usb4CfgRead(port, d1Route, NTASI_USB4_CFG_SWITCH, 0, pTmu, 4u, resp->PeerTmuCs);
                                (void)Usb4CfgRead(port, d1Route, NTASI_USB4_CFG_SWITCH, 0,
                                                  (uint16_t)(pTmu + 4u), 4u, resp->PeerTmuOffset);
                            }
                            if (haveHTmu && havePTmu) {
                                (void)Usb4CfgRead(port, 0u, NTASI_USB4_CFG_SWITCH, 0,
                                                  (uint16_t)(hTmu + NTASI_USB4_TMU_RTR_CS_1), 2u, resp->HostTmuLocalTime);
                                (void)Usb4CfgRead(port, d1Route, NTASI_USB4_CFG_SWITCH, 0,
                                                  (uint16_t)(pTmu + NTASI_USB4_TMU_RTR_CS_1), 2u, resp->PeerTmuLocalTime);
                            }
                            if (port->DpTunnel.Active) {
                                uint8_t hAdp = port->DpTunnel.HostDpInPort;
                                uint8_t pLane = port->PeerUpLanePort;
                                uint8_t pOut = port->DpTunnel.PeerDpOutPort;
                                uint64_t pRoute = port->DpTunnel.PeerRoute;
                                uint16_t hHopOff = (uint16_t)(NTASI_USB4_DP_ADP_VIDEO_HOP_ID * 2u);
                                uint16_t pHopOff = (uint16_t)(port->DpTunnel.Plan.video_lane_hop * 2u);
                                for (uint16_t k = 0u; k < 10u; k++) {
                                    (void)Usb4CfgRead32(port, 0u, NTASI_USB4_CFG_PORT, hAdp,
                                                        (uint16_t)(port->DpTunnel.HostDpCap + k), &resp->HostDpCs[k]);
                                    (void)Usb4CfgRead32(port, pRoute, NTASI_USB4_CFG_PORT, pOut,
                                                        (uint16_t)(port->DpTunnel.PeerDpCap + k), &resp->PeerDpCs[k]);
                                }
                                (void)Usb4CfgRead(port, 0u, NTASI_USB4_CFG_HOPS, hAdp, hHopOff, 2u, resp->HostVidHop);
                                (void)Usb4CfgRead(port, d1Route, NTASI_USB4_CFG_HOPS, pLane, pHopOff, 2u, resp->PeerVidHop);
                                /* NEVER overwrite live Valid=1 Space-0 on Apple Host Router (route=0) --
                                 * ACIO RTKit hangs (STATUS_IO_TIMEOUT). Only toggle CounterEnable on
                                 * Peer (d1Route) when explicitly requested:
                                 *   Flags == 2: Peer Lane 1 DP Video Hop (10)
                                 *   Flags == 4: Peer Lane 1 PCIe Hop (9)
                                 *   Flags == 5: Peer Lane 1 USB3 Hop (8) */
                                if (localReq.Flags == 2u || localReq.Flags == 4u || localReq.Flags == 5u) {
                                    uint16_t targetHopOff = pHopOff;
                                    if (localReq.Flags == 4u) targetHopOff = 9u * 2u;
                                    else if (localReq.Flags == 5u) targetHopOff = 8u * 2u;
                                    uint32_t targetHop[2] = { 0u, 0u };
                                    NTSTATUS sTR = Usb4CfgRead(port, d1Route, NTASI_USB4_CFG_HOPS, pLane, targetHopOff, 2u, targetHop);
                                    resp->PeerVidHop[0] = targetHop[0];
                                    resp->PeerVidHop[1] = targetHop[1];
                                    BOOLEAN pEnabled = FALSE;
                                    (void)Usb4CfgRead(port, d1Route, NTASI_USB4_CFG_COUNTERS, pLane, 0u, 3u, resp->PeerPreCnt);
                                    uint32_t zeros[3] = { 0u, 0u, 0u };
                                    resp->CounterClearStatus = (uint32_t)Usb4CfgWrite(port, d1Route, NTASI_USB4_CFG_COUNTERS, pLane, 0u, 3u, zeros);
                                    if (NT_SUCCESS(sTR)) {
                                        uint32_t w[2] = { targetHop[0], (targetHop[1] & ~(0x7FFu << 12)) | (1u << 23) };
                                        NTSTATUS se = Usb4CfgWrite(port, d1Route, NTASI_USB4_CFG_HOPS, pLane, targetHopOff, 2u, w);
                                        resp->CounterEnableStatus[0] = (uint32_t)se;
                                        pEnabled = NT_SUCCESS(se);
                                    } else {
                                        resp->CounterEnableStatus[0] = (uint32_t)sTR;
                                    }
                                    resp->CounterReadStatus[0] = (uint32_t)Usb4CfgRead(port, d1Route, NTASI_USB4_CFG_COUNTERS, pLane, 0u, 3u, resp->PeerVidCnt0);
                                    for (int w = 0; w < 20; w++) {
                                        DelayUs(5000u);
                                        RtkitDrainMailbox(port);
                                        Usb4DrainPendingRx(port);
                                    }
                                    resp->CounterReadStatus[1] = (uint32_t)Usb4CfgRead(port, d1Route, NTASI_USB4_CFG_COUNTERS, pLane, 0u, 3u, resp->PeerVidCnt1);
                                    if (pEnabled) {
                                        resp->CounterEnableStatus[1] = (uint32_t)Usb4CfgWrite(port, d1Route, NTASI_USB4_CFG_HOPS, pLane, targetHopOff, 2u, targetHop);
                                    }
                                }
                            }
                            resp->PdfErrCount = port->PdfErrCount;
                            RtlCopyMemory(resp->PdfErrLog, port->PdfErrLog, sizeof(resp->PdfErrLog));
                        }
                        info = sizeof(*resp);
                        st = STATUS_SUCCESS;
                    }
                    WdfWaitLockRelease(ctx->Lock);
                }
            }
        }
        break;
    }

    default:
        break;
    }

    WdfRequestCompleteWithInformation(Request, st, info);
}

/* -------------------------------------------------------------------------
 * PnP Hardware Resource Mapping & Lifecycle
 * ------------------------------------------------------------------------- */

static volatile uint8_t *MapMmio(PCM_PARTIAL_RESOURCE_DESCRIPTOR Desc, MEMORY_CACHING_TYPE Cache, ULONG *OutLen)
{
    ULONG len = Desc->u.Memory.Length;
    PVOID va = MmMapIoSpaceEx(Desc->u.Memory.Start, len,
                              (Cache == MmCached) ? PAGE_READWRITE : (PAGE_READWRITE | PAGE_NOCACHE));
    if (va && OutLen) {
        *OutLen = len;
    }
    return (volatile uint8_t *)va;
}

static void UnmapWindow(volatile uint8_t **Ptr, ULONG *Len)
{
    if (*Ptr) {
        MmUnmapIoSpace((PVOID)*Ptr, *Len);
        *Ptr = NULL;
        *Len = 0;
    }
}

NTSTATUS AppleUsb4EvtPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
)
{
    UNREFERENCED_PARAMETER(ResourcesRaw);
    PAPPLE_USB4_DEVICE_CONTEXT ctx = AppleUsb4GetContext(Device);

    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    CM_PARTIAL_RESOURCE_DESCRIPTOR memList[5 + APPLE_USB4_MAX_PORTS * 16];
    ULONG memCount = 0;

    for (ULONG i = 0; i < count; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
        if (d->Type == CmResourceTypeMemory && memCount < ARRAYSIZE(memList)) {
            memList[memCount++] = *d;
        }
    }

    if (memCount < 4u) {
        USB4_LOG(DPFLTR_ERROR_LEVEL, "insufficient MMIO resources (%lu)\n", memCount);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    ctx->CioResetBase   = MapMmio(&memList[0], MmNonCached, &ctx->CioResetLen);
    ctx->PmgrCioBase    = MapMmio(&memList[1], MmNonCached, &ctx->PmgrCioLen);
    ctx->PmgrCioSubBase = MapMmio(&memList[2], MmNonCached, &ctx->PmgrCioSubLen);
    ctx->HandoffBase    = (uint8_t *)MapMmio(&memList[3], MmCached, &ctx->HandoffLen);

    if (!ctx->CioResetBase || !ctx->PmgrCioBase || !ctx->PmgrCioSubBase || !ctx->HandoffBase) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    NTSTATUS handoffStatus = ValidateHandoff(ctx);
    if (!NT_SUCCESS(handoffStatus)) {
        USB4_LOG(DPFLTR_ERROR_LEVEL, "AUCT handoff rejected (status=0x%08x)\n", handoffStatus);
        return handoffStatus;
    }

    const APPLE_USB4_SOC_PROFILE *prof = ctx->Profile;
    ULONG idx = 4u;
    if (prof->HasAopGpioInCrs) {
        if (memCount < 5u) {
            USB4_LOG(DPFLTR_ERROR_LEVEL, "%s insufficient shared MMIO resources (%lu)\n",
                     prof->Name, memCount);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        ctx->AopGpioBase = MapMmio(&memList[4], MmNonCached, &ctx->AopGpioLen);
        if (!ctx->AopGpioBase) {
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        idx = 5u;
    }
    APPLE_USB4_IDENTITY machineId;
    RtlZeroMemory(&machineId, sizeof(machineId));
    {
        APPLE_ADT_WIN_MAP adtMap;
        if (AppleAdtWinMapLive(&adtMap)) {
            (void)AppleUsb4QueryAdtIdentity(adtMap.Bytes, adtMap.Size, &machineId);
            AppleAdtWinUnmap(&adtMap);
        }
    }
    AppleUsb4DeriveDomainUuid(&machineId, ctx->ChipId, ctx->BoardId, ctx->LocalDomainUuid);

    ULONG perPortMems = prof->HasAcioV1Layout ? 16u : 14u;

    for (uint32_t p = 0; p < APPLE_USB4_MAX_PORTS; p++) {
        PAPPLE_USB4_PORT_STATE port = &ctx->Ports[p];
        RtlZeroMemory(port, sizeof(*port));
        port->PortIndex = p;
        if ((ctx->GuestPortMask & (1u << p)) == 0) {
            continue;
        }
        if (idx + perPortMems > memCount) {
            USB4_LOG(DPFLTR_ERROR_LEVEL, "port%u missing MMIO windows (idx=%lu need=%lu count=%lu)\n",
                     p, idx, perPortMems, memCount);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        if (prof->HasAcioV1Layout) {
            port->Nhi            = MapMmio(&memList[idx++], MmNonCached, &port->NhiLen);
            port->Pdf            = MapMmio(&memList[idx++], MmNonCached, &port->PdfLen);
            port->Rc             = MapMmio(&memList[idx++], MmNonCached, &port->RcLen);
            port->PcieAdapter    = MapMmio(&memList[idx++], MmNonCached, &port->PcieAdapterLen);
            port->Cpu            = MapMmio(&memList[idx++], MmNonCached, &port->CpuLen);
            port->Mbox           = MapMmio(&memList[idx++], MmNonCached, &port->MboxLen);
            port->Sram           = MapMmio(&memList[idx++], MmNonCached, &port->SramLen);
            port->DartAcio       = MapMmio(&memList[idx++], MmNonCached, &port->DartAcioLen);
            port->ApciecRc       = MapMmio(&memList[idx++], MmNonCached, &port->ApciecRcLen);
            port->ApciecPort0    = MapMmio(&memList[idx++], MmNonCached, &port->ApciecPort0Len);
            port->ApciecFabric   = MapMmio(&memList[idx++], MmNonCached, &port->ApciecFabricLen);
            port->ApciecDebug    = MapMmio(&memList[idx++], MmNonCached, &port->ApciecDebugLen);
            port->ApciecLtssm    = MapMmio(&memList[idx++], MmNonCached, &port->ApciecLtssmLen);
            port->ApciecIntr2Axi = MapMmio(&memList[idx++], MmNonCached, &port->ApciecIntr2AxiLen);
            port->DartApciec     = MapMmio(&memList[idx++], MmNonCached, &port->DartApciecLen);
            port->ApciecEcam     = MapMmio(&memList[idx++], MmNonCached, &port->ApciecEcamLen);
            if (!port->Nhi || !port->Pdf || !port->Rc || !port->Cpu || !port->Mbox ||
                !port->Sram || !port->DartAcio) {
                return STATUS_INSUFFICIENT_RESOURCES;
            }
        } else {
            ULONGLONG nhiPa   = (ULONGLONG)memList[idx + 0u].u.Memory.Start.QuadPart;
            ULONGLONG rcPa    = (ULONGLONG)memList[idx + 1u].u.Memory.Start.QuadPart;
            ULONGLONG port0Pa = (ULONGLONG)memList[idx + 9u].u.Memory.Start.QuadPart;
            ULONGLONG ltssmPa = (ULONGLONG)memList[idx + 11u].u.Memory.Start.QuadPart;
            port->Nhi          = MapMmio(&memList[idx++], MmNonCached, &port->NhiLen);
            port->Rc           = MapMmio(&memList[idx++], MmNonCached, &port->RcLen);
            port->PcieAdapter  = MapMmio(&memList[idx++], MmNonCached, &port->PcieAdapterLen);
            port->RouterApFw   = MapMmio(&memList[idx++], MmNonCached, &port->RouterApFwLen);
            port->Cpu          = MapMmio(&memList[idx++], MmNonCached, &port->CpuLen);
            port->Mbox         = MapMmio(&memList[idx++], MmNonCached, &port->MboxLen);
            port->Sram         = MapMmio(&memList[idx++], MmNonCached, &port->SramLen);
            port->DartAcio     = MapMmio(&memList[idx++], MmNonCached, &port->DartAcioLen);
            port->ApciecRc     = MapMmio(&memList[idx++], MmNonCached, &port->ApciecRcLen);
            port->ApciecPort0  = MapMmio(&memList[idx++], MmNonCached, &port->ApciecPort0Len);
            port->ApciecFabric = MapMmio(&memList[idx++], MmNonCached, &port->ApciecFabricLen);
            port->ApciecLtssm  = MapMmio(&memList[idx++], MmNonCached, &port->ApciecLtssmLen);
            port->DartApciec   = MapMmio(&memList[idx++], MmNonCached, &port->DartApciecLen);
            port->ApciecEcam   = MapMmio(&memList[idx++], MmNonCached, &port->ApciecEcamLen);
            if (!port->Nhi || !port->Rc || !port->Mbox || !port->Sram || !port->DartAcio) {
                return STATUS_INSUFFICIENT_RESOURCES;
            }
            /* T6050 atc{p}-dpin0..3 sit at AcioRcPa + {0x390000, 0x398000, 0x3A8000, 0x3B0000} */
            if (ctx->ChipId == 0x6050u && rcPa != 0ULL && nhiPa == rcPa + 0x440000ULL) {
                for (uint32_t k = 0u; k < NTASI_APPLE_DPIN_MAX_INSTANCES; k++) {
                    uint32_t dpinOff = ntasi_usb4_dp_dpin_mmio_offset(k);
                    if (dpinOff != 0u) {
                        PHYSICAL_ADDRESS dpinPa;
                        dpinPa.QuadPart = (LONGLONG)(rcPa + (ULONGLONG)dpinOff);
                        port->DpInRegs[k] = (volatile uint8_t *)MmMapIoSpaceEx(
                            dpinPa, NTASI_APPLE_DPIN_MMIO_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
                        if (port->DpInRegs[k] != NULL) {
                            port->DpInRegsLen[k] = NTASI_APPLE_DPIN_MMIO_SIZE;
                        }
                    }
                }
            }
            /* T6050 apciec Intr2AXI (+0x8000) & Debug (+0x40000) relative to Port0 (+0x20000) */
            if (ctx->ChipId == 0x6050u && port0Pa != 0ULL && ltssmPa == port0Pa + 0xC000ULL) {
                PHYSICAL_ADDRESS intrPa;
                intrPa.QuadPart = (LONGLONG)(port0Pa + 0x8000ULL);
                port->ApciecIntr2Axi = (volatile uint8_t *)MmMapIoSpaceEx(
                    intrPa, 0x4000u, PAGE_READWRITE | PAGE_NOCACHE);
                if (port->ApciecIntr2Axi != NULL) {
                    port->ApciecIntr2AxiLen = 0x4000u;
                }
                PHYSICAL_ADDRESS dbgPa;
                dbgPa.QuadPart = (LONGLONG)(port0Pa + 0x40000ULL);
                port->ApciecDebug = (volatile uint8_t *)MmMapIoSpaceEx(
                    dbgPa, 0x4000u, PAGE_READWRITE | PAGE_NOCACHE);
                if (port->ApciecDebug != NULL) {
                    port->ApciecDebugLen = 0x4000u;
                }
            }
        }
        port->Present        = TRUE;
        port->ProxyUsb4Only  = ((ctx->ProxyUsb4PortMask & (1u << p)) != 0) ? TRUE : FALSE;
        port->State          = APPLE_USB4_STATE_OFF;
        port->LocalTxHop     = TBIP_LOCAL_TX_HOP;
        port->XDomainPropGen = 1u;
        RtlCopyMemory(port->LocalDomainUuid, ctx->LocalDomainUuid, sizeof(port->LocalDomainUuid));
        /* Share one unique per-machine locally-administered MAC across all ports
         * so the single AppleUsb4Net NDIS adapter matches TBIP_LOGIN_RESPONSE on
         * any port while remaining unique per Mac. */
        AppleUsb4DerivePortMac(&machineId, ctx->ChipId, ctx->BoardId, 0u, port->LocalMac);
        KeInitializeSpinLock(&port->DataTxLock);
        KeInitializeSpinLock(&port->DataRxLock);
    }

    if (ctx->DisplayStateHandle == NULL) {
        NTSTATUS pwrSt = PoRegisterPowerSettingCallback(
            WdfDeviceWdmGetDeviceObject(Device),
            &kUsb4GuidConsoleDisplayState,
            AppleUsb4DisplayStateCallback,
            ctx,
            &ctx->DisplayStateHandle);
        if (!NT_SUCCESS(pwrSt))
            ctx->DisplayStateHandle = NULL;
    }

    USB4_LOG(DPFLTR_INFO_LEVEL, "PrepareHardware OK: chip=0x%x board=0x%x guest_mask=0x%x proxy_usb4=0x%x secs=%u\n",
             ctx->ChipId, ctx->BoardId, ctx->GuestPortMask, ctx->ProxyUsb4PortMask, ctx->HandoffSections);
    return STATUS_SUCCESS;
}

NTSTATUS AppleUsb4EvtReleaseHardware(WDFDEVICE Device, WDFCMRESLIST ResourcesTranslated)
{
    UNREFERENCED_PARAMETER(ResourcesTranslated);
    PAPPLE_USB4_DEVICE_CONTEXT ctx = AppleUsb4GetContext(Device);

    if (ctx->DisplayStateHandle != NULL) {
        PoUnregisterPowerSettingCallback(ctx->DisplayStateHandle);
        ctx->DisplayStateHandle = NULL;
    }

    WdfWaitLockAcquire(ctx->Lock, NULL);
    for (uint32_t p = 0; p < APPLE_USB4_MAX_PORTS; p++) {
        PAPPLE_USB4_PORT_STATE port = &ctx->Ports[p];
        if (port->Present) {
            AcioStopPort(ctx, port);
            AcioDartFree(port);
            port->DartApciecStrictReady = FALSE;
            RtlZeroMemory(&port->DartApciecStrictDomain, sizeof(port->DartApciecStrictDomain));
        }
        UnmapWindow(&port->Nhi, &port->NhiLen);
        UnmapWindow(&port->Pdf, &port->PdfLen);
        UnmapWindow(&port->Rc, &port->RcLen);
        UnmapWindow(&port->PcieAdapter, &port->PcieAdapterLen);
        UnmapWindow(&port->RouterApFw, &port->RouterApFwLen);
        UnmapWindow(&port->Cpu, &port->CpuLen);
        UnmapWindow(&port->Mbox, &port->MboxLen);
        UnmapWindow(&port->Sram, &port->SramLen);
        UnmapWindow(&port->DartAcio, &port->DartAcioLen);
        UnmapWindow(&port->ApciecRc, &port->ApciecRcLen);
        UnmapWindow(&port->ApciecPort0, &port->ApciecPort0Len);
        UnmapWindow(&port->ApciecFabric, &port->ApciecFabricLen);
        UnmapWindow(&port->ApciecDebug, &port->ApciecDebugLen);
        UnmapWindow(&port->ApciecLtssm, &port->ApciecLtssmLen);
        UnmapWindow(&port->ApciecIntr2Axi, &port->ApciecIntr2AxiLen);
        UnmapWindow(&port->DartApciec, &port->DartApciecLen);
        UnmapWindow(&port->ApciecEcam, &port->ApciecEcamLen);
        for (uint32_t k = 0u; k < NTASI_APPLE_DPIN_MAX_INSTANCES; k++) {
            UnmapWindow(&port->DpInRegs[k], &port->DpInRegsLen[k]);
        }
        port->Present = FALSE;
    }

    UnmapWindow(&ctx->CioResetBase, &ctx->CioResetLen);
    UnmapWindow(&ctx->PmgrCioBase, &ctx->PmgrCioLen);
    UnmapWindow(&ctx->PmgrCioSubBase, &ctx->PmgrCioSubLen);
    UnmapWindow(&ctx->AopGpioBase, &ctx->AopGpioLen);
    DartSlabPoolFreeAll(&ctx->DartPool);
    ctx->SharedIdentityReady = FALSE;
    RtlZeroMemory(&ctx->SharedIdentityDomain, sizeof(ctx->SharedIdentityDomain));
    if (ctx->HandoffBase) {
        MmUnmapIoSpace(ctx->HandoffBase, ctx->HandoffLen);
        ctx->HandoffBase = NULL;
        ctx->HandoffLen = 0;
    }
    WdfWaitLockRelease(ctx->Lock);
    return STATUS_SUCCESS;
}

static BOOLEAN Usb4PortLostPowerLocked(PAPPLE_USB4_DEVICE_CONTEXT Ctx, PAPPLE_USB4_PORT_STATE Port)
{
    if (Ctx->PmgrCioBase != NULL && Ctx->Profile != NULL && Port->PortIndex < APPLE_USB4_MAX_PORTS) {
        ULONG off;
        if (Ctx->Profile->IsT6050Pmgr) {
            off = kT6050PmgrCioOff[Port->PortIndex];
        } else {
            uint32_t slot = Ctx->Profile->PmgrPortSlot[Port->PortIndex];
            off = slot * Ctx->Profile->PmgrPortStride + Ctx->Profile->PmgrCioSubOff;
        }
        if (off + sizeof(uint32_t) <= Ctx->PmgrCioLen) {
            uint32_t ps = RegRead32(Ctx->PmgrCioBase, off);
            if ((ps & PMGR_PS_ACTUAL_MASK) != (PMGR_PS_ACTIVE << PMGR_PS_ACTUAL_SHIFT))
                return TRUE;
        }
    }
    /* On ACIO v1 (T6030/T6031), CIO_RESET starts M3 with MxWrap CPU_CTRL == 0,
     * so checking CPU_CTRL_RUN would always false-positive on warm S0ix. */
    if (Ctx->Profile != NULL && !Ctx->Profile->HasAcioV1Layout &&
        Port->Cpu != NULL && Port->CpuLen >= APPLE_MXWRAP_CPU_CTRL + sizeof(uint32_t)) {
        if ((RegRead32(Port->Cpu, APPLE_MXWRAP_CPU_CTRL) & APPLE_MXWRAP_CPU_CTRL_RUN) == 0u)
            return TRUE;
    }
    return FALSE;
}

NTSTATUS AppleUsb4EvtD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    PAPPLE_USB4_DEVICE_CONTEXT ctx = AppleUsb4GetContext(Device);

    if (PreviousState == WdfPowerDeviceD3) {
        WdfWaitLockAcquire(ctx->Lock, NULL);
        for (uint32_t p = 0; p < APPLE_USB4_MAX_PORTS; p++) {
            PAPPLE_USB4_PORT_STATE port = &ctx->Ports[p];
            if (port->Present && port->State != APPLE_USB4_STATE_OFF &&
                Usb4PortLostPowerLocked(ctx, port)) {
                /* Cold power loss (e.g. hybrid sleep / Fast Startup) after warm D3:
                 * PMGR_CIO is already off, so clear hardware-live flags before
                 * AcioStopPort so it fences Ring 1 locks and resets software
                 * state without touching unclocked DART/NHI/RC/Mbox MMIO. */
                InterlockedExchange(&port->ApciecIrqActive, 0);
                port->Powered = FALSE;
                port->CioResetDone = FALSE;
                port->CpuRunning = FALSE;
                port->NhiActive = FALSE;
                port->RtkitActive = FALSE;
                port->DartActive = FALSE;
                port->DartApciecState.Active = FALSE;
                AcioStopPort(ctx, port);
            }
        }
        WdfWaitLockRelease(ctx->Lock);
    }

    if (ctx->Profile != NULL && ctx->Profile->HoldLstxFromProbe) {
        WdfWaitLockAcquire(ctx->Lock, NULL);
        for (uint32_t p = 0; p < APPLE_USB4_MAX_PORTS; p++) {
            PAPPLE_USB4_PORT_STATE port = &ctx->Ports[p];
            if (port->Present && port->State == APPLE_USB4_STATE_OFF) {
                AcioLstxSetMux(ctx, p, FALSE, FALSE, NULL, NULL);
            }
        }
        WdfWaitLockRelease(ctx->Lock);
    }

    ctx->Stopping = FALSE;
    if (ctx->PollWorkItem) {
        WdfWorkItemEnqueue(ctx->PollWorkItem);
    } else if (ctx->PollTimer && InterlockedCompareExchange(&ctx->DisplayOff, 0, 0) == 0) {
        WdfTimerStart(ctx->PollTimer, WDF_REL_TIMEOUT_IN_MS(APPLE_USB4_POLL_FAST_MS));
    }
    return STATUS_SUCCESS;
}

NTSTATUS AppleUsb4EvtD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState)
{
    PAPPLE_USB4_DEVICE_CONTEXT ctx = AppleUsb4GetContext(Device);
    ctx->Stopping = TRUE;
    KeMemoryBarrier();
    if (ctx->PollTimer) {
        WdfTimerStop(ctx->PollTimer, TRUE);
    }
    if (ctx->PollWorkItem) {
        WdfWorkItemFlush(ctx->PollWorkItem);
    }
    /* Re-stop after flushing PollWorkItem in case a racing work item re-armed
     * the one-shot timer immediately before observing ctx->Stopping = TRUE. */
    if (ctx->PollTimer) {
        WdfTimerStop(ctx->PollTimer, TRUE);
    }
    /* Taking Lock also fences any hardware IOCTL already past its Stopping check. */
    WdfWaitLockAcquire(ctx->Lock, NULL);
    POWER_ACTION powerAction = WdfDeviceGetSystemPowerAction(Device);
    BOOLEAN isSystemPowerDown =
        (powerAction == PowerActionHibernate ||
         powerAction == PowerActionShutdown ||
         powerAction == PowerActionShutdownReset ||
         powerAction == PowerActionShutdownOff) ? TRUE : FALSE;
    if (TargetState == WdfPowerDeviceD3Final ||
        (TargetState == WdfPowerDeviceD3 &&
         (powerAction == PowerActionHibernate ||
          powerAction == PowerActionShutdownOff))) {
        /* Hibernate (S4), Fast Startup, or final disable/remove (D3Final):
         * stop ACIO cleanly under Lock while hardware is still powered (README U1-U3).
         * Warm S0ix preserves live tunnels. On system shutdown/restart/hibernate,
         * keep any port with an active tunneled PCIe hierarchy powered so sibling
         * PCIe children (e.g. stornvme.sys on a TB4 NVMe) finish BAR shutdown
         * before PSCI SYSTEM_OFF/SYSTEM_RESET without an SError; cold S4/Fast
         * Startup resume resets software state in D0Entry via Usb4PortLostPowerLocked(). */
        for (uint32_t p = 0; p < APPLE_USB4_MAX_PORTS; p++) {
            PAPPLE_USB4_PORT_STATE port = &ctx->Ports[p];
            if (!port->Present || port->State == APPLE_USB4_STATE_OFF) {
                continue;
            }
            BOOLEAN hasLivePcie =
                (port->PcieTunnelActive != 0u ||
                 port->PcieLinkUp != 0u ||
                 port->PcieEnum.EndpointCount > 0u ||
                 port->DartApciecState.Active != 0u) ? TRUE : FALSE;
            if (isSystemPowerDown && hasLivePcie) {
                USB4_LOG(DPFLTR_INFO_LEVEL,
                         "D0Exit: preserving port%u active PCIe tunnel for powerAction=%u\n",
                         p, (unsigned)powerAction);
                continue;
            }
            AcioStopPort(ctx, port);
        }
    }
    WdfWaitLockRelease(ctx->Lock);
    return STATUS_SUCCESS;
}

NTSTATUS AppleUsb4EvtDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = AppleUsb4EvtPrepareHardware;
    pnp.EvtDeviceReleaseHardware = AppleUsb4EvtReleaseHardware;
    pnp.EvtDeviceD0Entry = AppleUsb4EvtD0Entry;
    pnp.EvtDeviceD0Exit = AppleUsb4EvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    UNICODE_STRING devName;
    RtlInitUnicodeString(&devName, APPLE_USB4_DEVICE_NAME);
    NTSTATUS st = WdfDeviceInitAssignName(DeviceInit, &devName);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, APPLE_USB4_DEVICE_CONTEXT);
    WDFDEVICE device = NULL;
    st = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    PAPPLE_USB4_DEVICE_CONTEXT ctx = AppleUsb4GetContext(device);
    RtlZeroMemory(ctx, sizeof(*ctx));
    ctx->Stopping = TRUE; /* no hardware IOCTLs before the first D0Entry (README U5) */
    ctx->Device = device;

    UNICODE_STRING dosName;
    RtlInitUnicodeString(&dosName, APPLE_USB4_DOS_DEVICE_NAME);
    st = WdfDeviceCreateSymbolicLink(device, &dosName);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    WDF_OBJECT_ATTRIBUTES lockAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&lockAttrs);
    lockAttrs.ParentObject = device;
    st = WdfWaitLockCreate(&lockAttrs, &ctx->Lock);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    WDF_WORKITEM_CONFIG wiCfg;
    WDF_WORKITEM_CONFIG_INIT(&wiCfg, AppleUsb4EvtPollWorkItem);
    WDF_OBJECT_ATTRIBUTES wiAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&wiAttrs);
    wiAttrs.ParentObject = device;
    st = WdfWorkItemCreate(&wiCfg, &wiAttrs, &ctx->PollWorkItem);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    WDF_TIMER_CONFIG tmrCfg;
    WDF_TIMER_CONFIG_INIT(&tmrCfg, AppleUsb4EvtPollTimer);
    tmrCfg.TolerableDelay = APPLE_USB4_POLL_COALESCE_MS;
    WDF_OBJECT_ATTRIBUTES tmrAttrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&tmrAttrs);
    tmrAttrs.ParentObject = device;
    st = WdfTimerCreate(&tmrCfg, &tmrAttrs, &ctx->PollTimer);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    /* Polled RTKit/NHI/DART bring-up: leave ACPI interrupts masked to prevent level-high
     * IRQ storms on acio-cpu0 mailbox during RTKit boot or before dart-acio0 is clocked. */

    WDF_IO_QUEUE_CONFIG qCfg;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qCfg, WdfIoQueueDispatchSequential);
    qCfg.EvtIoDeviceControl = AppleUsb4EvtIoDeviceControl;
    /* Not power-managed: AppleTypeC sends QUIESCE synchronously and must not
     * wait on a held request while this device is in D3 (README U4/U5). */
    qCfg.PowerManaged = WdfFalse;
    st = WdfIoQueueCreate(device, &qCfg, WDF_NO_OBJECT_ATTRIBUTES, NULL);
    return st;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG cfg;
    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);
    WDF_DRIVER_CONFIG_INIT(&cfg, AppleUsb4EvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}
