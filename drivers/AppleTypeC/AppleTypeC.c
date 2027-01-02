/* SPDX-License-Identifier: MIT */
/*
 * AppleTypeC.sys - Multi-SoC Apple Silicon USB-C PD (Ace3 over SPMI),
 * ATCPHY (USB 2.0 / USB 3.0 5G / USB 3.1 Gen 2 10G / USB4 40G), and PIPEHANDLER driver.
 *
 * Binds \_SB.TYPC (ACPI\AURA8158, ACPI\AURA6038, etc.) published dynamically by Mu.
 * Zero proprietary tunables are compiled into this driver: every ATCPHY/USB2/DWC3
 * tunable is loaded at runtime from Mu's CRC32-verified 'AUCT' EfiReservedMemoryType
 * handoff table extracted from live iBoot ADT.
 *
 * Strict host-proxy safety: only guest-owned ports listed in Hdr.GuestPortMask are
 * ever touched on SPMI or ATCPHY; Aura's debug proxy port is never accessed.
 */

#include "AppleTypeC.h"
#include "AppleTypeCProfileCore.h"
#include "../../common/adt/AppleAdtWin.h"
#include "AppleTypeCDpT8142.h"
#include "AppleTypeCLinkLoss.h"
#include "AppleTypeCUsb2Core.h"
#include "AppleTypeCT6050Phy.h"
#include "../AppleUsb4/AppleUsb4Ioctl.h"
#include "../../common/smc/AppleSmcClient.h"

/* Apple GPIO pin register bits (matching Aura adt_gpio.h) */
#define TYPEC_GPIO_PIN_DATA      (1u << 0)
#define TYPEC_GPIO_PIN_MODE_MASK (7u << 1)
#define TYPEC_GPIO_PIN_MODE_OUT  (1u << 1)
#define TYPEC_GPIO_PIN_PERIPH    (3u << 5)
#define TYPEC_GPIO_PIN_INPUT_EN  (1u << 9)

#define TYPEC_LOG(_lvl, _fmt, ...) \
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, (_lvl), "AppleTypeC: " _fmt, ##__VA_ARGS__)

/* Aura hypervisor capability query + proxy USB2 hotplug HVC ABI (hv.h) */
#define AURA_FB_SHADOW_CTL_MAGIC            0x4155524146424354ULL /* "AURAFBCT" */
#define AURA_FB_SHADOW_CTL_QUERY_CAPS       3ULL
#define AURA_CAP_VALID                      (1ULL << 63)
#define AURA_CAP_USB_PROXY_CTL              (1ULL << 3)

#define AURA_USB_PROXY_CTL_MAGIC            0x4155524155534250ULL /* "AURAUSBP" */
#define AURA_USB_PROXY_CTL_REATTACH         1ULL
#define AURA_USB_PROXY_CTL_REATTACH_UNSEEN  2ULL
#define AURA_USB_PROXY_CTL_DETACH           3ULL
#define AURA_USB_PROXY_CTL_PAUSE            4ULL

static BOOLEAN QueryAuraUsbProxyCtlCap(void) {
#if defined(_M_ARM64) || defined(__aarch64__)
    register ULONG64 x0 __asm__("x0") = AURA_FB_SHADOW_CTL_MAGIC;
    register ULONG64 x1 __asm__("x1") = AURA_FB_SHADOW_CTL_QUERY_CAPS;
    __asm__ __volatile__("hvc #0" : "+r"(x0) : "r"(x1) : "memory");
    return ((x0 & (AURA_CAP_VALID | AURA_CAP_USB_PROXY_CTL)) ==
            (AURA_CAP_VALID | AURA_CAP_USB_PROXY_CTL)) ? TRUE : FALSE;
#else
    return FALSE;
#endif
}

static void NotifyAuraUsbProxyCtl(PAPPLE_TYPEC_DEVICE_CONTEXT Ctx, ULONG64 Action) {
    if (!Ctx->AuraUsbProxyCtlSupported) {
        return;
    }
#if defined(_M_ARM64) || defined(__aarch64__)
    register ULONG64 x0 __asm__("x0") = AURA_USB_PROXY_CTL_MAGIC;
    register ULONG64 x1 __asm__("x1") = Action;
    __asm__ __volatile__("hvc #0" : "+r"(x0) : "r"(x1) : "memory");
#else
    UNREFERENCED_PARAMETER(Action);
#endif
}

/* {6fe69556-704a-47a0-8f24-c28d936fda47} GUID_CONSOLE_DISPLAY_STATE */
static const GUID kTypecGuidConsoleDisplayState = {
    0x6fe69556, 0x704a, 0x47a0,
    { 0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47 }
};

static NTSTATUS
AppleTypeCDisplayStateCallback(
    _In_ LPCGUID SettingGuid,
    _In_reads_bytes_(ValueLength) PVOID Value,
    _In_ ULONG ValueLength,
    _Inout_opt_ PVOID Context
    )
{
    PAPPLE_TYPEC_DEVICE_CONTEXT ctx = (PAPPLE_TYPEC_DEVICE_CONTEXT)Context;
    ULONG state;
    LONG off;
    LONG prev;

    if (ctx == NULL || SettingGuid == NULL || Value == NULL || ValueLength < sizeof(ULONG))
        return STATUS_SUCCESS;
    if (!RtlEqualMemory(SettingGuid, &kTypecGuidConsoleDisplayState, sizeof(GUID)))
        return STATUS_SUCCESS;

    state = *(const ULONG *)Value;
    off = (state == 0u) ? 1 : 0;
    prev = InterlockedExchange(&ctx->DisplayOff, off);
    if (off != 0) {
        if (ctx->PollTimer != NULL)
            WdfTimerStop(ctx->PollTimer, FALSE);
    } else if (prev != 0 && !ctx->Stopping && ctx->PollTimer != NULL) {
        InterlockedExchange(&ctx->ForceFullPoll, 1);
        WdfTimerStart(ctx->PollTimer, WDF_REL_TIMEOUT_IN_MS(25));
    }
    return STATUS_SUCCESS;
}

/* Synchronously quiesce AppleUsb4 (\Device\AppleUsb4) before powering off ATCPHY.
 * Matches Linux tipd/core.c:819-822: ACIO must be shut down before ATCPHY power-off
 * or mode teardown to prevent fabric hangs on T8142. Must be called without Ctx->Lock. */
static void NotifyUsb4Quiesce(uint32_t PortIndex)
{
    UNICODE_STRING devName;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE hFile = NULL;

    RtlInitUnicodeString(&devName, APPLE_USB4_DEVICE_NAME);
    InitializeObjectAttributes(&oa, &devName, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    NTSTATUS st = ZwCreateFile(&hFile, GENERIC_READ | GENERIC_WRITE, &oa, &iosb, NULL,
                               FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
    if (!NT_SUCCESS(st)) {
        return;
    }

    APPLE_USB4_PORT_REQUEST req;
    req.PortIndex = PortIndex;
    req.CableInfoOverride = 0;
    (void)ZwDeviceIoControlFile(hFile, NULL, NULL, NULL, &iosb,
                                IOCTL_APPLE_USB4_QUIESCE,
                                &req, sizeof(req), NULL, 0);
    ZwClose(hFile);
}

/* -------------------------------------------------------------------------
 * Hardware register definitions (verified against Linux atc.c & Aura spmi.c)
 * ------------------------------------------------------------------------- */

/* Apple Gen 3 (T6031 nub-spmi-a0/a1) & Gen 4 (T8142 nub-spmi-a0) SPMI */
#define SPMI_GEN3_STATUS            0x000u
#define SPMI_GEN3_CMD               0x004u
#define SPMI_GEN3_REPLY             0x008u
#define SPMI_GEN3_STATUS_RX_EMPTY   (1u << 24)
#define SPMI_GEN3_STATUS_TX_EMPTY   (1u << 8)

#define SPMI_GEN4_STATUS            0x200u
#define SPMI_GEN4_CMD               0x210u
#define SPMI_GEN4_REPLY             0x220u
#define SPMI_STATUS_RX_EMPTY        (1u << 30)
#define SPMI_STATUS_TX_EMPTY        (1u << 14)
#define SPMI_CMD_ACTIVE             (1u << 15)
#define SPMI_REPLY_ACK              (1u << 15)

#define SPMI_OPC_EXT_WRITE          0x00u
#define SPMI_OPC_WAKEUP             0x13u
#define SPMI_OPC_EXT_READ           0x20u
#define SPMI_OPC_ZERO_WRITE         0x80u

/* Ace3 (sn201202x) SPMI indirect register bridge */
#define ACE3_SPMI_REG_SELECT        0x00u
#define ACE3_SPMI_REG_SIZE          0x1Fu
#define ACE3_SPMI_REG_DATA          0x20u
#define ACE3_SPMI_SELECT_TRIG       0x80u

/* Ace3 / TPS6598x registers */
#define ACE3_REG_MODE               0x03u
#define ACE3_REG_CMD1               0x08u
#define ACE3_REG_DATA1              0x09u
#define ACE3_REG_INT_EVENT1         0x14u
#define ACE3_REG_INT_MASK1          0x16u
#define ACE3_REG_INT_CLEAR1         0x18u
#define ACE3_REG_STATUS             0x1Au
#define ACE3_REG_POWER_STATE        0x20u
#define ACE3_REG_BOOT_STATUS        0x2Du
#define ACE3_REG_ACTIVE_PDO         0x34u
#define ACE3_REG_ACTIVE_RDO         0x35u
#define ACE3_REG_POWER_STATUS       0x3Fu
#define ACE3_REG_PD_STATUS          0x40u
#define ACE3_REG_RX_ID_SOP          0x48u
#define ACE3_REG_DATA_STATUS        0x5Fu
#define ACE3_CMD_INVALID            0x444D4321u /* "!CMD" */

/* Ace3 STATUS (0x1A) bits */
#define ACE3_STATUS_PLUG_PRESENT    (1u << 0)
#define ACE3_STATUS_PLUG_FLIPPED    (1u << 4)
#define ACE3_STATUS_PORT_ROLE_SRC   (1u << 5)
#define ACE3_STATUS_DATA_ROLE_DFP   (1u << 6)
#define ACE3_STATUS_USB_HOST_MASK   (3u << 22)

/* Ace3 DATA_STATUS (0x5F) bits (sn201202x / cd321x layout) */
#define ACE3_DS_DATA_CONN           (1u << 0)
#define ACE3_DS_CONN_ORIENTATION    (1u << 1)
#define ACE3_DS_USB2_CONN           (1u << 4)
#define ACE3_DS_USB3_CONN           (1u << 5)
#define ACE3_DS_USB3_SPEED_GEN2     (1u << 6)
#define ACE3_DS_DP_CONN             (1u << 8)
#define ACE3_DS_HPD_LEVEL           (1u << 15)
#define ACE3_DS_TBT_CONN            (1u << 16)
#define ACE3_DS_USB4_CONN           (1u << 23)
#define ACE3_DS_CABLE_SPEED_SHIFT   25u
#define ACE3_DS_CABLE_SPEED_MASK    (7u << 25)

/* T8142 (ATCPHY_GENERATION_T8122) core registers (base 0x403000000 + p*0x8000000) */
#define ACIOPHY_CFG0                0x00008u
#define ACIOPHY_CFG0_COMMON_BIG     (1u << 0)
#define ACIOPHY_CFG0_COMMON_BIG_OV  (1u << 1)
#define ACIOPHY_CFG0_COMMON_SMALL   (1u << 2)
#define ACIOPHY_CFG0_COMMON_SMALL_OV (1u << 3)
#define ACIOPHY_CFG0_COMMON_CLAMP   (1u << 4)
#define ACIOPHY_CFG0_COMMON_CLAMP_OV (1u << 5)

#define ACIOPHY_LANE_MODE_T8122     0x00060u
#define ACIOPHY_CROSSBAR_T8122      0x00064u
#define ACIOPHY_CROSSBAR_USB4       0x00u
#define ACIOPHY_CROSSBAR_USB4_SWAP  0x01u
#define ACIOPHY_CROSSBAR_OFF        0x0Au
#define ACIOPHY_CROSSBAR_USB3_DP    (0x10u | (0x008u << 5))
#define ACIOPHY_CROSSBAR_USB3_SWAP  (0x11u | (0x008u << 5))
#define ACIOPHY_CROSSBAR_DP         (0x14u | (0x100u << 5) | (1u << 17))
#define ACIOPHY_CROSSBAR_DP_SWAP    (0x14u | (0x008u << 5))

#define AUS_COMMON_DIG_RCAL1        0x00804u
#define AUS_COMMON_DIG_RCAL1_DONE   (1u << 0)
#define AUS_COMMON_SHIM_BIAS        0x00A00u
#define AUS_COMMON_SHIM_BGBIAS_OV   (1u << 1)

/* T8122/T8142 USB3 host BIST registers (Linux atc.c:1477-1567) */
#define ACIOPHY_BIST_CFG1           0x17000u
#define ACIOPHY_BIST_CFG1_CLK_EN    (1u << 0)
#define ACIOPHY_BIST_CFG1_USB_EN    (1u << 2)
#define ACIOPHY_BIST_CFG2           0x17004u
#define ACIOPHY_BIST_CFG2_STAT_RE   (1u << 2)
#define ACIOPHY_BIST_STATUS2        0x17080u
#define ACIOPHY_BIST_STATUS2_LN0    (1u << 7)
#define ACIOPHY_BIST_OV1            0x17088u
#define ACIOPHY_BIST_OV1_RESET_N    0x00100000u
#define ACIOPHY_BIST_OV1_PD_SHIFT   25u
#define ACIOPHY_BIST_OV1_PD_MASK    (3u << 25)
#define ACIOPHY_BIST_OV2            0x1708Cu
#define ACIOPHY_BIST_OV2_RESET_N    0x200u
#define ACIOPHY_BIST_OV2_PD         0x020u

#define ATCPHY_POWER_CTRL           0x20000u
#define ATCPHY_POWER_SLEEP_SMALL    (1u << 0)
#define ATCPHY_POWER_SLEEP_BIG      (1u << 1)
#define ATCPHY_POWER_CLAMP_EN       (1u << 2)
#define ATCPHY_POWER_APB_RESET_N    (1u << 3)
#define ATCPHY_POWER_PHY_RESET_N    (1u << 4)
#define ATCPHY_POWER_STAT           0x20004u
#define ATCPHY_MISC                 0x20008u
#define ATCPHY_MISC_RESET_N         (1u << 0)

/* T8142 PIPEHANDLER registers (0x402A84000 + p*0x8000000) */
#define PIPE_OVERRIDE               0x00u
#define PIPE_OVERRIDE_RXVALID       (1u << 0)
#define PIPE_OVERRIDE_RXDETECT      (1u << 2)
#define PIPE_OVERRIDE_VALUES        0x04u
#define PIPE_OVERRIDE_VAL_RXDET0    (1u << 1)
#define PIPE_OVERRIDE_VAL_RXDET1    (1u << 2)
#define PIPE_MUX_CTRL               0x0Cu
#define PIPE_MUX_CLK_MASK_T8122     0x38u
#define PIPE_MUX_CLK_SHIFT_T8122    3u
#define PIPE_MUX_DATA_MASK_T8122    0x07u
#define PIPE_MUX_CLK_MASK_T8142     0x70u
#define PIPE_MUX_CLK_SHIFT_T8142    4u
#define PIPE_MUX_DATA_MASK_T8142    0x03u
#define PIPE_MUX_CLK_OFF            0u
#define PIPE_MUX_CLK_USB3           1u
#define PIPE_MUX_CLK_USB4           2u
#define PIPE_MUX_CLK_DUMMY          4u
#define PIPE_MUX_DATA_USB3          0u
#define PIPE_MUX_DATA_USB4          1u
#define PIPE_MUX_DATA_DUMMY         2u
#define PIPE_LOCK_REQ               0x10u
#define PIPE_LOCK_ACK               0x14u
#define PIPE_LOCK_EN                (1u << 0)
#define PIPE_AON_GEN                0x1Cu
#define PIPE_AON_GEN_DWC3_RESET_N   (1u << 0)
#define PIPE_AON_GEN_DWC3_CLAMP_EN  (1u << 4)
#define PIPE_NONSELECTED_OVERRIDE   0x20u
#define PIPE_NSO_NATIVE_PD_MASK     0x0Fu
#define PIPE_NSO_NATIVE_RESET       (1u << 12)
#define PIPE_NSO_DUMMY_PHY_EN       (1u << 15)
#define PIPE_NSO_BOOT_HOLD          (1u << 16)

/* DWC3 global page offsets (usb-drd{p} reg[0] + 0xC000) */
#define DWC3_GLBL_PAGE_OFF          0xC000ULL
#define DWC3_GLBL_PAGE_LEN          0x1000u
#define DWC3_GLBL_GCTL_OFF          0x110u
#define DWC3_GLBL_GSNPSID_OFF       0x120u
#define DWC3_GLBL_GUSB3PIPECTL_OFF  0x2C0u
#define DWC3_GCTL_PRTCAP_MASK       (3u << 12)
#define DWC3_GCTL_PRTCAP_HOST       (1u << 12)
#define DWC3_GUSB3PIPECTL_PHYSOFTRST (1u << 31)

/* USB2PHY registers (0x402A90000 + p*0x8000000) */
#define USB2PHY_USBCTL              0x00u
#define USB2PHY_USBCTL_RUN          2u
#define USB2PHY_USBCTL_ISOLATION    4u
#define USB2PHY_CTL                 0x04u
#define USB2PHY_CTL_RESET           (1u << 0)
#define USB2PHY_CTL_PORT_RESET      (1u << 1)
#define USB2PHY_CTL_APB_RESET_N     (1u << 2)
#define USB2PHY_CTL_SIDDQ           (1u << 3)
#define USB2PHY_SIG                 0x08u
/* Bits 0-3: VBUSDET_FORCE_VAL, VBUSDET_FORCE_EN, VBUSVLDEXT_FORCE_VAL, VBUSVLDEXT_FORCE_EN
 * (Linux drivers/phy/apple/atc.c). Host mode forces all four unless the SoC profile says
 * otherwise (Usb2HostVbusForce). */
#define USB2PHY_SIG_VBUS            0x0Fu
#define USB2PHY_SIG_HOST            (7u << 12)
/* Linux drivers/phy/apple/atc.c:558: T8132 relocates USB2PHY_SIG_HOST to bits [6:4]. */
#define USB2PHY_SIG_HOST_T8132      (7u << 4)
#define USB2PHY_MISCTUNE            0x1Cu
#define USB2PHY_MISCTUNE_CLK_GATES  ((1u << 29) | (1u << 30))

/* Declarative SoC profiles (selected at runtime from AUCT handoff ChipId).
 * MagSafe 3 (USID 0x06) and any Aura proxy port are excluded via GuestPortMask. */
static const APPLE_TYPEC_SOC_PROFILE kTypecProfileT8142 = {
    .ChipId              = 0x8142u,
    .Name                = "T8142 (Apple M5)",
    .SpmiStatusOff       = SPMI_GEN4_STATUS,
    .SpmiCmdOff          = SPMI_GEN4_CMD,
    .SpmiReplyOff        = SPMI_GEN4_REPLY,
    .SpmiRxEmptyMask     = SPMI_STATUS_RX_EMPTY,
    .SpmiTxEmptyMask     = SPMI_STATUS_TX_EMPTY,
    .SpmiBusCount        = 1u,
    .PipeMuxClkMask      = PIPE_MUX_CLK_MASK_T8142,
    .PipeMuxClkShift     = PIPE_MUX_CLK_SHIFT_T8142,
    .PipeMuxDataMask     = PIPE_MUX_DATA_MASK_T8142,
    .PipeMuxReadbackMask = 0x73u,
    .PipeMuxUsb3Expected = 0x10u,
    .PipeMuxUsb4Expected = 0x21u,
    .ClearBootHold       = TRUE,
    .ParkPipeUnlocked    = FALSE,
    .WakeAndRcalAllModes = TRUE,
    .HasLioaAperture     = TRUE,
    .Usb2HostVbusForce   = USB2PHY_SIG_VBUS,
    .SupportsDpAltMode   = TRUE,
    .DpXbarKind          = AppleTypeCDpXbarT8142,
    .DpXbarOffset        = ATC_T8142_DPXBAR_OFFSET,
    .DpXbarState         = { 2u,    4u,    0u,    0u    },
    .HpmBus              = { 0u,    0u,    0u,    0u    },
    .HpmUsid             = { 0x0Cu, 0x0Au, 0xFFu, 0xFFu },
};

static const APPLE_TYPEC_SOC_PROFILE kTypecProfileT6050 = {
    .ChipId              = 0x6050u,
    .Name                = "T6050 (Apple M5 Pro)",
    .SpmiStatusOff       = SPMI_GEN4_STATUS,
    .SpmiCmdOff          = SPMI_GEN4_CMD,
    .SpmiReplyOff        = SPMI_GEN4_REPLY,
    .SpmiRxEmptyMask     = SPMI_STATUS_RX_EMPTY,
    .SpmiTxEmptyMask     = SPMI_STATUS_TX_EMPTY,
    .SpmiBusCount        = 2u,
    .PipeMuxClkMask      = PIPE_MUX_CLK_MASK_T8142,
    .PipeMuxClkShift     = PIPE_MUX_CLK_SHIFT_T8142,
    .PipeMuxDataMask     = PIPE_MUX_DATA_MASK_T8142,
    .PipeMuxReadbackMask = 0x73u,
    .PipeMuxUsb3Expected = 0x10u,
    .PipeMuxUsb4Expected = 0x21u,
    .ClearBootHold       = TRUE,
    .ParkPipeUnlocked    = FALSE,
    .WakeAndRcalAllModes = TRUE,
    .HasLioaAperture     = TRUE,
    /* J714s eUSB2 repeater host mode (live ADT tunable_USB2PHY_HOST=0x7003): force VBUSDET
     * (0x03) only and keep USB2 PHY running/out of suspend across plug transitions. */
    .Usb2HostVbusForce   = 0x03u,
    .PowerOffUsb2WhenIdle = FALSE,
    .IsT6050ComboPhy     = TRUE,
    .SupportsDpAltMode   = FALSE,
    .SupportsDpTunnel    = TRUE,
    .DpXbarKind          = AppleTypeCDpXbarT8142,
    .DpXbarOffset        = T6050_ATC_DPXBAR_OFF,
    .DpXbarState         = { 0u,    2u,    4u,    6u    },
    .HpmBus              = { 0u,    0u,    1u,    0u    },
    .HpmUsid             = { 0x0Cu, 0x0Au, 0x0Cu, 0xFFu },
    /* MagSafe 3 HPM is populated exclusively from live ADT (topo.MagSafeValid)
     * so T6050 desktops (Mac mini / Studio) never poll a non-existent USID. */
    .HasMagSafeHpm       = FALSE,
    .MagSafeHpmBus       = 0u,
    .MagSafeHpmUsid      = 0xFFu,
};

static const APPLE_TYPEC_SOC_PROFILE kTypecProfileT6031 = {
    .ChipId              = 0x6031u,
    .Name                = "T6031 (Apple M3 Max)",
    .SpmiStatusOff       = SPMI_GEN3_STATUS,
    .SpmiCmdOff          = SPMI_GEN3_CMD,
    .SpmiReplyOff        = SPMI_GEN3_REPLY,
    .SpmiRxEmptyMask     = SPMI_GEN3_STATUS_RX_EMPTY,
    .SpmiTxEmptyMask     = SPMI_GEN3_STATUS_TX_EMPTY,
    .SpmiBusCount        = 2u,
    .PipeMuxClkMask      = PIPE_MUX_CLK_MASK_T8122,
    .PipeMuxClkShift     = PIPE_MUX_CLK_SHIFT_T8122,
    .PipeMuxDataMask     = PIPE_MUX_DATA_MASK_T8122,
    .PipeMuxReadbackMask = 0x3Fu,
    .PipeMuxUsb3Expected = 0x08u,
    .PipeMuxUsb4Expected = 0x11u,
    .ClearBootHold       = FALSE,
    .ParkPipeUnlocked    = TRUE,
    .WakeAndRcalAllModes = FALSE,
    .HasLioaAperture     = FALSE,
    .Usb2HostVbusForce   = USB2PHY_SIG_VBUS,
    .SupportsDpAltMode   = TRUE,
    .DpXbarKind          = AppleTypeCDpXbarT6030,
    .DpXbarOffset        = ATC_T8142_DPXBAR_OFFSET,
    /* T6031/T6034 have dcpext0..3 (states 0, 2, 4, 6). */
    .DpXbarState         = { 0u,    2u,    4u,    6u    },
    .HpmBus              = { 0u,    0u,    1u,    0u    },
    .HpmUsid             = { 0x0Cu, 0x0Au, 0x08u, 0xFFu },
};

#define APPLE_TYPEC_USB4_SETTLE_MS 400ULL

static const APPLE_TYPEC_SOC_PROFILE kTypecProfileT6030 = {
    .ChipId              = 0x6030u,
    .Name                = "T6030 (Apple M3 Pro)",
    .SpmiStatusOff       = SPMI_GEN3_STATUS,
    .SpmiCmdOff          = SPMI_GEN3_CMD,
    .SpmiReplyOff        = SPMI_GEN3_REPLY,
    .SpmiRxEmptyMask     = SPMI_GEN3_STATUS_RX_EMPTY,
    .SpmiTxEmptyMask     = SPMI_GEN3_STATUS_TX_EMPTY,
    .SpmiBusCount        = 2u,
    .PipeMuxClkMask      = PIPE_MUX_CLK_MASK_T8122,
    .PipeMuxClkShift     = PIPE_MUX_CLK_SHIFT_T8122,
    .PipeMuxDataMask     = PIPE_MUX_DATA_MASK_T8122,
    .PipeMuxReadbackMask = 0x3Fu,
    .PipeMuxUsb3Expected = 0x08u,
    .PipeMuxUsb4Expected = 0x11u,
    .ClearBootHold       = FALSE,
    .ParkPipeUnlocked    = TRUE,
    .WakeAndRcalAllModes = FALSE,
    .HasLioaAperture     = FALSE,
    /* J514s eUSB2 repeater host mode: force VBUSDET (0x03) only and quiesce
     * USB2PHY_SIG (while keeping UTMI clocks running) on idle/OFF so each
     * attach re-arms host signaling and pulses PORT_RESET after ATCPHY/RCAL1
     * setup without cutting UTMI clocks underneath usbxhci.sys. */
    .Usb2HostVbusForce   = 0x03u,
    .PowerOffUsb2WhenIdle = TRUE,
    .SupportsDpAltMode   = TRUE,
    .DpXbarKind          = AppleTypeCDpXbarT6030,
    .DpXbarOffset        = ATC_T8142_DPXBAR_OFFSET,
    /* T6030 has dcpext0 (state 0) and dcpext1 (state 2); port 2 -> dcpext0, port 3 (HDMI) -> dcpext1. */
    .DpXbarState         = { 0u,    2u,    0u,    2u    },
    .HpmBus              = { 0u,    0u,    1u,    0u    },
    .HpmUsid             = { 0x0Cu, 0x0Au, 0x08u, 0xFFu },
};

static const APPLE_TYPEC_SOC_PROFILE kTypecProfileT8122 = {
    .ChipId              = 0x8122u,
    .Name                = "T8122 (Apple M3)",
    .SpmiStatusOff       = SPMI_GEN3_STATUS,
    .SpmiCmdOff          = SPMI_GEN3_CMD,
    .SpmiReplyOff        = SPMI_GEN3_REPLY,
    .SpmiRxEmptyMask     = SPMI_GEN3_STATUS_RX_EMPTY,
    .SpmiTxEmptyMask     = SPMI_GEN3_STATUS_TX_EMPTY,
    .SpmiBusCount        = 1u,
    .PipeMuxClkMask      = PIPE_MUX_CLK_MASK_T8122,
    .PipeMuxClkShift     = PIPE_MUX_CLK_SHIFT_T8122,
    .PipeMuxDataMask     = PIPE_MUX_DATA_MASK_T8122,
    .PipeMuxReadbackMask = 0x3Fu,
    .PipeMuxUsb3Expected = 0x08u,
    .PipeMuxUsb4Expected = 0x11u,
    .ClearBootHold       = FALSE,
    .ParkPipeUnlocked    = TRUE,
    .WakeAndRcalAllModes = FALSE,
    .HasLioaAperture     = FALSE,
    .Usb2HostVbusForce   = USB2PHY_SIG_VBUS,
    .SupportsDpAltMode   = TRUE,
    .DpXbarKind          = AppleTypeCDpXbarT6030,
    .DpXbarOffset        = ATC_T8142_DPXBAR_OFFSET,
    /* T8122 (J613/J615) routes dcpext onto both ports with mux index 2. */
    .DpXbarState         = { 2u,    2u,    0u,    0u    },
    .HpmBus              = { 0u,    0u,    0u,    0u    },
    .HpmUsid             = { 0x0Cu, 0x0Au, 0xFFu, 0xFFu },
};

static const APPLE_TYPEC_SOC_PROFILE kTypecProfileT8152 = {
    .ChipId              = 0x8152u,
    .Name                = "T8152 (Apple M6)",
    .SpmiStatusOff       = SPMI_GEN4_STATUS,
    .SpmiCmdOff          = SPMI_GEN4_CMD,
    .SpmiReplyOff        = SPMI_GEN4_REPLY,
    .SpmiRxEmptyMask     = SPMI_STATUS_RX_EMPTY,
    .SpmiTxEmptyMask     = SPMI_STATUS_TX_EMPTY,
    .SpmiBusCount        = 2u,
    .PipeMuxClkMask      = PIPE_MUX_CLK_MASK_T8142,
    .PipeMuxClkShift     = PIPE_MUX_CLK_SHIFT_T8142,
    .PipeMuxDataMask     = PIPE_MUX_DATA_MASK_T8142,
    .PipeMuxReadbackMask = 0x73u,
    .PipeMuxUsb3Expected = 0x10u,
    .PipeMuxUsb4Expected = 0x21u,
    .ClearBootHold       = TRUE,
    .ParkPipeUnlocked    = FALSE,
    .WakeAndRcalAllModes = TRUE,
    .HasLioaAperture     = TRUE,
    .Usb2HostVbusForce   = USB2PHY_SIG_VBUS,
    .SupportsDpAltMode   = FALSE,
    .DpXbarKind          = AppleTypeCDpXbarNone,
    .DpXbarOffset        = 0u,
    .DpXbarState         = { 0u,    0u,    0u,    0u    },
    /* J804 live 27.2 ADT: nub-spmi-a0 hosts hpm0 (port 0, USID 0x0C) and
     * hpm1 (port 1, USID 0x0A); nub-spmi-a1 hosts hpm3 (port 3, USID 0x0C). */
    .HpmBus              = { 0u,    0u,    0u,    1u    },
    .HpmUsid             = { 0x0Cu, 0x0Au, 0xFFu, 0x0Cu },
};

static const APPLE_TYPEC_SOC_PROFILE kTypecProfileT8132 = {
    .ChipId              = 0x8132u,
    .Name                = "T8132 (Apple M4)",
    .SpmiStatusOff       = SPMI_GEN3_STATUS,
    .SpmiCmdOff          = SPMI_GEN3_CMD,
    .SpmiReplyOff        = SPMI_GEN3_REPLY,
    .SpmiRxEmptyMask     = SPMI_GEN3_STATUS_RX_EMPTY,
    .SpmiTxEmptyMask     = SPMI_GEN3_STATUS_TX_EMPTY,
    /* Default 1 SPMI bus for 2-port Air (J713/J715); ApplyLiveAdtOverlayTypec
     * updates SpmiBusCount and HpmBus/HpmUsid for 3/4-port boards (J604/J773g). */
    .SpmiBusCount        = 1u,
    .PipeMuxClkMask      = PIPE_MUX_CLK_MASK_T8122,
    .PipeMuxClkShift     = PIPE_MUX_CLK_SHIFT_T8122,
    .PipeMuxDataMask     = PIPE_MUX_DATA_MASK_T8122,
    .PipeMuxReadbackMask = 0x3Fu,
    .PipeMuxUsb3Expected = 0x08u,
    .PipeMuxUsb4Expected = 0x11u,
    .ClearBootHold       = FALSE,
    .ParkPipeUnlocked    = TRUE,
    .WakeAndRcalAllModes = FALSE,
    .HasLioaAperture     = FALSE,
    .Usb2HostVbusForce   = USB2PHY_SIG_VBUS,
    .Usb2HostSigMask     = USB2PHY_SIG_HOST_T8132,
    .PowerOffUsb2WhenIdle = TRUE,
    .SupportsDpAltMode   = TRUE,
    .DpXbarKind          = AppleTypeCDpXbarT6030,
    .DpXbarOffset        = ATC_T8142_DPXBAR_OFFSET,
    /* Linux apple-display-crossbar.c & t8132-j713-j715.dtsi: dcpext0=2, dcpext1=4. */
    .DpXbarState         = { 2u,    4u,    2u,    4u    },
    .HpmBus              = { 0u,    0u,    0u,    0u    },
    .HpmUsid             = { 0x0Cu, 0x0Au, 0xFFu, 0xFFu },
};

/*
 * T6040 / T6041 (Apple M4 Pro / M4 Max).
 * PIPEHANDLER MUX_CTRL has NO bit 6: writing M5's 0x42 reads back 0x02 on live
 * J616s hardware (aura/src/usb.c:449-455). Using the T8122/M4 mux bit fields
 * (CLK bits [5:3], DATA bits [2:0], readback mask 0x3F) programs DUMMY=0x22,
 * USB3=0x08, USB4=0x11 cleanly inside bits [5:0].
 */
static const APPLE_TYPEC_SOC_PROFILE kTypecProfileT6040 = {
    .ChipId              = 0x6040u,
    .Name                = "T6040/T6041 (Apple M4 Pro/Max)",
    .SpmiStatusOff       = SPMI_GEN3_STATUS,
    .SpmiCmdOff          = SPMI_GEN3_CMD,
    .SpmiReplyOff        = SPMI_GEN3_REPLY,
    .SpmiRxEmptyMask     = SPMI_GEN3_STATUS_RX_EMPTY,
    .SpmiTxEmptyMask     = SPMI_GEN3_STATUS_TX_EMPTY,
    .SpmiBusCount        = 2u,
    .PipeMuxClkMask      = PIPE_MUX_CLK_MASK_T8122,
    .PipeMuxClkShift     = PIPE_MUX_CLK_SHIFT_T8122,
    .PipeMuxDataMask     = PIPE_MUX_DATA_MASK_T8122,
    .PipeMuxReadbackMask = 0x3Fu,
    .PipeMuxUsb3Expected = 0x08u,
    .PipeMuxUsb4Expected = 0x11u,
    .ClearBootHold       = FALSE,
    .ParkPipeUnlocked    = TRUE,
    .WakeAndRcalAllModes = FALSE,
    .HasLioaAperture     = FALSE,
    .Usb2HostVbusForce   = USB2PHY_SIG_VBUS,
    .Usb2HostSigMask     = USB2PHY_SIG_HOST,
    .SupportsDpAltMode   = TRUE,
    .DpXbarKind          = AppleTypeCDpXbarT6030,
    .DpXbarOffset        = ATC_T8142_DPXBAR_OFFSET,
    /* Linux t6041-j616c-usbc.dtsi: apple,typec-mux-indices = <2 2 2>. */
    .DpXbarState         = { 2u,    2u,    2u,    0u    },
    .HpmBus              = { 0u,    0u,    0u,    0u    },
    .HpmUsid             = { 0x0Cu, 0x0Au, 0x08u, 0xFFu },
};

static const APPLE_TYPEC_SOC_PROFILE *
AppleTypeCSelectProfile(uint32_t ChipId)
{
    switch (AppleTypeCSelectProfileId(ChipId)) {
    case AppleTypeCProfileT8142:
        return &kTypecProfileT8142;
    case AppleTypeCProfileT6050:
        return &kTypecProfileT6050;
    case AppleTypeCProfileT8122:
        return &kTypecProfileT8122;
    case AppleTypeCProfileT8132:
        return &kTypecProfileT8132;
    case AppleTypeCProfileT6040:
        return &kTypecProfileT6040;
    case AppleTypeCProfileT8152:
        return &kTypecProfileT8152;
    case AppleTypeCProfileT6030:
        return &kTypecProfileT6030;
    case AppleTypeCProfileT6031:
        return &kTypecProfileT6031;
    case AppleTypeCProfileNone:
    default:
        return NULL;
    }
}

static BOOLEAN
FindHandoffHwDesc(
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
ApplyLiveAdtOverlayTypec(APPLE_TYPEC_SOC_PROFILE *Prof, BOOLEAN OverlayUsbPorts)
{
    APPLE_ADT_WIN_MAP full;
    APPLE_ADT_USB_TOPOLOGY topo;

    if (!AppleAdtWinMapLive(&full)) {
        return;
    }
    if (AppleAdtQueryUsbTopology(full.Bytes, full.Size, &topo)) {
        if (OverlayUsbPorts) {
            if (topo.SpmiBusCount == 1u || topo.SpmiBusCount == 2u) {
                Prof->SpmiBusCount = (uint8_t)topo.SpmiBusCount;
            }
            for (uint32_t p = 0; p < APPLE_TYPEC_MAX_PORTS; p++) {
                if ((topo.HpmValidMask & (1u << p)) != 0u) {
                    Prof->HpmBus[p]  = topo.HpmBus[p];
                    Prof->HpmUsid[p] = topo.HpmUsid[p];
                }
            }
            if (Prof->ChipId == 0x8142u) {
                /* 3-port/4-port T8142 (J704 MBP 14" M5): populate DP crossbar
                 * states for ports 2/3 when present in live ADT. */
                if ((topo.PortMask & (1u << 2)) != 0u && Prof->DpXbarState[2] == 0u) {
                    Prof->DpXbarState[2] = ((topo.DcpExtMask & (1u << 2)) != 0u) ? 6u : 2u;
                }
                if ((topo.PortMask & (1u << 3)) != 0u && Prof->DpXbarState[3] == 0u) {
                    Prof->DpXbarState[3] = ((topo.DcpExtMask & (1u << 3)) != 0u) ? 8u : 4u;
                }
            }
        }
        for (uint32_t p = 0; p < APPLE_TYPEC_MAX_PORTS; p++) {
            if ((topo.DrdDwc3ValidMask & (1u << p)) != 0u &&
                topo.DrdDwc3Pa[p] != 0ULL &&
                topo.DrdDwc3Size[p] >= 0xD000ULL) {
                Prof->DrdDwc3Pa[p] = topo.DrdDwc3Pa[p];
            }
        }
        if (topo.MagSafeValid) {
            Prof->HasMagSafeHpm  = TRUE;
            Prof->MagSafeHpmBus  = topo.MagSafeHpmBus;
            Prof->MagSafeHpmUsid = topo.MagSafeHpmUsid;
        } else {
            Prof->HasMagSafeHpm  = FALSE;
            Prof->MagSafeHpmBus  = 0u;
            Prof->MagSafeHpmUsid = 0xFFu;
        }
    }
    AppleAdtWinUnmap(&full);
}

static __forceinline volatile uint8_t *
PortDpxbarBase(const APPLE_TYPEC_SOC_PROFILE *Prof, PAPPLE_TYPEC_PORT_STATE Port)
{
    if (Prof == NULL || Prof->DpXbarKind == AppleTypeCDpXbarNone || Port == NULL) {
        return NULL;
    }
    if (Port->DpXbar != NULL && Port->DpXbarLen >= 0x1000u) {
        return Port->DpXbar;
    }
    if (Port->Core == NULL || Port->CoreLen < Prof->DpXbarOffset + 0x1000u) {
        return NULL;
    }
    return Port->Core + Prof->DpXbarOffset;
}

static __forceinline uint32_t
PortDpxbarState(const APPLE_TYPEC_SOC_PROFILE *Prof, PAPPLE_TYPEC_PORT_STATE Port)
{
    if (Prof == NULL || Port == NULL || Port->PortIndex >= APPLE_TYPEC_MAX_PORTS) {
        return 0u;
    }
    return Prof->DpXbarState[Port->PortIndex];
}

static void
TypecDpxbarRoute(APPLE_TYPEC_DPXBAR_KIND Kind, volatile uint8_t *Xbar, uint32_t State)
{
    if (Kind == AppleTypeCDpXbarT8142) {
        AtcT8142DpxbarRoute(Xbar, State);
    } else if (Kind == AppleTypeCDpXbarT6030) {
        AtcT6030DpxbarRoute(Xbar, State);
    }
}

static BOOLEAN
TypecDpxbarLinkUp(APPLE_TYPEC_DPXBAR_KIND Kind, volatile uint8_t *Xbar, uint32_t State)
{
    if (Kind == AppleTypeCDpXbarT8142) {
        return AtcT8142DpxbarLinkUp(Xbar, State, 1u, FALSE);
    }
    if (Kind == AppleTypeCDpXbarT6030) {
        return AtcT6030DpxbarLinkUp(Xbar, State);
    }
    return FALSE;
}

static BOOLEAN
TypecDpxbarLinkDownEx(APPLE_TYPEC_DPXBAR_KIND Kind, volatile uint8_t *Xbar,
                      uint32_t MuxIdx, uint32_t State, uint32_t Pclk)
{
    if (Kind == AppleTypeCDpXbarT8142) {
        return AtcT8142DpxbarLinkDownEx(Xbar, MuxIdx, State, Pclk);
    }
    if (Kind == AppleTypeCDpXbarT6030) {
        return AtcT6030DpxbarLinkDown(Xbar, State);
    }
    return FALSE;
}

static BOOLEAN
TypecDpxbarLinkDown(APPLE_TYPEC_DPXBAR_KIND Kind, volatile uint8_t *Xbar, uint32_t State)
{
    return TypecDpxbarLinkDownEx(Kind, Xbar, ATC_T8142_DPXBAR_MUX_DPPHY, State, 1u);
}

/* -------------------------------------------------------------------------
 * MMIO & delay helpers
 * ------------------------------------------------------------------------- */

static __forceinline uint32_t RegRead32(volatile uint8_t *Base, uint32_t Off) {
    return READ_REGISTER_ULONG((volatile ULONG *)(Base + Off));
}

static __forceinline void RegWrite32(volatile uint8_t *Base, uint32_t Off, uint32_t Val) {
    WRITE_REGISTER_ULONG((volatile ULONG *)(Base + Off), Val);
}

static __forceinline uint64_t RegRead64(volatile uint8_t *Base, uint32_t Off) {
    return READ_REGISTER_ULONG64((volatile ULONG64 *)(Base + Off));
}

static __forceinline void RegWrite64(volatile uint8_t *Base, uint32_t Off, uint64_t Val) {
    WRITE_REGISTER_ULONG64((volatile ULONG64 *)(Base + Off), Val);
}

static __forceinline void RegSet32(volatile uint8_t *Base, uint32_t Off, uint32_t Bits) {
    RegWrite32(Base, Off, RegRead32(Base, Off) | Bits);
}

static __forceinline void RegClear32(volatile uint8_t *Base, uint32_t Off, uint32_t Bits) {
    RegWrite32(Base, Off, RegRead32(Base, Off) & ~Bits);
}

static __forceinline void RegMask32(volatile uint8_t *Base, uint32_t Off, uint32_t Mask, uint32_t Val) {
    uint32_t cur = RegRead32(Base, Off);
    RegWrite32(Base, Off, (cur & ~Mask) | (Val & Mask));
}

static void DelayUs(ULONG Us) {
    if (Us <= 500 || KeGetCurrentIrql() > PASSIVE_LEVEL) {
        KeStallExecutionProcessor(Us);
    } else {
        LARGE_INTEGER interval;
        interval.QuadPart = -((LONGLONG)Us * 10LL);
        KeDelayExecutionThread(KernelMode, FALSE, &interval);
    }
}

static BOOLEAN PollReg32(volatile uint8_t *Base, uint32_t Off, uint32_t Mask, uint32_t Target, ULONG TimeoutUs) {
    ULONG elapsed = 0;
    while (elapsed <= TimeoutUs) {
        if ((RegRead32(Base, Off) & Mask) == Target) {
            return TRUE;
        }
        DelayUs(10);
        elapsed += 10;
    }
    return ((RegRead32(Base, Off) & Mask) == Target);
}

static uint32_t CalcCrc32(const uint8_t *Data, size_t Len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < Len; i++) {
        crc ^= Data[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
        }
    }
    return ~crc;
}

/* -------------------------------------------------------------------------
 * Zero-blob 'AUCT' tunable handoff loader
 * ------------------------------------------------------------------------- */

static NTSTATUS ValidateHandoff(PAPPLE_TYPEC_DEVICE_CONTEXT Ctx) {
    Ctx->HandoffValid = FALSE;
    Ctx->Profile = NULL;
    Ctx->GuestPortMask = 0;
    Ctx->HandoffSections = 0;

    if (Ctx->HandoffBase == NULL || Ctx->HandoffLen < sizeof(AURA_USBC_HANDOFF_HEADER)) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    const AURA_USBC_HANDOFF_HEADER *hdr = (const AURA_USBC_HANDOFF_HEADER *)Ctx->HandoffBase;
    if (hdr->Magic != AURA_USBC_HANDOFF_MAGIC ||
        hdr->Version != AURA_USBC_HANDOFF_VERSION ||
        hdr->UsedBytes < sizeof(*hdr) ||
        hdr->UsedBytes > Ctx->HandoffLen ||
        hdr->SectionCount > 128u) {
        TYPEC_LOG(DPFLTR_ERROR_LEVEL, "invalid AUCT handoff header magic=0x%08x ver=%u used=%u\n",
                  hdr->Magic, hdr->Version, hdr->UsedBytes);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /* Verify CRC32 with Crc32 field zeroed. */
    uint32_t savedCrc = hdr->Crc32;
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < hdr->UsedBytes; i++) {
        uint8_t byte = (i >= FIELD_OFFSET(AURA_USBC_HANDOFF_HEADER, Crc32) &&
                        i < FIELD_OFFSET(AURA_USBC_HANDOFF_HEADER, Crc32) + 4)
                           ? 0
                           : Ctx->HandoffBase[i];
        crc ^= byte;
        for (int b = 0; b < 8; b++) {
            crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
        }
    }
    crc = ~crc;
    if (crc != savedCrc) {
        TYPEC_LOG(DPFLTR_ERROR_LEVEL, "AUCT CRC mismatch calc=0x%08x expected=0x%08x\n", crc, savedCrc);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    AURA_USBC_ADT_HW_DESC hwDesc;
    BOOLEAN hasHwDesc = FindHandoffHwDesc(Ctx->HandoffBase, hdr, &hwDesc);
    const APPLE_TYPEC_SOC_PROFILE *baseProf = AppleTypeCSelectProfile(hdr->ChipId);
    if (baseProf == NULL) {
        TYPEC_LOG(DPFLTR_ERROR_LEVEL, "AUCT handoff has unsupported chip=0x%x\n", hdr->ChipId);
        return STATUS_NOT_SUPPORTED;
    }

    Ctx->RuntimeProfile = *baseProf;
    Ctx->RuntimeProfile.ChipId = hdr->ChipId;
    if (hasHwDesc) {
        if (hwDesc.SpmiBusCount == 1u || hwDesc.SpmiBusCount == 2u) {
            Ctx->RuntimeProfile.SpmiBusCount = hwDesc.SpmiBusCount;
        }
        Ctx->RuntimeProfile.HasLioaAperture =
            ((hwDesc.Flags & AURA_USBC_HW_DESC_FLAG_HAS_LIOA) != 0u) ? TRUE : FALSE;
        for (uint32_t p = 0; p < APPLE_TYPEC_MAX_PORTS; p++) {
            if (hwDesc.HpmUsid[p] != 0xFFu && hwDesc.HpmUsid[p] != 0u) {
                Ctx->RuntimeProfile.HpmBus[p]  = hwDesc.HpmBus[p];
                Ctx->RuntimeProfile.HpmUsid[p] = hwDesc.HpmUsid[p];
            }
        }
        if (!Ctx->RuntimeProfile.IsT6050ComboPhy &&
            (hwDesc.Flags & AURA_USBC_HW_DESC_FLAG_DP_ALT_MODE) != 0u &&
            (hwDesc.DpXbarKind == (uint8_t)AppleTypeCDpXbarT6030 ||
             hwDesc.DpXbarKind == (uint8_t)AppleTypeCDpXbarT8142)) {
            Ctx->RuntimeProfile.SupportsDpAltMode = TRUE;
            Ctx->RuntimeProfile.DpXbarKind = (APPLE_TYPEC_DPXBAR_KIND)hwDesc.DpXbarKind;
            if (hwDesc.DpXbarOffset != 0u) {
                Ctx->RuntimeProfile.DpXbarOffset = hwDesc.DpXbarOffset;
            }
            for (uint32_t p = 0; p < APPLE_TYPEC_MAX_PORTS; p++) {
                Ctx->RuntimeProfile.DpXbarState[p] = hwDesc.DpXbarState[p];
            }
        }
        ApplyLiveAdtOverlayTypec(&Ctx->RuntimeProfile, FALSE);
    } else {
        ApplyLiveAdtOverlayTypec(&Ctx->RuntimeProfile, TRUE);
    }
    Ctx->Profile = &Ctx->RuntimeProfile;

    Ctx->HandoffValid = TRUE;
    Ctx->ChipId = hdr->ChipId;
    Ctx->BoardId = hdr->BoardId;
    Ctx->GuestPortMask = hdr->GuestPortMask;
    Ctx->ProxyUsb4PortMask = hdr->ProxyUsb4PortMask & hdr->GuestPortMask;
    Ctx->HandoffSections = hdr->SectionCount;
    TYPEC_LOG(DPFLTR_INFO_LEVEL, "AUCT handoff valid: %s (chip=0x%x board=0x%x guest_mask=0x%x proxy_usb4=0x%x sections=%u)\n",
              Ctx->Profile->Name, Ctx->ChipId, Ctx->BoardId, Ctx->GuestPortMask, Ctx->ProxyUsb4PortMask, Ctx->HandoffSections);
    return STATUS_SUCCESS;
}

static ULONG ApplyHandoffSectionRange(
    PAPPLE_TYPEC_DEVICE_CONTEXT Ctx,
    uint16_t SectionId,
    uint16_t PortIndex,
    volatile uint8_t *TargetBase,
    ULONG TargetSpan,
    uint32_t RangeLo,
    uint32_t RangeHi
    )
{
    if (!Ctx->HandoffValid || TargetBase == NULL || TargetSpan < 4) {
        return 0;
    }
    const AURA_USBC_HANDOFF_HEADER *hdr = (const AURA_USBC_HANDOFF_HEADER *)Ctx->HandoffBase;
    const AURA_USBC_HANDOFF_SECTION *secs =
        (const AURA_USBC_HANDOFF_SECTION *)(Ctx->HandoffBase + sizeof(*hdr));
    ULONG applied = 0;

    for (uint32_t i = 0; i < hdr->SectionCount; i++) {
        if (secs[i].SectionId != SectionId || secs[i].PortIndex != PortIndex ||
            (secs[i].Flags & AURA_USBC_SEC_FLAG_RAW) != 0) {
            continue;
        }
        if (secs[i].DataOffset + secs[i].DataSize > hdr->UsedBytes) {
            continue;
        }
        uint32_t count = secs[i].DataSize / sizeof(AURA_USBC_TUNABLE_TRIPLE);
        const AURA_USBC_TUNABLE_TRIPLE *triples =
            (const AURA_USBC_TUNABLE_TRIPLE *)(Ctx->HandoffBase + secs[i].DataOffset);
        for (uint32_t j = 0; j < count; j++) {
            uint32_t off = triples[j].Offset;
            if ((off & 3u) != 0 || off + 4u > TargetSpan) {
                continue;
            }
            if (RangeHi != 0u && (off < RangeLo || off + 4u > RangeHi)) {
                continue;
            }
            RegMask32(TargetBase, off, triples[j].Mask, triples[j].Value);
            applied++;
        }
    }
    return applied;
}

static ULONG ApplyHandoffSection(
    PAPPLE_TYPEC_DEVICE_CONTEXT Ctx,
    uint16_t SectionId,
    uint16_t PortIndex,
    volatile uint8_t *TargetBase,
    ULONG TargetSpan
    )
{
    return ApplyHandoffSectionRange(Ctx, SectionId, PortIndex, TargetBase, TargetSpan, 0u, 0u);
}

/* -------------------------------------------------------------------------
 * Gen 3 (T6031) & Gen 4 (T8142) SPMI + Ace3 (sn201202x) client (polled)
 * ------------------------------------------------------------------------- */

static void SpmiDrainRx(PAPPLE_TYPEC_DEVICE_CONTEXT Ctx, uint8_t Bus) {
    if (Bus >= 2u || Ctx->SpmiBase[Bus] == NULL || Ctx->Profile == NULL) {
        return;
    }
    const APPLE_TYPEC_SOC_PROFILE *prof = Ctx->Profile;
    volatile uint8_t *base = Ctx->SpmiBase[Bus];
    for (int i = 0; i < 64; i++) {
        if (RegRead32(base, prof->SpmiStatusOff) & prof->SpmiRxEmptyMask) {
            break;
        }
        (void)RegRead32(base, prof->SpmiReplyOff);
    }
}

static NTSTATUS SpmiRawCommand(
    PAPPLE_TYPEC_DEVICE_CONTEXT Ctx,
    uint8_t Bus,
    uint8_t Usid,
    uint8_t Opc,
    uint16_t Extra,
    const uint8_t *DataIn,
    size_t LenIn,
    uint8_t *DataOut,
    size_t LenOut
    )
{
    if (Bus >= 2u || Ctx->SpmiBase[Bus] == NULL || Ctx->Profile == NULL || Usid > 15 || LenOut > 16 || LenIn > 16) {
        return STATUS_INVALID_PARAMETER;
    }

    const APPLE_TYPEC_SOC_PROFILE *prof = Ctx->Profile;
    volatile uint8_t *base = Ctx->SpmiBase[Bus];
    uint32_t statusOff = prof->SpmiStatusOff;
    uint32_t cmdOff    = prof->SpmiCmdOff;
    uint32_t replyOff  = prof->SpmiReplyOff;
    uint32_t rxEmpty   = prof->SpmiRxEmptyMask;
    uint32_t txEmpty   = prof->SpmiTxEmptyMask;

    SpmiDrainRx(Ctx, Bus);
    if (!PollReg32(base, statusOff, txEmpty, txEmpty, 5000)) {
        return STATUS_IO_TIMEOUT;
    }

    uint32_t cmd = ((uint32_t)Extra << 16) | SPMI_CMD_ACTIVE | ((uint32_t)Usid << 8) | Opc;
    RegWrite32(base, cmdOff, cmd);

    for (size_t i = 0; i < LenIn; ) {
        uint32_t word = 0;
        for (size_t j = 0; j < 4 && i < LenIn; j++, i++) {
            word |= ((uint32_t)DataIn[i]) << (j * 8);
        }
        RegWrite32(base, cmdOff, word);
    }

    if (!PollReg32(base, statusOff, rxEmpty, 0, 10000)) {
        return STATUS_IO_TIMEOUT;
    }

    uint32_t reply = RegRead32(base, replyOff);
    if ((reply & 0xFFu) != Opc || ((reply >> 8) & 0x0Fu) != Usid) {
        SpmiDrainRx(Ctx, Bus);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    for (size_t i = 0; i < LenOut; ) {
        if (!PollReg32(base, statusOff, rxEmpty, 0, 2000)) {
            return STATUS_IO_TIMEOUT;
        }
        uint32_t word = RegRead32(base, replyOff);
        for (size_t j = 0; j < 4 && i < LenOut; j++, i++) {
            DataOut[i] = (uint8_t)(word >> (j * 8));
        }
    }

    uint32_t expectedMask = (LenOut == 16) ? 0xFFFFu : ((1u << LenOut) - 1u);
    if ((reply >> 16) != expectedMask) {
        return STATUS_IO_DEVICE_ERROR;
    }
    if (LenOut == 0 && (reply & SPMI_REPLY_ACK) == 0) {
        return STATUS_IO_DEVICE_ERROR;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS SpmiWakeup(PAPPLE_TYPEC_DEVICE_CONTEXT Ctx, uint8_t Bus, uint8_t Usid) {
    NTSTATUS st = SpmiRawCommand(Ctx, Bus, Usid, SPMI_OPC_WAKEUP, 0, NULL, 0, NULL, 0);
    if (NT_SUCCESS(st)) {
        DelayUs(10000);
    }
    return st;
}

static NTSTATUS SpmiExtRead(PAPPLE_TYPEC_DEVICE_CONTEXT Ctx, uint8_t Bus, uint8_t Usid, uint8_t Addr, uint8_t *Buf, size_t Len) {
    size_t off = 0;
    while (off < Len) {
        size_t chunk = (Len - off > 16) ? 16 : (Len - off);
        NTSTATUS st = SpmiRawCommand(Ctx, Bus, Usid, (uint8_t)(SPMI_OPC_EXT_READ | (chunk - 1)),
                                     (uint16_t)(Addr + off), NULL, 0, Buf + off, chunk);
        if (!NT_SUCCESS(st)) {
            return st;
        }
        off += chunk;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS SpmiExtWrite(PAPPLE_TYPEC_DEVICE_CONTEXT Ctx, uint8_t Bus, uint8_t Usid, uint8_t Addr, const uint8_t *Buf, size_t Len) {
    size_t off = 0;
    while (off < Len) {
        size_t chunk = (Len - off > 16) ? 16 : (Len - off);
        NTSTATUS st = SpmiRawCommand(Ctx, Bus, Usid, (uint8_t)(SPMI_OPC_EXT_WRITE | (chunk - 1)),
                                     (uint16_t)(Addr + off), Buf + off, chunk, NULL, 0);
        if (!NT_SUCCESS(st)) {
            return st;
        }
        off += chunk;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS Ace3SelectReg(PAPPLE_TYPEC_DEVICE_CONTEXT Ctx, uint8_t Bus, uint8_t Usid, uint8_t Reg) {
    uint8_t r7 = Reg & 0x7Fu;
    NTSTATUS st = SpmiRawCommand(Ctx, Bus, Usid, (uint8_t)(SPMI_OPC_ZERO_WRITE | r7),
                                 (uint16_t)((uint16_t)r7 << 8), NULL, 0, NULL, 0);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    for (int attempt = 0; attempt < 50; attempt++) {
        uint8_t sel = 0xFF;
        st = SpmiExtRead(Ctx, Bus, Usid, ACE3_SPMI_REG_SELECT, &sel, 1);
        if (!NT_SUCCESS(st)) {
            return st;
        }
        if (sel == r7) {
            return STATUS_SUCCESS;
        }
        if (sel != (r7 | ACE3_SPMI_SELECT_TRIG)) {
            return STATUS_DEVICE_PROTOCOL_ERROR;
        }
        DelayUs(100);
    }
    return STATUS_IO_TIMEOUT;
}

static NTSTATUS Ace3ReadReg(PAPPLE_TYPEC_DEVICE_CONTEXT Ctx, PAPPLE_TYPEC_PORT_STATE Port, uint8_t Reg, uint8_t *Buf, size_t Len) {
    if (!Port->HpmAwake) {
        if (NT_SUCCESS(SpmiWakeup(Ctx, Port->SpmiBus, Port->HpmUsid))) {
            Port->HpmAwake = TRUE;
        }
    }
    NTSTATUS st = Ace3SelectReg(Ctx, Port->SpmiBus, Port->HpmUsid, Reg);
    if (!NT_SUCCESS(st)) {
        /* Retry once after wakeup in case HPM went to low-power state. */
        if (NT_SUCCESS(SpmiWakeup(Ctx, Port->SpmiBus, Port->HpmUsid))) {
            Port->HpmAwake = TRUE;
            st = Ace3SelectReg(Ctx, Port->SpmiBus, Port->HpmUsid, Reg);
        }
        if (!NT_SUCCESS(st)) {
            return st;
        }
    }
    return SpmiExtRead(Ctx, Port->SpmiBus, Port->HpmUsid, ACE3_SPMI_REG_DATA, Buf, Len);
}

static NTSTATUS Ace3WriteReg(PAPPLE_TYPEC_DEVICE_CONTEXT Ctx, PAPPLE_TYPEC_PORT_STATE Port, uint8_t Reg, const uint8_t *Buf, size_t Len) {
    if (!Port->HpmAwake) {
        if (NT_SUCCESS(SpmiWakeup(Ctx, Port->SpmiBus, Port->HpmUsid))) {
            Port->HpmAwake = TRUE;
        }
    }
    NTSTATUS st = Ace3SelectReg(Ctx, Port->SpmiBus, Port->HpmUsid, Reg);
    if (!NT_SUCCESS(st)) {
        if (NT_SUCCESS(SpmiWakeup(Ctx, Port->SpmiBus, Port->HpmUsid))) {
            Port->HpmAwake = TRUE;
            st = Ace3SelectReg(Ctx, Port->SpmiBus, Port->HpmUsid, Reg);
        }
        if (!NT_SUCCESS(st)) {
            return st;
        }
    }
    return SpmiExtWrite(Ctx, Port->SpmiBus, Port->HpmUsid, ACE3_SPMI_REG_DATA, Buf, Len);
}

static NTSTATUS Ace3Exec4cc(
    PAPPLE_TYPEC_DEVICE_CONTEXT Ctx,
    PAPPLE_TYPEC_PORT_STATE Port,
    const char FourCc[4],
    const uint8_t *DataIn,
    size_t LenIn,
    uint8_t *DataOut,
    size_t LenOut
    )
{
    NTSTATUS st;
    if (DataIn != NULL && LenIn > 0) {
        st = Ace3WriteReg(Ctx, Port, ACE3_REG_DATA1, DataIn, LenIn);
        if (!NT_SUCCESS(st)) {
            return st;
        }
    }
    st = Ace3WriteReg(Ctx, Port, ACE3_REG_CMD1, (const uint8_t *)FourCc, 4);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    for (int i = 0; i < 100; i++) {
        uint32_t cmd = 0;
        st = Ace3ReadReg(Ctx, Port, ACE3_REG_CMD1, (uint8_t *)&cmd, 4);
        if (!NT_SUCCESS(st)) {
            return st;
        }
        if (cmd == 0) {
            if (DataOut != NULL && LenOut > 0) {
                return Ace3ReadReg(Ctx, Port, ACE3_REG_DATA1, DataOut, LenOut);
            }
            return STATUS_SUCCESS;
        }
        if (cmd == ACE3_CMD_INVALID) {
            return STATUS_NOT_SUPPORTED;
        }
        DelayUs(5000);
    }
    return STATUS_IO_TIMEOUT;
}

/* -------------------------------------------------------------------------
 * T6050 (J714s / Apple M5 Pro) Combo-PHY Backend
 * ------------------------------------------------------------------------- */

#define T6050_ASC_A2I_CTRL          0x110u
#define T6050_ASC_I2A_CTRL          0x114u
#define T6050_ASC_A2I_SEND0         0x800u
#define T6050_ASC_A2I_SEND1         0x808u
#define T6050_ASC_I2A_RECV0         0x830u
#define T6050_ASC_I2A_RECV1         0x838u
#define T6050_ASC_CTRL_ENABLE       (1u << 0)
#define T6050_ASC_CTRL_FULL         (1u << 16)
#define T6050_ASC_CTRL_EMPTY        (1u << 17)

#define T6050_RTKIT_EP_MGMT         0u
#define T6050_RTKIT_EP_CRASHLOG     1u
#define T6050_RTKIT_EP_SYSLOG       2u
#define T6050_RTKIT_EP_DEBUG        3u
#define T6050_RTKIT_EP_IOREPORT     4u
#define T6050_RTKIT_EP_OSLOG        8u
#define T6050_RTKIT_EP_PHY          0x20u

#define T6050_RTKIT_TYPE(m0)        ((uint32_t)(((m0) >> 52) & 0xFFu))
#define T6050_RTKIT_PREP(t)         (((uint64_t)(t) & 0xFFULL) << 52)
#define T6050_RTKIT_HELLO           1u
#define T6050_RTKIT_HELLO_ACK       2u
#define T6050_RTKIT_START_EP        5u
#define T6050_RTKIT_IOP_PWR_STATE   6u
#define T6050_RTKIT_IOP_PWR_ACK     7u
#define T6050_RTKIT_EPMAP           8u
#define T6050_RTKIT_AP_PWR_STATE    0xBu
#define T6050_RTKIT_EPMAP_DONE      (1ULL << 51)
#define T6050_RTKIT_EPMAP_MORE      (1ULL << 0)
#define T6050_RTKIT_START_EP_FLAG   (1ULL << 1)
#define T6050_RTKIT_PWR_OFF         0x000u
#define T6050_RTKIT_PWR_ON          0x020u
#define T6050_RTKIT_PWR_INIT        0x220u
#define T6050_RTKIT_BUF_REQ         1u
#define T6050_RTKIT_SYSLOG_LOG      5u
#define T6050_RTKIT_SYSLOG_INIT     8u
#define T6050_RTKIT_OSLOG_INIT      0x10u
#define T6050_RTKIT_OSLOG_ACK       0x30u

typedef struct _T6050_IO_CTX {
    PAPPLE_TYPEC_DEVICE_CONTEXT Ctx;
    PAPPLE_TYPEC_PORT_STATE     Port;
} T6050_IO_CTX;

static volatile uint8_t *T6050BankPtr(PAPPLE_TYPEC_PORT_STATE Port, unsigned int Bank, uint32_t Off, ULONG *OutLen)
{
    volatile uint8_t *base = NULL;
    ULONG len = 0;

    if (Bank == 0u) {
        base = Port->Usb2Phy;
        len  = Port->Usb2PhyLen;
    } else if (Bank == 1u) {
        base = Port->Usb2Evt;
        len  = Port->Usb2EvtLen;
    } else if (Bank == 41u) {
        base = Port->Axi2af;
        len  = Port->Axi2afLen;
    } else if (Bank == 42u) {
        base = Port->Lioa;
        len  = Port->LioaLen;
    } else if (Bank == 44u) {
        base = Port->Pipe;
        len  = Port->PipeLen;
    } else {
        uint32_t coreOff = AppleTypeCT6050CoreBankOffset(Bank);
        if (coreOff != 0xFFFFFFFFu && Port->Core != NULL && coreOff < Port->CoreLen) {
            base = Port->Core + coreOff;
            len  = Port->CoreLen - coreOff;
        }
    }

    if (OutLen != NULL) {
        *OutLen = len;
    }
    if (base == NULL || (Off & 3u) != 0u || Off + 4u > len) {
        return NULL;
    }
    return base + Off;
}

static unsigned int T6050IoRead(void *Context, unsigned int Bank, unsigned int Offset)
{
    T6050_IO_CTX *io = (T6050_IO_CTX *)Context;
    volatile uint8_t *p = T6050BankPtr(io->Port, Bank, Offset, NULL);
    return (p != NULL) ? RegRead32(p, 0u) : 0u;
}

static void T6050IoWrite(void *Context, unsigned int Bank, unsigned int Offset, unsigned int Value)
{
    T6050_IO_CTX *io = (T6050_IO_CTX *)Context;
    volatile uint8_t *p = T6050BankPtr(io->Port, Bank, Offset, NULL);
    if (p != NULL) {
        RegWrite32(p, 0u, Value);
    }
}

static void T6050FwDrainMailbox(PAPPLE_TYPEC_PORT_STATE Port);

static int T6050IoPoll(void *Context, unsigned int Bank, unsigned int Offset,
                       unsigned int Mask, unsigned int Value, unsigned int Usec)
{
    T6050_IO_CTX *io = (T6050_IO_CTX *)Context;
    volatile uint8_t *p = T6050BankPtr(io->Port, Bank, Offset, NULL);
    if (p == NULL) {
        return -1;
    }
    ULONG elapsed = 0u;
    while (elapsed <= (ULONG)Usec) {
        if (io->Port->T6050FwRunning) {
            T6050FwDrainMailbox(io->Port);
        }
        if ((RegRead32(p, 0u) & Mask) == Value) {
            return 0;
        }
        DelayUs(10u);
        elapsed += 10u;
    }
    if (io->Port->T6050FwRunning) {
        T6050FwDrainMailbox(io->Port);
    }
    return ((RegRead32(p, 0u) & Mask) == Value) ? 0 : -1;
}

static void T6050IoDelay(void *Context, unsigned int Usec)
{
    UNREFERENCED_PARAMETER(Context);
    DelayUs((ULONG)Usec);
}

static void T6050IoPauseNs(void *Context, unsigned int Ns)
{
    UNREFERENCED_PARAMETER(Context);
    DelayUs((Ns + 999u) / 1000u);
}

static int T6050PmgrSet(PAPPLE_TYPEC_DEVICE_CONTEXT Ctx, uint64_t Pa, BOOLEAN Enable)
{
    volatile uint8_t *base = NULL;
    uint32_t off = 0u;
    uint64_t nubPa = (uint64_t)Ctx->PmgrNubPa.QuadPart;
    uint64_t atcPa = (uint64_t)Ctx->PmgrAtcPa.QuadPart;

    if (Ctx->PmgrNubBase != NULL && Pa >= nubPa && (Pa - nubPa) + 4ULL <= (uint64_t)Ctx->PmgrNubLen) {
        base = Ctx->PmgrNubBase;
        off  = (uint32_t)(Pa - nubPa);
    } else if (Ctx->PmgrAtcBase != NULL && Pa >= atcPa && (Pa - atcPa) + 4ULL <= (uint64_t)Ctx->PmgrAtcLen) {
        base = Ctx->PmgrAtcBase;
        off  = (uint32_t)(Pa - atcPa);
    } else if (Ctx->T6050PmgrNubPage != NULL &&
               Pa >= T6050_PMGR_NUB_PAGE_PA &&
               (Pa - T6050_PMGR_NUB_PAGE_PA) + 4ULL <= (uint64_t)Ctx->T6050PmgrNubPageLen) {
        base = Ctx->T6050PmgrNubPage;
        off  = (uint32_t)(Pa - T6050_PMGR_NUB_PAGE_PA);
    } else {
        TYPEC_LOG(DPFLTR_WARNING_LEVEL, "T6050 PMGR addr 0x%llx outside mapped windows (nub=0x%llx+%lu atc=0x%llx+%lu)\n",
                  (unsigned long long)Pa, (unsigned long long)nubPa, Ctx->PmgrNubLen,
                  (unsigned long long)atcPa, Ctx->PmgrAtcLen);
        return -1;
    }

    uint32_t target = Enable ? 0xFu : 0x0u;
    uint32_t cur = RegRead32(base, off);
    if (((cur >> 4) & 0xFu) == target && (cur & 0xFu) == target) {
        return 0;
    }
    /* Match aura/src/pmgr.c: clear AUTO_ENABLE (BIT28), W1C status bits (BIT9|BIT8), and target (3:0). */
    RegWrite32(base, off, (cur & ~0x1000030Fu) | target);
    if (!PollReg32(base, off, 0xF0u, target << 4, 10000u)) {
        TYPEC_LOG(DPFLTR_WARNING_LEVEL, "T6050 PMGR 0x%llx -> 0x%x timeout (val=0x%08x)\n",
                  (unsigned long long)Pa, target, RegRead32(base, off));
        return -1;
    }
    return 0;
}

static void T6050EnsurePortDomains(PAPPLE_TYPEC_DEVICE_CONTEXT Ctx, PAPPLE_TYPEC_PORT_STATE Port)
{
    uint32_t p = Port->PortIndex;
    uint64_t commonPa = AppleTypeCT6050CommonPmgrPa(p);
    if (commonPa != 0ULL) {
        (void)T6050PmgrSet(Ctx, commonPa, TRUE);
    }
    (void)T6050PmgrSet(Ctx, T6050_PMGR_USB_AON_PA(p), TRUE);
    (void)T6050PmgrSet(Ctx, T6050_PMGR_USB_PA(p), TRUE);
}

static int T6050WrapperPower(void *Context, unsigned int On)
{
    T6050_IO_CTX *io = (T6050_IO_CTX *)Context;
    return T6050PmgrSet(io->Ctx, T6050_PMGR_PHYMXWRAP_PA(io->Port->PortIndex), On ? TRUE : FALSE);
}

static BOOLEAN T6050AscSend(volatile uint8_t *Mbox, uint64_t Msg0, uint32_t Ep)
{
    if (!PollReg32(Mbox, T6050_ASC_A2I_CTRL, T6050_ASC_CTRL_FULL, 0u, 200000u)) {
        return FALSE;
    }
    RegWrite64(Mbox, T6050_ASC_A2I_SEND0, Msg0);
    RegWrite64(Mbox, T6050_ASC_A2I_SEND1, (uint64_t)Ep);
    return TRUE;
}

static BOOLEAN T6050AscRecvNow(volatile uint8_t *Mbox, uint64_t *OutMsg0, uint32_t *OutEp)
{
    if ((RegRead32(Mbox, T6050_ASC_I2A_CTRL) & T6050_ASC_CTRL_EMPTY) != 0u) {
        return FALSE;
    }
    *OutMsg0 = RegRead64(Mbox, T6050_ASC_I2A_RECV0);
    *OutEp   = (uint32_t)(RegRead64(Mbox, T6050_ASC_I2A_RECV1) & 0xFFu);
    return TRUE;
}

static BOOLEAN T6050AscRecvTimeout(volatile uint8_t *Mbox, uint64_t *OutMsg0, uint32_t *OutEp, ULONG TimeoutUs)
{
    ULONG elapsed = 0u;
    while (elapsed <= TimeoutUs) {
        if (T6050AscRecvNow(Mbox, OutMsg0, OutEp)) {
            return TRUE;
        }
        ULONG step = (elapsed >= 2000u) ? 1000u : 50u;
        DelayUs(step);
        elapsed += step;
    }
    return T6050AscRecvNow(Mbox, OutMsg0, OutEp);
}

static void T6050RtkitServiceMsg(volatile uint8_t *Mbox, uint32_t Ep, uint64_t Msg0)
{
    uint32_t mtype = T6050_RTKIT_TYPE(Msg0);
    if (Ep == T6050_RTKIT_EP_SYSLOG) {
        if (mtype == T6050_RTKIT_BUF_REQ) {
            uint64_t iova = Msg0 & 0x3FFFFFFFFFFULL;
            if (iova >= T6050_ATC_FW_IOVA_BASE &&
                iova < T6050_ATC_FW_IOVA_BASE + T6050_ATC_FW_DATA_SIZE) {
                (void)T6050AscSend(Mbox, Msg0, Ep);
            }
        } else if (mtype == T6050_RTKIT_SYSLOG_INIT || mtype == T6050_RTKIT_SYSLOG_LOG) {
            (void)T6050AscSend(Mbox, Msg0, Ep);
        }
    } else if (Ep == T6050_RTKIT_EP_CRASHLOG || Ep == T6050_RTKIT_EP_IOREPORT) {
        if (mtype == T6050_RTKIT_BUF_REQ) {
            uint64_t iova = Msg0 & 0x3FFFFFFFFFFULL;
            if (iova >= T6050_ATC_FW_IOVA_BASE &&
                iova < T6050_ATC_FW_IOVA_BASE + T6050_ATC_FW_DATA_SIZE) {
                (void)T6050AscSend(Mbox, Msg0, Ep);
            }
        } else if (Ep == T6050_RTKIT_EP_IOREPORT && mtype == 8u) {
            (void)T6050AscSend(Mbox, Msg0, Ep);
        }
    } else if (Ep == T6050_RTKIT_EP_OSLOG) {
        uint32_t osType = (uint32_t)((Msg0 >> 56) & 0xFFu);
        if (osType == 1u) {
            uint64_t iova = Msg0 & 0x3FFFFFFFFFFULL;
            if (iova >= T6050_ATC_FW_IOVA_BASE &&
                iova < T6050_ATC_FW_IOVA_BASE + T6050_ATC_FW_DATA_SIZE) {
                (void)T6050AscSend(Mbox, Msg0, Ep);
            }
        } else if (mtype == T6050_RTKIT_OSLOG_INIT) {
            uint64_t ack = (Msg0 & ~(0xFFULL << 52)) | T6050_RTKIT_PREP(T6050_RTKIT_OSLOG_ACK);
            (void)T6050AscSend(Mbox, ack, Ep);
        }
    }
}

static void T6050FwDrainMailbox(PAPPLE_TYPEC_PORT_STATE Port)
{
    if (!Port->T6050FwRunning || Port->Core == NULL || Port->CoreLen < T6050_ATC_MBOX_OFF + 0x1000u) {
        return;
    }
    volatile uint8_t *mbox = Port->Core + T6050_ATC_MBOX_OFF;
    uint64_t m0 = 0;
    uint32_t ep = 0;
    for (int i = 0; i < 64 && T6050AscRecvNow(mbox, &m0, &ep); i++) {
        if (ep != T6050_RTKIT_EP_MGMT && ep != T6050_RTKIT_EP_PHY) {
            T6050RtkitServiceMsg(mbox, ep, m0);
        }
    }
}

static int T6050FirmwareCtl(void *Context, unsigned int Start)
{
    T6050_IO_CTX *io = (T6050_IO_CTX *)Context;
    PAPPLE_TYPEC_PORT_STATE port = io->Port;
    BOOLEAN want = Start ? TRUE : FALSE;

    if (port->Core == NULL ||
        port->CoreLen < T6050_ATC_MBOX_OFF + 0x1000u ||
        port->CoreLen < T6050_ATC_FW_DATA_OFF + T6050_ATC_FW_DATA_SIZE) {
        return -1;
    }
    if (port->T6050FwRunning == want) {
        return 0;
    }

    volatile uint8_t *fwData = port->Core + T6050_ATC_FW_DATA_OFF;
    volatile uint8_t *cpuCtrl = port->Core + T6050_ATC_CPU_CTRL_BANK_OFF;
    volatile uint8_t *mbox = port->Core + T6050_ATC_MBOX_OFF;
    uint64_t m0 = 0;
    uint32_t ep = 0;

    if (want) {
        if (port->T6050FwDataSaved == NULL) {
            port->T6050FwDataSaved = (uint8_t *)ExAllocatePool2(
                POOL_FLAG_NON_PAGED, T6050_ATC_FW_DATA_SIZE, APPLE_TYPEC_TAG);
            if (port->T6050FwDataSaved == NULL) {
                return -1;
            }
            uint32_t *dst = (uint32_t *)port->T6050FwDataSaved;
            for (uint32_t off = 0u; off < T6050_ATC_FW_DATA_SIZE; off += 4u) {
                dst[off >> 2] = RegRead32(fwData, off);
            }
        } else {
            const uint32_t *src = (const uint32_t *)port->T6050FwDataSaved;
            for (uint32_t off = 0u; off < T6050_ATC_FW_DATA_SIZE; off += 4u) {
                RegWrite32(fwData, off, src[off >> 2]);
            }
        }

        RegSet32(mbox, T6050_ASC_I2A_CTRL, T6050_ASC_CTRL_ENABLE);
        RegSet32(mbox, T6050_ASC_A2I_CTRL, T6050_ASC_CTRL_ENABLE);
        RegWrite32(cpuCtrl, T6050_ATC_CPU_CONTROL, T6050_ATC_CPU_RUN);

        if (!T6050AscSend(mbox, T6050_RTKIT_PREP(T6050_RTKIT_IOP_PWR_STATE) | T6050_RTKIT_PWR_INIT,
                          T6050_RTKIT_EP_MGMT)) {
            return -1;
        }

        BOOLEAN gotHello = FALSE;
        for (int tries = 0; tries < 32; tries++) {
            if (!T6050AscRecvTimeout(mbox, &m0, &ep, 500000u)) {
                TYPEC_LOG(DPFLTR_WARNING_LEVEL, "port%u: T6050 PHY RTKit HELLO timeout\n", port->PortIndex);
                return -1;
            }
            if (ep == T6050_RTKIT_EP_MGMT && T6050_RTKIT_TYPE(m0) == T6050_RTKIT_HELLO) {
                gotHello = TRUE;
                break;
            }
        }
        if (!gotHello) {
            return -1;
        }

        uint32_t maxVer = (uint32_t)((m0 >> 16) & 0xFFFFu);
        uint32_t wantVer = (maxVer < 12u) ? maxVer : 12u;
        if (!T6050AscSend(mbox,
                          T6050_RTKIT_PREP(T6050_RTKIT_HELLO_ACK) |
                              ((uint64_t)wantVer << 16) | (uint64_t)wantVer,
                          T6050_RTKIT_EP_MGMT)) {
            return -1;
        }

        uint32_t sysMask = 0u;
        BOOLEAN gotEpmap = FALSE;
        for (int tries = 0; tries < 16 && !gotEpmap; tries++) {
            if (!T6050AscRecvTimeout(mbox, &m0, &ep, 500000u)) {
                return -1;
            }
            if (ep != T6050_RTKIT_EP_MGMT || T6050_RTKIT_TYPE(m0) != T6050_RTKIT_EPMAP) {
                continue;
            }
            uint32_t base = (uint32_t)((m0 >> 32) & 0x7u);
            if (base == 0u) {
                sysMask |= (uint32_t)(m0 & 0xFFFFFFFFu);
            }
            if ((m0 & T6050_RTKIT_EPMAP_DONE) != 0ULL) {
                gotEpmap = TRUE;
            }
            uint64_t reply = T6050_RTKIT_PREP(T6050_RTKIT_EPMAP) |
                             ((uint64_t)base << 32) |
                             (gotEpmap ? T6050_RTKIT_EPMAP_DONE : T6050_RTKIT_EPMAP_MORE);
            if (!T6050AscSend(mbox, reply, T6050_RTKIT_EP_MGMT)) {
                return -1;
            }
        }
        if (!gotEpmap) {
            return -1;
        }

        static const uint32_t kSysEps[] = {
            T6050_RTKIT_EP_DEBUG, T6050_RTKIT_EP_CRASHLOG, T6050_RTKIT_EP_SYSLOG,
            T6050_RTKIT_EP_IOREPORT, T6050_RTKIT_EP_OSLOG
        };
        for (ULONG i = 0; i < ARRAYSIZE(kSysEps); i++) {
            if ((sysMask & (1u << kSysEps[i])) != 0u) {
                uint64_t s = T6050_RTKIT_PREP(T6050_RTKIT_START_EP) |
                             ((uint64_t)kSysEps[i] << 32) | T6050_RTKIT_START_EP_FLAG;
                (void)T6050AscSend(mbox, s, T6050_RTKIT_EP_MGMT);
            }
        }

        BOOLEAN iopReady = FALSE;
        for (int tries = 0; tries < 40 && !iopReady; tries++) {
            if (!T6050AscRecvTimeout(mbox, &m0, &ep, 50000u)) {
                continue;
            }
            if (ep == T6050_RTKIT_EP_MGMT) {
                if (T6050_RTKIT_TYPE(m0) == T6050_RTKIT_IOP_PWR_ACK &&
                    (m0 & 0xFFFFu) == T6050_RTKIT_PWR_ON) {
                    iopReady = TRUE;
                }
            } else {
                T6050RtkitServiceMsg(mbox, ep, m0);
            }
        }
        if (!iopReady) {
            TYPEC_LOG(DPFLTR_WARNING_LEVEL, "port%u: T6050 PHY RTKit IOP ON timeout\n", port->PortIndex);
            return -1;
        }

        (void)T6050AscSend(mbox, T6050_RTKIT_PREP(T6050_RTKIT_AP_PWR_STATE) | T6050_RTKIT_PWR_ON,
                           T6050_RTKIT_EP_MGMT);
        uint64_t startPhy = T6050_RTKIT_PREP(T6050_RTKIT_START_EP) |
                            ((uint64_t)T6050_RTKIT_EP_PHY << 32) | T6050_RTKIT_START_EP_FLAG;
        if (!T6050AscSend(mbox, startPhy, T6050_RTKIT_EP_MGMT)) {
            return -1;
        }
        DelayUs(2000u);
        T6050FwDrainMailbox(port);
        port->T6050FwRunning = TRUE;
        return 0;
    }

    (void)T6050AscSend(mbox, (1ULL << 56), T6050_RTKIT_EP_PHY);
    DelayUs(1000u);
    (void)T6050AscSend(mbox, T6050_RTKIT_PREP(T6050_RTKIT_IOP_PWR_STATE) | T6050_RTKIT_PWR_OFF,
                       T6050_RTKIT_EP_MGMT);
    for (int tries = 0; tries < 20; tries++) {
        if (!T6050AscRecvTimeout(mbox, &m0, &ep, 50000u)) {
            break;
        }
        if (ep == T6050_RTKIT_EP_MGMT &&
            T6050_RTKIT_TYPE(m0) == T6050_RTKIT_IOP_PWR_ACK &&
            (m0 & 0xFFFFu) == T6050_RTKIT_PWR_OFF) {
            break;
        }
    }
    RegWrite32(cpuCtrl, T6050_ATC_CPU_CONTROL, (uint32_t)~T6050_ATC_CPU_RUN);
    if (port->T6050FwDataSaved != NULL) {
        const uint32_t *src = (const uint32_t *)port->T6050FwDataSaved;
        for (uint32_t off = 0u; off < T6050_ATC_FW_DATA_SIZE; off += 4u) {
            RegWrite32(fwData, off, src[off >> 2]);
        }
    }
    port->T6050FwRunning = FALSE;
    return 0;
}

static int T6050ApplyTunable(void *Context, unsigned int Bank, const char *Name)
{
    T6050_IO_CTX *io = (T6050_IO_CTX *)Context;
    PAPPLE_TYPEC_DEVICE_CONTEXT ctx = io->Ctx;
    PAPPLE_TYPEC_PORT_STATE port = io->Port;
    uint16_t p = (uint16_t)port->PortIndex;
    UNREFERENCED_PARAMETER(Bank);

    if (Name == NULL) {
        return 0;
    }
    if (strcmp(Name, "tunable_ATC0AXI2AF") == 0) {
        (void)ApplyHandoffSection(ctx, AURA_USBC_SEC_ATCPHY_AXI2AF, p, port->Axi2af, port->Axi2afLen);
    } else if (strcmp(Name, "tunable_ATC0AXI2AF_LIOA") == 0) {
        if (port->Lioa != NULL) {
            (void)ApplyHandoffSection(ctx, AURA_USBC_SEC_ATCPHY_LIOA, p, port->Lioa, port->LioaLen);
        }
    } else if (strcmp(Name, "tunable_USB2PHY_DFLT") == 0) {
        (void)ApplyHandoffSection(ctx, AURA_USBC_SEC_ATCPHY_USB2_DFLT, p, port->Usb2Phy, port->Usb2PhyLen);
    } else if (strcmp(Name, "tunable_USB2PHY_HOST") == 0) {
        (void)ApplyHandoffSection(ctx, AURA_USBC_SEC_ATCPHY_USB2_HOST, p, port->Usb2Phy, port->Usb2PhyLen);
    } else if (strcmp(Name, "tunable_ATC_FABRIC") == 0) {
        (void)ApplyHandoffSectionRange(ctx, AURA_USBC_SEC_ATCPHY_COMMON_B, p, port->Core, port->CoreLen,
                                       0x244000u, 0x248000u);
    } else if (strcmp(Name, "tunable_ATC_COMMON_CFG") == 0) {
        (void)ApplyHandoffSectionRange(ctx, AURA_USBC_SEC_ATCPHY_COMMON_B, p, port->Core, port->CoreLen,
                                       0x250000u, 0x254000u);
    } else if (strcmp(Name, "tunable_AUS40CMN_SHM") == 0) {
        (void)ApplyHandoffSectionRange(ctx, AURA_USBC_SEC_ATCPHY_COMMON_B, p, port->Core, port->CoreLen,
                                       0x000A00u, 0x000C00u);
    } else if (strcmp(Name, "tunable_CIO4PLL_CORE") == 0) {
        (void)ApplyHandoffSectionRange(ctx, AURA_USBC_SEC_ATCPHY_COMMON_B, p, port->Core, port->CoreLen,
                                       0x003A00u, 0x003C00u);
    } else if (strcmp(Name, "tunable_LN0_RX_CFG_TX_OF_RXCLK") == 0) {
        (void)ApplyHandoffSectionRange(ctx, AURA_USBC_SEC_ATCPHY_COMMON_B, p, port->Core, port->CoreLen,
                                       0x00D000u, 0x00E000u);
    } else if (strcmp(Name, "tunable_LN1_RX_CFG_TX_OF_RXCLK") == 0) {
        (void)ApplyHandoffSectionRange(ctx, AURA_USBC_SEC_ATCPHY_COMMON_B, p, port->Core, port->CoreLen,
                                       0x01D000u, 0x01E000u);
    } else if (strcmp(Name, "tunable_LN0_RX_EQ_DFLT") == 0) {
        (void)ApplyHandoffSectionRange(ctx, AURA_USBC_SEC_ATCPHY_COMMON_B, p, port->Core, port->CoreLen,
                                       0x00B000u, 0x00C000u);
    } else if (strcmp(Name, "tunable_LN1_RX_EQ_DFLT") == 0) {
        (void)ApplyHandoffSectionRange(ctx, AURA_USBC_SEC_ATCPHY_COMMON_B, p, port->Core, port->CoreLen,
                                       0x01B000u, 0x01C000u);
    } else if (strcmp(Name, "tunable_AUSPLL_CORE") == 0) {
        (void)ApplyHandoffSectionRange(ctx, AURA_USBC_SEC_ATCPHY_LANE0_USB, p, port->Core, port->CoreLen,
                                       0x003200u, 0x003800u);
    } else if (strcmp(Name, "tunable_UC_REGS_CIO_DFLT") == 0) {
        (void)ApplyHandoffSectionRange(ctx, AURA_USBC_SEC_ATCPHY_LANE0_CIO, p, port->Core, port->CoreLen,
                                       0x000400u, 0x000800u);
    } else if (strcmp(Name, "tunable_LN0_RX_TOP_CIO_DFLT") == 0) {
        (void)ApplyHandoffSectionRange(ctx, AURA_USBC_SEC_ATCPHY_LANE0_CIO, p, port->Core, port->CoreLen,
                                       0x009000u, 0x00A000u);
    } else if (strcmp(Name, "tunable_LN1_RX_TOP_CIO_DFLT") == 0) {
        (void)ApplyHandoffSectionRange(ctx, AURA_USBC_SEC_ATCPHY_LANE0_CIO, p, port->Core, port->CoreLen,
                                       0x019000u, 0x01A000u);
    } else if (strcmp(Name, "tunable_LN0_RX_EQ_CIO_DFLT") == 0) {
        (void)ApplyHandoffSectionRange(ctx, AURA_USBC_SEC_ATCPHY_LANE0_CIO, p, port->Core, port->CoreLen,
                                       0x00B000u, 0x00C000u);
    } else if (strcmp(Name, "tunable_LN1_RX_EQ_CIO_DFLT") == 0) {
        (void)ApplyHandoffSectionRange(ctx, AURA_USBC_SEC_ATCPHY_LANE0_CIO, p, port->Core, port->CoreLen,
                                       0x01B000u, 0x01C000u);
    }
    return 0;
}

static void T6050BuildPlatform(PAPPLE_TYPEC_DEVICE_CONTEXT Ctx, PAPPLE_TYPEC_PORT_STATE Port,
                               T6050_IO_CTX *IoCtx, struct apple_t6050_usb_io *IoOps,
                               struct apple_t6050_usb_platform *Plat)
{
    IoCtx->Ctx  = Ctx;
    IoCtx->Port = Port;

    IoOps->context = IoCtx;
    IoOps->read    = T6050IoRead;
    IoOps->write   = T6050IoWrite;
    IoOps->poll    = T6050IoPoll;
    IoOps->delay   = T6050IoDelay;

    Plat->io            = IoOps;
    Plat->context       = IoCtx;
    Plat->wrapper_power = T6050WrapperPower;
    Plat->firmware      = T6050FirmwareCtl;
    Plat->tunable       = T6050ApplyTunable;
    Plat->pause_ns      = T6050IoPauseNs;
}

static int T6050QuiesceNoop(void *Context)
{
    UNREFERENCED_PARAMETER(Context);
    return 0;
}

static void T6050ParkDpTunnelClocks(PAPPLE_TYPEC_DEVICE_CONTEXT Ctx, PAPPLE_TYPEC_PORT_STATE Port)
{
    UNREFERENCED_PARAMETER(Ctx);
    if (Port->Core == NULL || Port->CoreLen < T6050_ATC_RESET_OFF + 0x20u) {
        return;
    }
    volatile uint8_t *b39 = Port->Core + T6050_ATC_RESET_OFF;
    for (uint32_t k = 1u; k <= 4u; k++) {
        RegMask32(b39, T6050_ATC_DP_SWITCH_OFF,
                  T6050_ATC_DP_SWITCH_MASK(k), T6050_ATC_DP_SWITCH_PARK(k));
        RegClear32(b39, T6050_ATC_DP_ENABLE_OFF, T6050_ATC_DP_EN_BIT(k));
    }
}

static NTSTATUS T6050ApplyDpTunnelClocks(PAPPLE_TYPEC_DEVICE_CONTEXT Ctx, PAPPLE_TYPEC_PORT_STATE Port)
{
    if (Port->Core == NULL || Port->CoreLen < T6050_ATC_RESET_OFF + 0x20u ||
        Port->PortIndex >= 3u) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    volatile uint8_t *b39 = Port->Core + T6050_ATC_RESET_OFF;
    BOOLEAN cioLive = (Port->T6050CioPrepared &&
                       (RegRead32(b39, 0x0u) & 0xFu) == 0xBu) ? TRUE : FALSE;
    NTSTATUS result = STATUS_SUCCESS;

    for (uint32_t k = 1u; k <= 4u; k++) {
        uint32_t i = k - 1u;
        uint32_t rate = Port->DpTunnelRates[i];
        uint32_t enBit = T6050_ATC_DP_EN_BIT(k);
        if (rate != 0u) {
            uint32_t uhbr = 0u;
            uint32_t srcCode = AppleTypeCT6050DpClkSourceCode(rate, &uhbr);
            if (srcCode == 0u || Ctx->T6050DpClkSrcPage == NULL) {
                result = STATUS_INVALID_PARAMETER;
                continue;
            }
            if (T6050PmgrSet(Ctx, T6050_PMGR_COMMON_DP_PA(Port->PortIndex, i), TRUE) != 0) {
                result = STATUS_IO_DEVICE_ERROR;
                continue;
            }
            uint32_t srcOff = T6050_DP_CLK_SRC_OFF(Port->PortIndex, i);
            RegMask32(Ctx->T6050DpClkSrcPage, srcOff,
                      T6050_DP_CLK_SRC_SEL_MASK,
                      srcCode << T6050_DP_CLK_SRC_SEL_SHIFT);
            if (!PollReg32(Ctx->T6050DpClkSrcPage, srcOff, T6050_DP_CLK_SRC_BUSY, 0u, 200000u)) {
                TYPEC_LOG(DPFLTR_WARNING_LEVEL,
                          "port%u: T6050 dp-clk-src[%u] busy timeout (rate=%u val=0x%08x)\n",
                          Port->PortIndex, i, rate, RegRead32(Ctx->T6050DpClkSrcPage, srcOff));
                result = STATUS_IO_TIMEOUT;
            }
            if (cioLive) {
                RegMask32(b39, T6050_ATC_DP_SWITCH_OFF,
                          T6050_ATC_DP_SWITCH_MASK(k), T6050_ATC_DP_SWITCH_VAL(k, uhbr));
                RegSet32(b39, T6050_ATC_DP_ENABLE_OFF, enBit);
                if (!PollReg32(b39, T6050_ATC_DP_STATUS_OFF, enBit, enBit, 10000u)) {
                    TYPEC_LOG(DPFLTR_WARNING_LEVEL,
                              "port%u: T6050 DP_STATUS enable timeout k=%u (sts=0x%08x)\n",
                              Port->PortIndex, k, RegRead32(b39, T6050_ATC_DP_STATUS_OFF));
                    result = STATUS_IO_TIMEOUT;
                }
            }
        } else {
            if (cioLive) {
                RegMask32(b39, T6050_ATC_DP_SWITCH_OFF,
                          T6050_ATC_DP_SWITCH_MASK(k), T6050_ATC_DP_SWITCH_PARK(k));
                RegClear32(b39, T6050_ATC_DP_ENABLE_OFF, enBit);
                (void)PollReg32(b39, T6050_ATC_DP_STATUS_OFF, enBit, 0u, 10000u);
            }
            (void)T6050PmgrSet(Ctx, T6050_PMGR_COMMON_DP_PA(Port->PortIndex, i), FALSE);
        }
    }
    return result;
}

static void T6050StopAllDpTunnelClocksLocked(PAPPLE_TYPEC_DEVICE_CONTEXT Ctx, PAPPLE_TYPEC_PORT_STATE Port)
{
    volatile uint8_t *xbar = PortDpxbarBase(Ctx->Profile, Port);
    if (Port->DpXbarLinkUp && xbar != NULL) {
        uint32_t dpIn = (Port->DpTunnelDpIn < 4u) ? Port->DpTunnelDpIn : 0u;
        (void)TypecDpxbarLinkDownEx(Ctx->Profile->DpXbarKind, xbar, 1u + dpIn,
                                    Port->DpXbarState, 1u + dpIn);
        Port->DpXbarLinkUp = FALSE;
    }
    Port->DpXbarRouted = FALSE;
    for (uint32_t i = 0u; i < 4u; i++) {
        Port->DpTunnelRates[i] = 0u;
    }
    Port->DpLinkRateMbps = 0u;
    (void)T6050ApplyDpTunnelClocks(Ctx, Port);
    if (Port->DpTunnelConnected) {
        Port->DpTunnelConnected = FALSE;
        Port->DpTunnelHpdLevel  = FALSE;
        Port->DpConnGen++;
    }
}

static void T6050ComboStop(PAPPLE_TYPEC_DEVICE_CONTEXT Ctx, PAPPLE_TYPEC_PORT_STATE Port)
{
    T6050_IO_CTX ioCtx;
    struct apple_t6050_usb_io ioOps;
    struct apple_t6050_usb_platform plat;
    T6050BuildPlatform(Ctx, Port, &ioCtx, &ioOps, &plat);

    if (Port->T6050Usb3Prepared) {
        if (!Port->ProxyUsb4Only && Port->Pipe != NULL) {
            (void)apple_t6050_usb3_pipe_stop(&ioOps, T6050QuiesceNoop, NULL);
            Port->PipeState = APPLE_TYPEC_PIPE_DUMMY;
        }
        (void)APPLE_T6050_USB_RUN(&plat, apple_t6050_usb3_shutdown);
        Port->T6050Usb3Prepared = FALSE;
    } else if (Port->T6050CioPrepared) {
        WdfWaitLockAcquire(Ctx->DpLock, NULL);
        T6050StopAllDpTunnelClocksLocked(Ctx, Port);
        WdfWaitLockRelease(Ctx->DpLock);
        if (!Port->ProxyUsb4Only && Port->Pipe != NULL && Port->PipeState == APPLE_TYPEC_PIPE_USB4) {
            (void)apple_t6050_usb3_pipe_stop(&ioOps, T6050QuiesceNoop, NULL);
            Port->PipeState = APPLE_TYPEC_PIPE_DUMMY;
        }
        (void)APPLE_T6050_USB_RUN(&plat, apple_t6050_cio_shutdown);
        Port->T6050CioPrepared = FALSE;
    } else if (Port->Core != NULL &&
               Port->CoreLen >= T6050_ATC_RESET_OFF + 4u &&
               (RegRead32(Port->Core, T6050_ATC_RESET_OFF) & 0xFu) == 0xBu) {
        if (!Port->ProxyUsb4Only && Port->Pipe != NULL &&
            (RegRead32(Port->Pipe, PIPE_MUX_CTRL) & 0x73u) != 0x42u) {
            (void)apple_t6050_usb3_pipe_stop(&ioOps, T6050QuiesceNoop, NULL);
            Port->PipeState = APPLE_TYPEC_PIPE_DUMMY;
        }
        if (Port->CoreLen >= T6050_ATC_CPU_CTRL_BANK_OFF + T6050_ATC_CPU_CONTROL + 4u &&
            (RegRead32(Port->Core + T6050_ATC_CPU_CTRL_BANK_OFF, T6050_ATC_CPU_CONTROL) &
             T6050_ATC_CPU_RUN) != 0u) {
            Port->T6050FwRunning = TRUE;
        }
        (void)APPLE_T6050_USB_RUN(&plat, apple_t6050_usb3_shutdown);
    }
}

/* -------------------------------------------------------------------------
 * T8142 (ATCPHY_GENERATION_T8122) PIPEHANDLER & ATCPHY Engine
 * ------------------------------------------------------------------------- */

static BOOLEAN PipeClearStaleLock(PAPPLE_TYPEC_PORT_STATE Port, ULONG TimeoutUs) {
    if (RegRead32(Port->Pipe, PIPE_LOCK_ACK) & PIPE_LOCK_EN) {
        RegClear32(Port->Pipe, PIPE_LOCK_REQ, PIPE_LOCK_EN);
        return PollReg32(Port->Pipe, PIPE_LOCK_ACK, PIPE_LOCK_EN, 0, TimeoutUs);
    }
    return TRUE;
}

static void PipeSetMux(PAPPLE_TYPEC_DEVICE_CONTEXT Ctx, PAPPLE_TYPEC_PORT_STATE Port, uint32_t DataSel, uint32_t ClkSel) {
    const APPLE_TYPEC_SOC_PROFILE *prof = Ctx->Profile;
    uint32_t clkMask  = prof->PipeMuxClkMask;
    uint32_t clkShift = prof->PipeMuxClkShift;
    uint32_t dataMask = prof->PipeMuxDataMask;

    RegMask32(Port->Pipe, PIPE_MUX_CTRL, clkMask, PIPE_MUX_CLK_OFF << clkShift);
    DelayUs(10);
    RegMask32(Port->Pipe, PIPE_MUX_CTRL, dataMask, DataSel);
    DelayUs(10);
    RegMask32(Port->Pipe, PIPE_MUX_CTRL, clkMask, ClkSel << clkShift);
    DelayUs(10);
}

static void PipeEnableDummyPhy(PAPPLE_TYPEC_DEVICE_CONTEXT Ctx, PAPPLE_TYPEC_PORT_STATE Port) {
    if (Ctx->Profile->ClearBootHold) {
        RegClear32(Port->Pipe, PIPE_NONSELECTED_OVERRIDE, PIPE_NSO_BOOT_HOLD);
    }
    RegSet32(Port->Pipe, PIPE_NONSELECTED_OVERRIDE, PIPE_NSO_DUMMY_PHY_EN);
}

static BOOLEAN Dwc3IsOutOfReset(PAPPLE_TYPEC_PORT_STATE Port) {
    if (Port->Pipe == NULL) {
        return FALSE;
    }
    uint32_t aon = RegRead32(Port->Pipe, PIPE_AON_GEN);
    return ((aon & (PIPE_AON_GEN_DWC3_RESET_N | PIPE_AON_GEN_DWC3_CLAMP_EN)) ==
            PIPE_AON_GEN_DWC3_RESET_N) ? TRUE : FALSE;
}

static BOOLEAN Dwc3SnpsIdValid(uint32_t SnpsId) {
    uint32_t hi = SnpsId >> 16;
    return (hi == 0x5533u || hi == 0x3331u || hi == 0x3332u) ? TRUE : FALSE;
}

/*
 * Reset DWC3's USB3 PIPE3 interface (GUSB3PIPECTL.PHYSOFTRST) after switching
 * PIPEHANDLER onto a newly brought-up USB3 PHY underneath a running usbxhci.sys
 * (matching Linux dwc3_reset_usb3_pipe()). Without this PIPE3 soft-reset, a
 * running DWC3 core that previously parked on DUMMY (e.g. after DP Alt Mode or
 * a prior disconnect) can miss SuperSpeed link detection until xHCI HCRST.
 * USB2 (PORTSC0) and xHCI ring state are unaffected.
 */
static void Dwc3ResetUsb3Pipe(PAPPLE_TYPEC_PORT_STATE Port) {
    if (Port->Dwc3Global == NULL || Port->ProxyUsb4Only || Port->FixedHdmi) {
        return;
    }
    if (!Dwc3IsOutOfReset(Port)) {
        return;
    }
    uint32_t snpsId = RegRead32(Port->Dwc3Global, DWC3_GLBL_GSNPSID_OFF);
    if (!Dwc3SnpsIdValid(snpsId)) {
        return;
    }
    uint32_t gctl = RegRead32(Port->Dwc3Global, DWC3_GLBL_GCTL_OFF);
    if ((gctl & DWC3_GCTL_PRTCAP_MASK) != DWC3_GCTL_PRTCAP_HOST) {
        return;
    }
    uint32_t reg = RegRead32(Port->Dwc3Global, DWC3_GLBL_GUSB3PIPECTL_OFF);
    RegWrite32(Port->Dwc3Global, DWC3_GLBL_GUSB3PIPECTL_OFF,
               reg | DWC3_GUSB3PIPECTL_PHYSOFTRST);
    DelayUs(1500);
    RegWrite32(Port->Dwc3Global, DWC3_GLBL_GUSB3PIPECTL_OFF,
               reg & ~DWC3_GUSB3PIPECTL_PHYSOFTRST);
}

static NTSTATUS PipeSwitchToDummy(PAPPLE_TYPEC_DEVICE_CONTEXT Ctx, PAPPLE_TYPEC_PORT_STATE Port, BOOLEAN Lock) {
    if (Port->Pipe == NULL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (Ctx->Profile != NULL && Ctx->Profile->IsT6050ComboPhy) {
        T6050_IO_CTX ioCtx;
        struct apple_t6050_usb_io ioOps;
        struct apple_t6050_usb_platform plat;
        T6050BuildPlatform(Ctx, Port, &ioCtx, &ioOps, &plat);
        uint32_t aon = RegRead32(Port->Pipe, PIPE_AON_GEN);
        int rc = ((aon & 1u) == 0u)
                     ? apple_t6050_usb3_pipe_cold_dummy(&ioOps)
                     : apple_t6050_usb3_pipe_stop(&ioOps, T6050QuiesceNoop, NULL);
        if (rc != 0) {
            TYPEC_LOG(DPFLTR_WARNING_LEVEL, "port%u: T6050 PIPE dummy failed rc=%d (aon=0x%x mux=0x%x)\n",
                      Port->PortIndex, rc, aon, RegRead32(Port->Pipe, PIPE_MUX_CTRL));
            return STATUS_IO_DEVICE_ERROR;
        }
        Port->PipeState = APPLE_TYPEC_PIPE_DUMMY;
        return STATUS_SUCCESS;
    }
    BOOLEAN doLock = Lock && !Ctx->Profile->ParkPipeUnlocked;
    if (!PipeClearStaleLock(Port, 2000)) {
        TYPEC_LOG(DPFLTR_WARNING_LEVEL, "port%u: stale pipehandler lock before DUMMY\n", Port->PortIndex);
    }

    /* Ensure dummy PHY is enabled before muxing onto it so DWC3 sees a live
     * dummy responder once PIPE_OVERRIDE is released. */
    PipeEnableDummyPhy(Ctx, Port);

    RegClear32(Port->Pipe, PIPE_OVERRIDE_VALUES, PIPE_OVERRIDE_VAL_RXDET0 | PIPE_OVERRIDE_VAL_RXDET1);
    RegSet32(Port->Pipe, PIPE_OVERRIDE, PIPE_OVERRIDE_RXVALID | PIPE_OVERRIDE_RXDETECT);

    if (doLock) {
        RegSet32(Port->Pipe, PIPE_LOCK_REQ, PIPE_LOCK_EN);
        if (!PollReg32(Port->Pipe, PIPE_LOCK_ACK, PIPE_LOCK_EN, PIPE_LOCK_EN, 2000)) {
            TYPEC_LOG(DPFLTR_WARNING_LEVEL, "port%u: pipe lock timeout before DUMMY\n", Port->PortIndex);
        }
    }

    PipeSetMux(Ctx, Port, PIPE_MUX_DATA_DUMMY, PIPE_MUX_CLK_DUMMY);

    if (doLock) {
        RegClear32(Port->Pipe, PIPE_LOCK_REQ, PIPE_LOCK_EN);
        (void)PollReg32(Port->Pipe, PIPE_LOCK_ACK, PIPE_LOCK_EN, 0, 2000);
    }

    RegMask32(Port->Pipe, PIPE_NONSELECTED_OVERRIDE, PIPE_NSO_NATIVE_PD_MASK, 2u);
    RegSet32(Port->Pipe, PIPE_NONSELECTED_OVERRIDE, PIPE_NSO_NATIVE_RESET);

    Port->PipeState = APPLE_TYPEC_PIPE_DUMMY;
    return STATUS_SUCCESS;
}

/* Exact T8122/T8142 USB3 host BIST dance (Linux atc.c:1477-1567) */
static NTSTATUS AtcPhyHostBistT8122(PAPPLE_TYPEC_PORT_STATE Port) {
    NTSTATUS err = STATUS_SUCCESS;

    RegSet32(Port->Core, ACIOPHY_BIST_CFG1, ACIOPHY_BIST_CFG1_CLK_EN);
    RegWrite32(Port->Core, ACIOPHY_BIST_OV1,
               ACIOPHY_BIST_OV1_RESET_N | (2u << ACIOPHY_BIST_OV1_PD_SHIFT));
    RegWrite32(Port->Core, ACIOPHY_BIST_OV2,
               ACIOPHY_BIST_OV2_RESET_N | ACIOPHY_BIST_OV2_PD);

    /* Phase 1 */
    RegSet32(Port->Core, ACIOPHY_BIST_CFG1, ACIOPHY_BIST_CFG1_USB_EN);
    if (!PollReg32(Port->Core, ACIOPHY_BIST_CFG1, ACIOPHY_BIST_CFG1_USB_EN, ACIOPHY_BIST_CFG1_USB_EN, 10000)) {
        err = (NTSTATUS)0xE0000011u;
    }
    RegClear32(Port->Core, ACIOPHY_BIST_CFG1, ACIOPHY_BIST_CFG1_USB_EN);
    if (!PollReg32(Port->Core, ACIOPHY_BIST_STATUS2, ACIOPHY_BIST_STATUS2_LN0, 0, 10000)) {
        TYPEC_LOG(DPFLTR_WARNING_LEVEL, "port%u: BIST STATUS2 phase 1 timeout (0x%x)\n",
                  Port->PortIndex, RegRead32(Port->Core, ACIOPHY_BIST_STATUS2));
        if (NT_SUCCESS(err)) err = (NTSTATUS)0xE0000012u;
    }

    RegSet32(Port->Core, ACIOPHY_BIST_CFG2, ACIOPHY_BIST_CFG2_STAT_RE);
    DelayUs(10);
    RegClear32(Port->Core, ACIOPHY_BIST_CFG2, ACIOPHY_BIST_CFG2_STAT_RE);

    RegMask32(Port->Core, ACIOPHY_BIST_OV1, ACIOPHY_BIST_OV1_PD_MASK, 3u << ACIOPHY_BIST_OV1_PD_SHIFT);
    DelayUs(10);

    /* Phase 2 */
    RegSet32(Port->Core, ACIOPHY_BIST_CFG1, ACIOPHY_BIST_CFG1_USB_EN);
    if (!PollReg32(Port->Core, ACIOPHY_BIST_CFG1, ACIOPHY_BIST_CFG1_USB_EN, ACIOPHY_BIST_CFG1_USB_EN, 10000)) {
        if (NT_SUCCESS(err)) err = (NTSTATUS)0xE0000021u;
    }
    RegClear32(Port->Core, ACIOPHY_BIST_CFG1, ACIOPHY_BIST_CFG1_USB_EN);
    if (!PollReg32(Port->Core, ACIOPHY_BIST_STATUS2, ACIOPHY_BIST_STATUS2_LN0, 0, 10000)) {
        TYPEC_LOG(DPFLTR_WARNING_LEVEL, "port%u: BIST STATUS2 phase 2 timeout (0x%x)\n",
                  Port->PortIndex, RegRead32(Port->Core, ACIOPHY_BIST_STATUS2));
        if (NT_SUCCESS(err)) err = (NTSTATUS)0xE0000022u;
    }

    RegSet32(Port->Core, ACIOPHY_BIST_CFG2, ACIOPHY_BIST_CFG2_STAT_RE);
    DelayUs(10);
    RegClear32(Port->Core, ACIOPHY_BIST_CFG2, ACIOPHY_BIST_CFG2_STAT_RE);

    /* atcphy_clear_nonselected_phy_reset */
    RegMask32(Port->Pipe, PIPE_NONSELECTED_OVERRIDE, PIPE_NSO_NATIVE_PD_MASK, 3u);
    RegClear32(Port->Pipe, PIPE_NONSELECTED_OVERRIDE, PIPE_NSO_NATIVE_RESET);

    /* Phase 3 */
    RegClear32(Port->Core, ACIOPHY_BIST_OV2, ACIOPHY_BIST_OV2_RESET_N | ACIOPHY_BIST_OV2_PD);
    RegSet32(Port->Core, ACIOPHY_BIST_CFG1, ACIOPHY_BIST_CFG1_USB_EN);
    if (!PollReg32(Port->Core, ACIOPHY_BIST_CFG1, ACIOPHY_BIST_CFG1_USB_EN, ACIOPHY_BIST_CFG1_USB_EN, 10000)) {
        if (NT_SUCCESS(err)) err = (NTSTATUS)0xE0000031u;
    }
    RegClear32(Port->Core, ACIOPHY_BIST_CFG1, ACIOPHY_BIST_CFG1_USB_EN);
    RegClear32(Port->Core, ACIOPHY_BIST_CFG1, ACIOPHY_BIST_CFG1_CLK_EN);
    return err;
}

static NTSTATUS PipeSwitchToUsb3Host(PAPPLE_TYPEC_DEVICE_CONTEXT Ctx, PAPPLE_TYPEC_PORT_STATE Port) {
    if (Port->Pipe == NULL || Port->Core == NULL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (Ctx->Profile != NULL && Ctx->Profile->IsT6050ComboPhy) {
        T6050_IO_CTX ioCtx;
        struct apple_t6050_usb_io ioOps;
        struct apple_t6050_usb_platform plat;
        T6050BuildPlatform(Ctx, Port, &ioCtx, &ioOps, &plat);
        int rc = apple_t6050_usb3_pipe_switch(&ioOps);
        if (rc != 0) {
            TYPEC_LOG(DPFLTR_WARNING_LEVEL, "port%u: T6050 PIPE USB3 switch failed rc=%d (aon=0x%x mux=0x%x)\n",
                      Port->PortIndex, rc, RegRead32(Port->Pipe, PIPE_AON_GEN),
                      RegRead32(Port->Pipe, PIPE_MUX_CTRL));
            return STATUS_IO_DEVICE_ERROR;
        }
        Port->PipeState = APPLE_TYPEC_PIPE_USB3;
        return STATUS_SUCCESS;
    }
    if (!PipeClearStaleLock(Port, 2000)) {
        return (NTSTATUS)0xE0000001u;
    }

    /* Ensure dummy PHY is enabled so the lock handshake ACKs */
    PipeEnableDummyPhy(Ctx, Port);

    RegClear32(Port->Pipe, PIPE_OVERRIDE_VALUES, PIPE_OVERRIDE_VAL_RXDET0 | PIPE_OVERRIDE_VAL_RXDET1);
    RegSet32(Port->Pipe, PIPE_OVERRIDE, PIPE_OVERRIDE_RXVALID | PIPE_OVERRIDE_RXDETECT);

    RegSet32(Port->Pipe, PIPE_LOCK_REQ, PIPE_LOCK_EN);
    if (!PollReg32(Port->Pipe, PIPE_LOCK_ACK, PIPE_LOCK_EN, PIPE_LOCK_EN, 6000)) {
        /* Matches AppleT8142USBXHCI / apple_t6050_usb3_pipe.h:61-66: when transitioning
         * from parked DUMMY, LOCK_ACK may not assert within 6 ms; proceed with BIST & mux. */
        TYPEC_LOG(DPFLTR_WARNING_LEVEL, "port%u: pipehandler lock timeout for USB3 (proceeding)\n",
                  Port->PortIndex);
    }

    NTSTATUS st = AtcPhyHostBistT8122(Port);
    if (!NT_SUCCESS(st)) {
        RegClear32(Port->Pipe, PIPE_OVERRIDE, PIPE_OVERRIDE_RXVALID | PIPE_OVERRIDE_RXDETECT);
        RegClear32(Port->Pipe, PIPE_LOCK_REQ, PIPE_LOCK_EN);
        (void)PollReg32(Port->Pipe, PIPE_LOCK_ACK, PIPE_LOCK_EN, 0, 2000);
        return st;
    }

    PipeSetMux(Ctx, Port, PIPE_MUX_DATA_USB3, PIPE_MUX_CLK_USB3);
    RegClear32(Port->Pipe, PIPE_OVERRIDE, PIPE_OVERRIDE_RXVALID | PIPE_OVERRIDE_RXDETECT);
    RegClear32(Port->Pipe, PIPE_LOCK_REQ, PIPE_LOCK_EN);
    if (!PollReg32(Port->Pipe, PIPE_LOCK_ACK, PIPE_LOCK_EN, 0, 5000)) {
        TYPEC_LOG(DPFLTR_WARNING_LEVEL, "port%u: pipehandler unlock timeout after USB3\n", Port->PortIndex);
    }

    uint32_t muxMask = Ctx->Profile->PipeMuxReadbackMask;
    uint32_t muxExp  = Ctx->Profile->PipeMuxUsb3Expected;
    uint32_t mux = RegRead32(Port->Pipe, PIPE_MUX_CTRL) & muxMask;
    if (mux != muxExp) {
        TYPEC_LOG(DPFLTR_ERROR_LEVEL, "port%u: USB3 mux readback 0x%x != 0x%x\n", Port->PortIndex, mux, muxExp);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    Dwc3ResetUsb3Pipe(Port);
    Port->PipeState = APPLE_TYPEC_PIPE_USB3;
    return STATUS_SUCCESS;
}

static NTSTATUS PipeSwitchToUsb4Routed(PAPPLE_TYPEC_DEVICE_CONTEXT Ctx, PAPPLE_TYPEC_PORT_STATE Port) {
    if (Port->Pipe == NULL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (Ctx->Profile != NULL && Ctx->Profile->IsT6050ComboPhy) {
        T6050_IO_CTX ioCtx;
        struct apple_t6050_usb_io ioOps;
        struct apple_t6050_usb_platform plat;
        T6050BuildPlatform(Ctx, Port, &ioCtx, &ioOps, &plat);
        int rc = apple_t6050_usb3_pipe_tunnel(&ioOps);
        if (rc != 0) {
            TYPEC_LOG(DPFLTR_WARNING_LEVEL, "port%u: T6050 PIPE USB4 tunnel failed rc=%d (aon=0x%x mux=0x%x)\n",
                      Port->PortIndex, rc, RegRead32(Port->Pipe, PIPE_AON_GEN),
                      RegRead32(Port->Pipe, PIPE_MUX_CTRL));
            return STATUS_IO_DEVICE_ERROR;
        }
        Port->PipeState = APPLE_TYPEC_PIPE_USB4;
        return STATUS_SUCCESS;
    }
    if (!PipeClearStaleLock(Port, 6000)) {
        return STATUS_IO_TIMEOUT;
    }

    RegClear32(Port->Pipe, PIPE_OVERRIDE_VALUES, PIPE_OVERRIDE_VAL_RXDET0 | PIPE_OVERRIDE_VAL_RXDET1);
    RegSet32(Port->Pipe, PIPE_OVERRIDE, PIPE_OVERRIDE_RXVALID | PIPE_OVERRIDE_RXDETECT);

    RegSet32(Port->Pipe, PIPE_LOCK_REQ, PIPE_LOCK_EN);
    if (!PollReg32(Port->Pipe, PIPE_LOCK_ACK, PIPE_LOCK_EN, PIPE_LOCK_EN, 6000)) {
        TYPEC_LOG(DPFLTR_WARNING_LEVEL, "port%u: pipehandler lock timeout for USB4 (proceeding per atc.c)\n",
                  Port->PortIndex);
    }

    PipeSetMux(Ctx, Port, PIPE_MUX_DATA_USB4, PIPE_MUX_CLK_USB4);
    RegClear32(Port->Pipe, PIPE_OVERRIDE, PIPE_OVERRIDE_RXVALID | PIPE_OVERRIDE_RXDETECT);

    RegClear32(Port->Pipe, PIPE_LOCK_REQ, PIPE_LOCK_EN);
    (void)PollReg32(Port->Pipe, PIPE_LOCK_ACK, PIPE_LOCK_EN, 0, 6000);

    uint32_t muxMask = Ctx->Profile->PipeMuxReadbackMask;
    uint32_t muxExp  = Ctx->Profile->PipeMuxUsb4Expected;
    uint32_t mux = RegRead32(Port->Pipe, PIPE_MUX_CTRL) & muxMask;
    if (mux != muxExp) {
        TYPEC_LOG(DPFLTR_ERROR_LEVEL, "port%u: USB4 mux readback 0x%x != 0x%x\n", Port->PortIndex, mux, muxExp);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    Port->PipeState = APPLE_TYPEC_PIPE_USB4;
    return STATUS_SUCCESS;
}

/*
 * Keep USB2PHY clocked in RUN mode underneath live Windows usbxhci.sys (DWC3)
 * and switch only USB2PHY_SIG between host signaling (EnableHost=TRUE) and
 * quiesced/no-VBUS signaling (EnableHost=FALSE).
 *
 * Cutting UTMI clocks via SIDDQ/CLK_GATES/ISOLATION while DWC3 is running
 * causes 5 s Stop Endpoint timeouts (controller internal reset) and xHCI
 * PrepareHardware / HCRST Code 10 failures on idle, settling, or UFP ports.
 */
static void AtcPhySetUsb2State(
    PAPPLE_TYPEC_DEVICE_CONTEXT Ctx,
    PAPPLE_TYPEC_PORT_STATE Port,
    BOOLEAN EnableHost
    )
{
    if (Port->Usb2Phy == NULL) {
        return;
    }

    uint32_t sigMask = 0u, sigVal = 0u;
    ntasi_typec_usb2_sig_target(Ctx->Profile->Usb2HostSigMask,
                                Ctx->Profile->Usb2HostVbusForce,
                                EnableHost ? true : false,
                                &sigMask, &sigVal);

    ntasi_typec_usb2_regs regs;
    regs.usbctl   = RegRead32(Port->Usb2Phy, USB2PHY_USBCTL);
    regs.ctl      = RegRead32(Port->Usb2Phy, USB2PHY_CTL);
    regs.misctune = RegRead32(Port->Usb2Phy, USB2PHY_MISCTUNE);
    if (ntasi_typec_usb2_is_clocked(&regs)) {
        uint32_t sig = RegRead32(Port->Usb2Phy, USB2PHY_SIG);
        BOOLEAN sigChanged = ((sig & sigMask) != sigVal) ? TRUE : FALSE;
        if (sigChanged) {
            RegMask32(Port->Usb2Phy, USB2PHY_SIG, sigMask, sigVal);
            DelayUs(10);
        }
        if (EnableHost && sigChanged) {
            /* Pulse USB2PHY_CTL_PORT_RESET briefly (20 us) when returning from
             * UFP/quiesced state so eUSB2 repeaters re-arm host attach detection. */
            RegSet32(Port->Usb2Phy, USB2PHY_CTL, USB2PHY_CTL_PORT_RESET);
            DelayUs(20);
            RegClear32(Port->Usb2Phy, USB2PHY_CTL, USB2PHY_CTL_PORT_RESET);
        }
        return;
    }

    ApplyHandoffSection(Ctx, AURA_USBC_SEC_ATCPHY_USB2_DFLT, (uint16_t)Port->PortIndex,
                        Port->Usb2Phy, Port->Usb2PhyLen);
    ApplyHandoffSection(Ctx, AURA_USBC_SEC_ATCPHY_USB2_HOST, (uint16_t)Port->PortIndex,
                        Port->Usb2Phy, Port->Usb2PhyLen);
    RegMask32(Port->Usb2Phy, USB2PHY_SIG, sigMask, sigVal);
    DelayUs(10);
    RegClear32(Port->Usb2Phy, USB2PHY_CTL, USB2PHY_CTL_SIDDQ);
    DelayUs(10);
    RegClear32(Port->Usb2Phy, USB2PHY_CTL, USB2PHY_CTL_RESET);
    DelayUs(10);
    RegClear32(Port->Usb2Phy, USB2PHY_CTL, USB2PHY_CTL_PORT_RESET);
    DelayUs(10);
    if (Port->Usb2Evt != NULL) {
        RegSet32(Port->Usb2Evt, 0x0, (1u << 0) | (1u << 3));
        DelayUs(10);
    }
    RegSet32(Port->Usb2Phy, USB2PHY_CTL, USB2PHY_CTL_APB_RESET_N);
    DelayUs(10);
    RegClear32(Port->Usb2Phy, USB2PHY_MISCTUNE, USB2PHY_MISCTUNE_CLK_GATES);
    DelayUs(5000);
    RegMask32(Port->Usb2Phy, USB2PHY_USBCTL, 0x7u, USB2PHY_USBCTL_RUN);
}

static void AtcPhyQuiesceUsb2Host(PAPPLE_TYPEC_DEVICE_CONTEXT Ctx, PAPPLE_TYPEC_PORT_STATE Port) {
    AtcPhySetUsb2State(Ctx, Port, FALSE);
}

static void AtcPhyEnsureUsb2HostOn(PAPPLE_TYPEC_DEVICE_CONTEXT Ctx, PAPPLE_TYPEC_PORT_STATE Port) {
    AtcPhySetUsb2State(Ctx, Port, TRUE);
}

static NTSTATUS AtcPhyPowerOff(PAPPLE_TYPEC_PORT_STATE Port) {
    if (Port->Core == NULL) {
        return STATUS_SUCCESS;
    }
    uint32_t pwr = RegRead32(Port->Core, ATCPHY_POWER_CTRL);
    if ((pwr & (ATCPHY_POWER_SLEEP_SMALL | ATCPHY_POWER_SLEEP_BIG | ATCPHY_POWER_APB_RESET_N)) == 0) {
        return STATUS_SUCCESS;
    }

    RegClear32(Port->Core, ATCPHY_POWER_CTRL, ATCPHY_POWER_PHY_RESET_N);
    RegClear32(Port->Core, ATCPHY_POWER_CTRL, ATCPHY_POWER_APB_RESET_N);
    RegSet32(Port->Core, ATCPHY_POWER_CTRL, ATCPHY_POWER_CLAMP_EN);

    RegClear32(Port->Core, ATCPHY_POWER_CTRL, ATCPHY_POWER_SLEEP_BIG);
    (void)PollReg32(Port->Core, ATCPHY_POWER_STAT, ATCPHY_POWER_SLEEP_BIG, 0, 5000);

    RegClear32(Port->Core, ATCPHY_POWER_CTRL, ATCPHY_POWER_SLEEP_SMALL);
    (void)PollReg32(Port->Core, ATCPHY_POWER_STAT, ATCPHY_POWER_SLEEP_SMALL, 0, 5000);

    return STATUS_SUCCESS;
}

static NTSTATUS AtcPhyPowerOn(PAPPLE_TYPEC_PORT_STATE Port) {
    if (Port->Core == NULL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    RegSet32(Port->Core, ATCPHY_MISC, ATCPHY_MISC_RESET_N);

    RegSet32(Port->Core, ATCPHY_POWER_CTRL, ATCPHY_POWER_SLEEP_SMALL);
    if (!PollReg32(Port->Core, ATCPHY_POWER_STAT, ATCPHY_POWER_SLEEP_SMALL, ATCPHY_POWER_SLEEP_SMALL, 100000)) {
        TYPEC_LOG(DPFLTR_ERROR_LEVEL, "port%u: ATCPHY SLEEP_SMALL timeout\n", Port->PortIndex);
        return STATUS_IO_TIMEOUT;
    }

    RegSet32(Port->Core, ATCPHY_POWER_CTRL, ATCPHY_POWER_SLEEP_BIG);
    if (!PollReg32(Port->Core, ATCPHY_POWER_STAT, ATCPHY_POWER_SLEEP_BIG, ATCPHY_POWER_SLEEP_BIG, 100000)) {
        TYPEC_LOG(DPFLTR_ERROR_LEVEL, "port%u: ATCPHY SLEEP_BIG timeout\n", Port->PortIndex);
        return STATUS_IO_TIMEOUT;
    }

    RegClear32(Port->Core, ATCPHY_POWER_CTRL, ATCPHY_POWER_CLAMP_EN);
    RegSet32(Port->Core, ATCPHY_POWER_CTRL, ATCPHY_POWER_APB_RESET_N);
    return STATUS_SUCCESS;
}

static void AtcPhyWakeCommonT8122(PAPPLE_TYPEC_PORT_STATE Port) {
    RegSet32(Port->Core, ACIOPHY_CFG0, ACIOPHY_CFG0_COMMON_SMALL);
    DelayUs(10);
    RegSet32(Port->Core, ACIOPHY_CFG0, ACIOPHY_CFG0_COMMON_SMALL_OV);
    DelayUs(10);
    RegSet32(Port->Core, ACIOPHY_CFG0, ACIOPHY_CFG0_COMMON_BIG);
    DelayUs(10);
    RegSet32(Port->Core, ACIOPHY_CFG0, ACIOPHY_CFG0_COMMON_BIG_OV);
    DelayUs(10);
    RegClear32(Port->Core, ACIOPHY_CFG0, ACIOPHY_CFG0_COMMON_CLAMP);
    DelayUs(10);
    RegSet32(Port->Core, ACIOPHY_CFG0, ACIOPHY_CFG0_COMMON_CLAMP_OV);
    DelayUs(10);
    RegSet32(Port->Core, AUS_COMMON_SHIM_BIAS, AUS_COMMON_SHIM_BGBIAS_OV);
    DelayUs(10);
}

static uint32_t T6050RunSteps(PAPPLE_TYPEC_PORT_STATE Port,
                              const struct apple_t6050_usb_platform *Plat,
                              const struct apple_t6050_usb_step *Steps,
                              unsigned int Count,
                              const char *Tag)
{
    for (unsigned int i = 0u; i < Count; i++) {
        if (apple_t6050_usb_phy_run(Plat, &Steps[i], 1u) != 0) {
            uint32_t code = 0xE0500000u | (((uint32_t)i & 0xFFu) << 8) | ((uint32_t)Steps[i].op & 0xFFu);
            TYPEC_LOG(DPFLTR_ERROR_LEVEL,
                      "port%u (t6050): %s failed at step=%u op=%u bank=%u off=0x%x code=0x%08x\n",
                      Port->PortIndex, Tag, i, Steps[i].op, Steps[i].bank, Steps[i].offset, code);
            return code;
        }
    }
    return 0u;
}

static void T6050Usb2PortReset(PAPPLE_TYPEC_PORT_STATE Port)
{
    if (Port->Usb2Phy == NULL) {
        return;
    }
    /* apple_t6050_usb2_reset.h: bank0+4 bit1 assert, wait 5 ms, release. */
    RegSet32(Port->Usb2Phy, USB2PHY_CTL, USB2PHY_CTL_PORT_RESET);
    DelayUs(5000u);
    RegClear32(Port->Usb2Phy, USB2PHY_CTL, USB2PHY_CTL_PORT_RESET);
}

static void T6050SetUsb2HostState(
    PAPPLE_TYPEC_DEVICE_CONTEXT Ctx,
    PAPPLE_TYPEC_PORT_STATE Port,
    struct apple_t6050_usb_platform *Plat,
    BOOLEAN EnableUsb2Host,
    BOOLEAN ForcePortReset
    )
{
    if (Port->ProxyUsb4Only || Port->Usb2Phy == NULL) {
        return;
    }
    if (!EnableUsb2Host) {
        if (Port->T6050Usb2Active) {
            (void)apple_t6050_usb2_stop(Plat);
            Port->T6050Usb2Active = FALSE;
        }
        Port->ActiveUsb2Host = FALSE;
        return;
    }

    uint32_t usbctl = RegRead32(Port->Usb2Phy, USB2PHY_USBCTL) & 0x7u;
    uint32_t sig = RegRead32(Port->Usb2Phy, USB2PHY_SIG);
    uint32_t vbusForce = Ctx->Profile->Usb2HostVbusForce;
    uint32_t hostSig = (Ctx->Profile->Usb2HostSigMask != 0u)
                           ? Ctx->Profile->Usb2HostSigMask
                           : USB2PHY_SIG_HOST;
    uint32_t wantSig = hostSig | vbusForce;
    if (!Port->T6050Usb2Active ||
        usbctl != USB2PHY_USBCTL_RUN ||
        (sig & (hostSig | USB2PHY_SIG_VBUS)) != wantSig) {
        RegClear32(Port->Usb2Phy, USB2PHY_SIG, USB2PHY_SIG_VBUS & ~vbusForce);
        uint32_t usb2Err = T6050RunSteps(Port, Plat, apple_t6050_usb2_host,
                                         (unsigned int)ARRAYSIZE(apple_t6050_usb2_host),
                                         "usb2-host");
        if (usb2Err != 0u) {
            TYPEC_LOG(DPFLTR_WARNING_LEVEL,
                      "port%u (t6050): usb2-host returned 0x%08x\n",
                      Port->PortIndex, usb2Err);
        }
        RegMask32(Port->Usb2Phy, USB2PHY_SIG,
                  hostSig | USB2PHY_SIG_VBUS, wantSig);
        Port->T6050Usb2Active = TRUE;
    }
    Port->ActiveUsb2Host = TRUE;
    if (ForcePortReset) {
        T6050Usb2PortReset(Port);
    }
}

static NTSTATUS AtcPhyConfigureModeT6050(
    PAPPLE_TYPEC_DEVICE_CONTEXT Ctx,
    PAPPLE_TYPEC_PORT_STATE Port,
    uint32_t Mode,
    BOOLEAN Flipped,
    BOOLEAN EnableUsb2Host
    )
{
    T6050_IO_CTX ioCtx;
    struct apple_t6050_usb_io ioOps;
    struct apple_t6050_usb_platform plat;
    uint32_t prevMode = Port->ActivePhyMode;
    BOOLEAN prevUsb2Host = Port->ActiveUsb2Host;
    T6050BuildPlatform(Ctx, Port, &ioCtx, &ioOps, &plat);

    T6050EnsurePortDomains(Ctx, Port);

    if (Mode == APPLE_TYPEC_MODE_OFF) {
        T6050ComboStop(Ctx, Port);
        if (!EnableUsb2Host || Ctx->Profile->PowerOffUsb2WhenIdle) {
            T6050SetUsb2HostState(Ctx, Port, &plat, FALSE, FALSE);
        }
        Port->ActivePhyMode = APPLE_TYPEC_MODE_OFF;
        Port->ActiveFlipped = Flipped;
        Port->ReconfigCount++;
        Port->LastError = 0;
        TYPEC_LOG(DPFLTR_INFO_LEVEL, "port%u (t6050): mode=OFF mux=0x%x\n",
                  Port->PortIndex, Port->Pipe ? RegRead32(Port->Pipe, PIPE_MUX_CTRL) : 0u);
        return STATUS_SUCCESS;
    }

    T6050SetUsb2HostState(Ctx, Port, &plat, EnableUsb2Host,
                          (prevMode == APPLE_TYPEC_MODE_OFF || !prevUsb2Host || Port->ReconfigCount == 0u));

    if (Mode == APPLE_TYPEC_MODE_USB2) {
        T6050ComboStop(Ctx, Port);
        Port->ActivePhyMode = APPLE_TYPEC_MODE_USB2;
        Port->ActiveFlipped = Flipped;
        Port->ReconfigCount++;
        Port->LastError = 0;
        TYPEC_LOG(DPFLTR_INFO_LEVEL, "port%u (t6050): mode=USB2 mux=0x%x\n",
                  Port->PortIndex, Port->Pipe ? RegRead32(Port->Pipe, PIPE_MUX_CTRL) : 0u);
        return STATUS_SUCCESS;
    }

    if (Mode == APPLE_TYPEC_MODE_USB3) {
        if (!Port->T6050Usb3Prepared && !Port->T6050CioPrepared &&
            Port->Core != NULL &&
            Port->CoreLen >= T6050_ATC_RESET_OFF + 4u &&
            Port->CoreLen >= T6050_ATC_CPU_CTRL_BANK_OFF + T6050_ATC_CPU_CONTROL + 4u &&
            (RegRead32(Port->Core, T6050_ATC_RESET_OFF) & 0xFu) == 0xBu &&
            (!Port->ProxyUsb4Only && Port->Pipe != NULL &&
             (RegRead32(Port->Pipe, PIPE_MUX_CTRL) & 0x73u) == 0x10u) &&
            (RegRead32(Port->Core + T6050_ATC_CPU_CTRL_BANK_OFF, T6050_ATC_CPU_CONTROL) &
             T6050_ATC_CPU_RUN) != 0u) {
            Port->T6050Usb3Prepared = TRUE;
            Port->T6050FwRunning = TRUE;
            Port->PipeState = APPLE_TYPEC_PIPE_USB3;
            Port->ActivePhyMode = Mode;
            Port->ActiveFlipped = Flipped;
            Port->ReconfigCount++;
            Port->LastError = 0;
            TYPEC_LOG(DPFLTR_INFO_LEVEL, "port%u (t6050): adopted live USB3 PHY session (flip=%u mux=0x%x)\n",
                      Port->PortIndex, Flipped ? 1u : 0u, RegRead32(Port->Pipe, PIPE_MUX_CTRL));
            return STATUS_SUCCESS;
        }
        T6050ComboStop(Ctx, Port);
        uint32_t errCode = Flipped
                               ? T6050RunSteps(Port, &plat, apple_t6050_usb3_init_reverse,
                                               (unsigned int)ARRAYSIZE(apple_t6050_usb3_init_reverse), "usb3-rev")
                               : T6050RunSteps(Port, &plat, apple_t6050_usb3_init_normal,
                                               (unsigned int)ARRAYSIZE(apple_t6050_usb3_init_normal), "usb3-norm");
        if (errCode != 0u) {
            uint32_t tnbl = (Port->CoreLen >= T6050_ATC_RESET_OFF + 4u &&
                             (RegRead32(Port->Core, T6050_ATC_RESET_OFF) & 0xFu) == 0xBu)
                                ? RegRead32(Port->Core, 0x260u)
                                : 0u;
            TYPEC_LOG(DPFLTR_ERROR_LEVEL, "port%u (t6050): USB3 PHY init failed code=0x%08x (bank2+0x260=0x%x)\n",
                      Port->PortIndex, errCode, tnbl);
            Port->LastError = errCode;
            return (NTSTATUS)errCode;
        }
        T6050FwDrainMailbox(Port);
        Port->T6050Usb3Prepared = TRUE;
        if (!Port->ProxyUsb4Only && Port->Pipe != NULL) {
            (void)ApplyHandoffSection(Ctx, AURA_USBC_SEC_DWC3_PIPEHANDLER,
                                      (uint16_t)Port->PortIndex, Port->Pipe, Port->PipeLen);
            NTSTATUS st = PipeSwitchToUsb3Host(Ctx, Port);
            if (!NT_SUCCESS(st)) {
                TYPEC_LOG(DPFLTR_WARNING_LEVEL,
                          "port%u (t6050): USB3 PHY ready but PIPE switch returned 0x%08x (aon=0x%x mux=0x%x)\n",
                          Port->PortIndex, st, RegRead32(Port->Pipe, PIPE_AON_GEN),
                          RegRead32(Port->Pipe, PIPE_MUX_CTRL));
                Port->LastError = (uint32_t)st;
                Port->ActivePhyMode = Mode;
                Port->ActiveFlipped = Flipped;
                Port->ReconfigCount++;
                return st;
            }
        }
        Port->ActivePhyMode = Mode;
        Port->ActiveFlipped = Flipped;
        Port->ReconfigCount++;
        Port->LastError = 0;
        TYPEC_LOG(DPFLTR_INFO_LEVEL, "port%u (t6050): mode=USB3 flip=%u mux=0x%x tnbl=0x%x\n",
                  Port->PortIndex, Flipped ? 1u : 0u,
                  Port->Pipe ? RegRead32(Port->Pipe, PIPE_MUX_CTRL) : 0u,
                  RegRead32(Port->Core, 0x260u));
        return STATUS_SUCCESS;
    }

    if (Mode == APPLE_TYPEC_MODE_USB4) {
        T6050ComboStop(Ctx, Port);
        uint32_t errCode = Flipped
                               ? T6050RunSteps(Port, &plat, apple_t6050_cio_init_reverse,
                                               (unsigned int)ARRAYSIZE(apple_t6050_cio_init_reverse), "cio-rev")
                               : T6050RunSteps(Port, &plat, apple_t6050_cio_init_normal,
                                               (unsigned int)ARRAYSIZE(apple_t6050_cio_init_normal), "cio-norm");
        if (errCode != 0u) {
            uint32_t tnbl = (Port->CoreLen >= T6050_ATC_RESET_OFF + 4u &&
                             (RegRead32(Port->Core, T6050_ATC_RESET_OFF) & 0xFu) == 0xBu)
                                ? RegRead32(Port->Core, 0x260u)
                                : 0u;
            TYPEC_LOG(DPFLTR_ERROR_LEVEL, "port%u (t6050): CIO PHY init failed code=0x%08x (bank2+0x260=0x%x)\n",
                      Port->PortIndex, errCode, tnbl);
            Port->LastError = errCode;
            return (NTSTATUS)errCode;
        }
        T6050FwDrainMailbox(Port);
        Port->T6050CioPrepared = TRUE;
        T6050ParkDpTunnelClocks(Ctx, Port);
        Port->ActivePhyMode = Mode;
        Port->ActiveFlipped = Flipped;
        Port->ReconfigCount++;
        Port->LastError = 0;
        TYPEC_LOG(DPFLTR_INFO_LEVEL, "port%u (t6050): mode=USB4(CIO) flip=%u mux=0x%x tnbl=0x%x\n",
                  Port->PortIndex, Flipped ? 1u : 0u,
                  Port->Pipe ? RegRead32(Port->Pipe, PIPE_MUX_CTRL) : 0u,
                  RegRead32(Port->Core, 0x260u));
        return STATUS_SUCCESS;
    }

    Port->ActivePhyMode = Mode;
    Port->ActiveFlipped = Flipped;
    Port->ActiveDpTwoLane = FALSE;
    Port->ReconfigCount++;
    Port->LastError = (uint32_t)STATUS_NOT_SUPPORTED;
    return STATUS_NOT_SUPPORTED;
}

static void AtcPhyFinishDeferredUsb2Bringup(
    PAPPLE_TYPEC_DEVICE_CONTEXT Ctx,
    PAPPLE_TYPEC_PORT_STATE Port,
    BOOLEAN DeferUsb2Bringup,
    BOOLEAN Usb2NeedsOffDelay
    )
{
    if (!DeferUsb2Bringup) {
        return;
    }
    if (Usb2NeedsOffDelay) {
        DelayUs(1000);
    }
    AtcPhySetUsb2State(Ctx, Port, TRUE);
    Port->ActiveUsb2Host = TRUE;
}

/*
 * When leaving an active USB3 session (unplug or mode switch), a selectively
 * suspended SuperSpeed device leaves DWC3's root port parked in U3 (0x263).
 * Switching PIPE directly to DUMMY freezes DWC3 in U3 indefinitely because
 * DUMMY does not signal far-end termination loss out of P3, and setting
 * ACIOPHY_CROSSBAR_OFF disables USB3 PMA receiver detection.
 *
 * Briefly bringing up a fresh USB3 PHY on the opposite lane orientation
 * (!ActiveFlipped, open circuit on physical unplug and on single-sided
 * USB3/USB3+DP cables) wakes DWC3 out of U3 onto an unconnected receiver so
 * xHCI cleanly transitions U3 -> RxDetect (CCS=0, CSC=1) (~46 ms on T6030)
 * and tears down any suspended SuperSpeed hub before PIPE parks on DUMMY.
 */
static void AtcPhyForceUsb3Disconnect(PAPPLE_TYPEC_DEVICE_CONTEXT Ctx, PAPPLE_TYPEC_PORT_STATE Port) {
    if (Port->Core == NULL || Port->Pipe == NULL) {
        return;
    }
    BOOLEAN pulseFlip = !Port->ActiveFlipped;
    uint16_t p = (uint16_t)Port->PortIndex;

    (void)PipeSwitchToDummy(Ctx, Port, TRUE);
    (void)AtcPhyPowerOff(Port);
    DelayUs(100);
    if (!NT_SUCCESS(AtcPhyPowerOn(Port))) {
        return;
    }
    (void)ApplyHandoffSection(Ctx, AURA_USBC_SEC_ATCPHY_AXI2AF, p,
                              Port->Axi2af, Port->Axi2afLen);
    (void)ApplyHandoffSection(Ctx, AURA_USBC_SEC_ATCPHY_COMMON_B, p,
                              Port->Core, Port->CoreLen);
    (void)ApplyHandoffSection(Ctx,
                              pulseFlip ? AURA_USBC_SEC_ATCPHY_LANE1_USB
                                        : AURA_USBC_SEC_ATCPHY_LANE0_USB,
                              p, Port->Core, Port->CoreLen);
    if (Port->Lioa != NULL) {
        (void)ApplyHandoffSection(Ctx, AURA_USBC_SEC_ATCPHY_LIOA, p,
                                  Port->Lioa, Port->LioaLen);
    }
    AtcPhyWakeCommonT8122(Port);

    uint32_t laneMode = pulseFlip ? ((2u << 0) | (2u << 3) | (1u << 6) | (1u << 9))
                                  : ((1u << 0) | (1u << 3) | (2u << 6) | (2u << 9));
    uint32_t crossbar = pulseFlip ? ACIOPHY_CROSSBAR_USB3_SWAP : ACIOPHY_CROSSBAR_USB3_DP;
    RegMask32(Port->Core, ACIOPHY_LANE_MODE_T8122, 0xFFFu, laneMode);
    RegMask32(Port->Core, ACIOPHY_CROSSBAR_T8122, 0x3FFFFu, crossbar);
    if (pulseFlip) {
        RegSet32(Port->Core, ATCPHY_MISC, (1u << 2));
    } else {
        RegClear32(Port->Core, ATCPHY_MISC, (1u << 2));
    }

    RegSet32(Port->Core, ATCPHY_POWER_CTRL, ATCPHY_POWER_PHY_RESET_N);
    if (!PollReg32(Port->Core, AUS_COMMON_DIG_RCAL1, AUS_COMMON_DIG_RCAL1_DONE,
                   AUS_COMMON_DIG_RCAL1_DONE, 100000)) {
        return;
    }
    if (NT_SUCCESS(PipeSwitchToUsb3Host(Ctx, Port))) {
        /* 400 ms covers both U3->RxDetect (~46 ms) and U0->Polling->RxDetect (tPollingLFPS = 360 ms).
         * Poll PlugPresent every 50 ms so rapid physical replugs break out after the initial
         * 50 ms U3->RxDetect window instead of stalling on the opposite lane while VBUS is on. */
        for (uint32_t step = 0u; step < 8u && !Ctx->Stopping; step++) {
            LARGE_INTEGER settle;
            settle.QuadPart = -(50LL * 10000LL);
            KeDelayExecutionThread(KernelMode, FALSE, &settle);
            if (Port->HpmUsid != 0xFFu) {
                uint32_t stReg = 0u;
                if (NT_SUCCESS(Ace3ReadReg(Ctx, Port, ACE3_REG_STATUS, (uint8_t *)&stReg, 4)) &&
                    (stReg & ACE3_STATUS_PLUG_PRESENT) != 0u) {
                    break;
                }
            }
        }
    }
}

static NTSTATUS AtcPhyConfigureMode(
    PAPPLE_TYPEC_DEVICE_CONTEXT Ctx,
    PAPPLE_TYPEC_PORT_STATE Port,
    uint32_t Mode,
    BOOLEAN Flipped,
    BOOLEAN EnableUsb2Host,
    BOOLEAN DpTwoLane
    )
{
    NTSTATUS st;
    uint16_t p = (uint16_t)Port->PortIndex;
    BOOLEAN deferUsb2Bringup = FALSE;
    BOOLEAN usb2NeedsOffDelay = FALSE;

    if (Ctx->Profile != NULL && Ctx->Profile->IsT6050ComboPhy) {
        return AtcPhyConfigureModeT6050(Ctx, Port, Mode, Flipped, EnableUsb2Host);
    }

    /* On a proxy-shared port, Aura owns USB2PHY, DWC3, and PIPEHANDLER.
     * Never touch USB2 or PIPE; only power/configure the high-speed ACIOPHY core
     * for USB4/TBT or DisplayPort Alt Mode (4-lane or Pin Assignment D 2-lane). */
    /* Fixed built-in HDMI port (atc-phyN port-type=6) has no USB2PHY/PIPEHANDLER/HPM. */
    if (Port->FixedHdmi) {
        if (Ctx->Profile != NULL && Ctx->Profile->SupportsDpAltMode && Port->Core != NULL) {
            volatile uint8_t *xbar = PortDpxbarBase(Ctx->Profile, Port);
            if (Port->DpXbarLinkUp && xbar != NULL) {
                (void)TypecDpxbarLinkDown(Ctx->Profile->DpXbarKind, xbar, Port->DpXbarState);
                Port->DpXbarLinkUp = FALSE;
            }
            if (Port->DpLinkRateMbps != 0u || Port->DpActivePairs != 0u) {
                (void)AtcT8122DpLinkStop(Port->Core, Port->DpActivePairs);
                Port->DpLinkRateMbps = 0u;
                Port->DpActivePairs = 0u;
            }
            if (Port->DpAuxOn) {
                AtcT8122DpAuxOff(Port->Core);
                Port->DpAuxOn = FALSE;
            }
            Port->DpXbarRouted = FALSE;
        }
        if (Mode != APPLE_TYPEC_MODE_DP) {
            (void)AtcPhyPowerOff(Port);
            Port->ActivePhyMode = APPLE_TYPEC_MODE_OFF;
            Port->ActiveFlipped = Flipped;
            Port->ActiveDpTwoLane = FALSE;
            Port->ReconfigCount++;
            TYPEC_LOG(DPFLTR_INFO_LEVEL, "port%u (fixed-hdmi): configured mode=OFF\n", Port->PortIndex);
            return STATUS_SUCCESS;
        }
    } else if (Port->ProxyUsb4Only) {
        if (Ctx->Profile != NULL && Ctx->Profile->SupportsDpAltMode && Port->Core != NULL) {
            volatile uint8_t *xbar = PortDpxbarBase(Ctx->Profile, Port);
            if (Port->DpXbarLinkUp && xbar != NULL) {
                (void)TypecDpxbarLinkDown(Ctx->Profile->DpXbarKind, xbar, Port->DpXbarState);
                Port->DpXbarLinkUp = FALSE;
            }
            if (Port->DpLinkRateMbps != 0u || Port->DpActivePairs != 0u) {
                (void)AtcT8122DpLinkStop(Port->Core, Port->DpActivePairs);
                Port->DpLinkRateMbps = 0u;
                Port->DpActivePairs = 0u;
            }
            if (Port->DpAuxOn) {
                AtcT8122DpAuxOff(Port->Core);
                Port->DpAuxOn = FALSE;
                Port->DpConnGen++;
            }
            Port->DpXbarRouted = FALSE;
        }
        BOOLEAN allowProxyDp = (Mode == APPLE_TYPEC_MODE_DP &&
                                Ctx->Profile != NULL && Ctx->Profile->SupportsDpAltMode);
        if (Mode != APPLE_TYPEC_MODE_USB4 && !allowProxyDp) {
            /* Power off the high-speed ATCPHY core whenever mapped: callers
             * clear ActivePhyMode to OFF before NotifyUsb4Quiesce(), and
             * AtcPhyPowerOff() early-returns if already powered down while
             * leaving USB2PHY and PIPEHANDLER untouched. */
            if (Port->Core != NULL) {
                (void)AtcPhyPowerOff(Port);
            }
            Port->ActivePhyMode = APPLE_TYPEC_MODE_OFF;
            Port->ActiveFlipped = Flipped;
            Port->ActiveDpTwoLane = FALSE;
            Port->ReconfigCount++;
            TYPEC_LOG(DPFLTR_INFO_LEVEL, "port%u (proxy-usb4): configured mode=OFF (USB2 proxy untouched)\n",
                      Port->PortIndex);
            return STATUS_SUCCESS;
        }
    } else {
        /* Adopt an already-live USB3 session on first configure (driver reload or
         * boot handoff) instead of power-cycling ATCPHY underneath mounted xHCI
         * SuperSpeed devices. */
        if (Mode == APPLE_TYPEC_MODE_USB3 &&
            EnableUsb2Host &&
            Port->ReconfigCount == 0u &&
            Port->Core != NULL &&
            Port->Pipe != NULL) {
            uint32_t wantLaneMode = Flipped ? ((2u << 0) | (2u << 3) | (1u << 6) | (1u << 9))
                                            : ((1u << 0) | (1u << 3) | (2u << 6) | (2u << 9));
            uint32_t wantCrossbar = Flipped ? ACIOPHY_CROSSBAR_USB3_SWAP : ACIOPHY_CROSSBAR_USB3_DP;
            uint32_t misc = RegRead32(Port->Core, ATCPHY_MISC);
            uint32_t pstat = RegRead32(Port->Core, ATCPHY_POWER_STAT);
            uint32_t rcal = RegRead32(Port->Core, AUS_COMMON_DIG_RCAL1);
            uint32_t curLane = RegRead32(Port->Core, ACIOPHY_LANE_MODE_T8122) & 0xFFFu;
            uint32_t curXbar = RegRead32(Port->Core, ACIOPHY_CROSSBAR_T8122) & 0x3FFFFu;
            uint32_t curMux = RegRead32(Port->Pipe, PIPE_MUX_CTRL) & Ctx->Profile->PipeMuxReadbackMask;
            BOOLEAN curFlip = ((misc & (1u << 2)) != 0u) ? TRUE : FALSE;
            if ((misc & ATCPHY_MISC_RESET_N) != 0u &&
                curFlip == Flipped &&
                (pstat & (ATCPHY_POWER_SLEEP_SMALL | ATCPHY_POWER_SLEEP_BIG)) ==
                    (ATCPHY_POWER_SLEEP_SMALL | ATCPHY_POWER_SLEEP_BIG) &&
                (rcal & AUS_COMMON_DIG_RCAL1_DONE) != 0u &&
                curLane == wantLaneMode &&
                curXbar == wantCrossbar &&
                curMux == Ctx->Profile->PipeMuxUsb3Expected) {
                AtcPhyEnsureUsb2HostOn(Ctx, Port);
                Port->ActiveUsb2Host = TRUE;
                Port->PipeState = APPLE_TYPEC_PIPE_USB3;
                Port->ActivePhyMode = APPLE_TYPEC_MODE_USB3;
                Port->ActiveFlipped = Flipped;
                Port->ActiveDpTwoLane = FALSE;
                Port->ReconfigCount++;
                Port->LastError = 0;
                TYPEC_LOG(DPFLTR_INFO_LEVEL,
                          "port%u: adopted live USB3 PHY session (flip=%u mux=0x%x)\n",
                          Port->PortIndex, Flipped ? 1u : 0u, curMux);
                return STATUS_SUCCESS;
            }
        }

        /* Always park PIPE on DUMMY before changing high-speed lane mode. */
        if (Port->PipeState != APPLE_TYPEC_PIPE_DUMMY) {
            if (Port->PipeState == APPLE_TYPEC_PIPE_USB3 &&
                Mode != APPLE_TYPEC_MODE_USB3) {
                AtcPhyForceUsb3Disconnect(Ctx, Port);
            }
            (void)PipeSwitchToDummy(Ctx, Port, TRUE);
        }

        if (!EnableUsb2Host) {
            AtcPhyQuiesceUsb2Host(Ctx, Port);
            Port->ActiveUsb2Host = FALSE;
        } else if (Ctx->Profile->PowerOffUsb2WhenIdle) {
            if (Mode == APPLE_TYPEC_MODE_OFF) {
                AtcPhyQuiesceUsb2Host(Ctx, Port);
                Port->ActiveUsb2Host = FALSE;
            } else {
                if (Port->ActivePhyMode == APPLE_TYPEC_MODE_OFF ||
                    !Port->ActiveUsb2Host ||
                    Port->ReconfigCount == 0u) {
                    AtcPhyQuiesceUsb2Host(Ctx, Port);
                    Port->ActiveUsb2Host = FALSE;
                    usb2NeedsOffDelay = TRUE;
                }
                /* Defer USB2PHY host bring-up until after ATCPHY/USB3 PIPE setup so
                 * ATCPHY power-on does not glitch USB2 and HUB3 links before HUB2
                 * powers downstream ports. */
                deferUsb2Bringup = TRUE;
            }
        } else if (Mode != APPLE_TYPEC_MODE_OFF && !Port->ActiveUsb2Host) {
            /* Defer USB2 host re-enable until after ATCPHY/RCAL1 so ATCPHY
             * power transitions do not glitch USB2 bring-up. */
            deferUsb2Bringup = TRUE;
        } else {
            AtcPhySetUsb2State(Ctx, Port, TRUE);
            Port->ActiveUsb2Host = TRUE;
        }

        /* Stop any active DP link/AUX before power cycling ATCPHY core */
        if (Ctx->Profile != NULL && Ctx->Profile->SupportsDpAltMode && Port->Core != NULL) {
            volatile uint8_t *xbar = PortDpxbarBase(Ctx->Profile, Port);
            if (Port->DpXbarLinkUp && xbar != NULL) {
                (void)TypecDpxbarLinkDown(Ctx->Profile->DpXbarKind, xbar, Port->DpXbarState);
                Port->DpXbarLinkUp = FALSE;
            }
            if (Port->DpLinkRateMbps != 0u || Port->DpActivePairs != 0u) {
                (void)AtcT8122DpLinkStop(Port->Core, Port->DpActivePairs);
                Port->DpLinkRateMbps = 0u;
                Port->DpActivePairs = 0u;
            }
            if (Port->DpAuxOn) {
                AtcT8122DpAuxOff(Port->Core);
                Port->DpAuxOn = FALSE;
            }
            Port->DpXbarRouted = FALSE;
        }

        if (Mode == APPLE_TYPEC_MODE_OFF || Mode == APPLE_TYPEC_MODE_USB2) {
            (void)AtcPhyPowerOff(Port);
            PipeEnableDummyPhy(Ctx, Port);
            AtcPhyFinishDeferredUsb2Bringup(Ctx, Port, deferUsb2Bringup, usb2NeedsOffDelay);
            Port->ActivePhyMode = Mode;
            Port->ActiveFlipped = Flipped;
            Port->ActiveDpTwoLane = FALSE;
            Port->ReconfigCount++;
            TYPEC_LOG(DPFLTR_INFO_LEVEL, "port%u: configured mode=%u (USB2/OFF) mux=0x%x\n",
                      Port->PortIndex, Mode, RegRead32(Port->Pipe, PIPE_MUX_CTRL));
            return STATUS_SUCCESS;
        }
    }

    /* Clean power cycle of ATCPHY core before programming new lanes */
    (void)AtcPhyPowerOff(Port);
    DelayUs(100);
    st = AtcPhyPowerOn(Port);
    if (!NT_SUCCESS(st)) {
        AtcPhyFinishDeferredUsb2Bringup(Ctx, Port, deferUsb2Bringup, usb2NeedsOffDelay);
        Port->LastError = (uint32_t)st;
        return st;
    }

    /* Apply live iBoot ADT tunables from 'AUCT' reserved handoff (or live ADT for fixed HDMI) */
    ULONG nAxi = ApplyHandoffSection(Ctx, AURA_USBC_SEC_ATCPHY_AXI2AF, p, Port->Axi2af, Port->Axi2afLen);
    ULONG nCmn = ApplyHandoffSection(Ctx, AURA_USBC_SEC_ATCPHY_COMMON_B, p, Port->Core, Port->CoreLen);
    if (nAxi == 0u && Port->AdtAxiTunables != NULL && Port->Axi2af != NULL) {
        for (uint32_t ti = 0u; ti < Port->AdtAxiTunableCount; ti++) {
            uint32_t off = Port->AdtAxiTunables[ti].Offset;
            if ((off & 3u) == 0u && off + 4u <= Port->Axi2afLen) {
                RegMask32(Port->Axi2af, off, Port->AdtAxiTunables[ti].Mask, Port->AdtAxiTunables[ti].Value);
                nAxi++;
            }
        }
    }
    if (nCmn == 0u && Port->AdtCmnTunables != NULL && Port->Core != NULL) {
        for (uint32_t ti = 0u; ti < Port->AdtCmnTunableCount; ti++) {
            uint32_t off = Port->AdtCmnTunables[ti].Offset;
            if ((off & 3u) == 0u && off + 4u <= Port->CoreLen) {
                RegMask32(Port->Core, off, Port->AdtCmnTunables[ti].Mask, Port->AdtCmnTunables[ti].Value);
                nCmn++;
            }
        }
    }
    ULONG nLn = 0;

    if (Mode == APPLE_TYPEC_MODE_USB3) {
        uint16_t laneSec = Flipped ? AURA_USBC_SEC_ATCPHY_LANE1_USB : AURA_USBC_SEC_ATCPHY_LANE0_USB;
        nLn = ApplyHandoffSection(Ctx, laneSec, p, Port->Core, Port->CoreLen);
    } else if (Mode == APPLE_TYPEC_MODE_USB4) {
        nLn += ApplyHandoffSection(Ctx, AURA_USBC_SEC_ATCPHY_LANE0_CIO, p, Port->Core, Port->CoreLen);
        nLn += ApplyHandoffSection(Ctx, AURA_USBC_SEC_ATCPHY_LANE1_CIO, p, Port->Core, Port->CoreLen);
    }
    if (Port->Lioa != NULL && (Mode == APPLE_TYPEC_MODE_DP || Mode == APPLE_TYPEC_MODE_USB3)) {
        nAxi += ApplyHandoffSection(Ctx, AURA_USBC_SEC_ATCPHY_LIOA, p, Port->Lioa, Port->LioaLen);
    }

    BOOLEAN wakeAndRcal = (Ctx->Profile->WakeAndRcalAllModes ||
                           Mode == APPLE_TYPEC_MODE_USB3 ||
                           Mode == APPLE_TYPEC_MODE_DP);
    if (wakeAndRcal) {
        AtcPhyWakeCommonT8122(Port);
    }

    /* Configure T8122/T8142 LANE_MODE (0x60) & CROSSBAR (0x64) */
    uint32_t laneMode = 0;
    uint32_t crossbar = ACIOPHY_CROSSBAR_OFF;
    if (Mode == APPLE_TYPEC_MODE_USB3) {
        /* 3-bit fields: RX0[2:0], TX0[5:3], RX1[8:6], TX1[11:9] (USB4=0, USB3=1, DP=2, OFF=3) */
        laneMode = Flipped ? ((2u << 0) | (2u << 3) | (1u << 6) | (1u << 9))
                           : ((1u << 0) | (1u << 3) | (2u << 6) | (2u << 9));
        crossbar = Flipped ? ACIOPHY_CROSSBAR_USB3_SWAP : ACIOPHY_CROSSBAR_USB3_DP;
    } else if (Mode == APPLE_TYPEC_MODE_USB4) {
        laneMode = 0u; /* all 4 sublanes = USB4 (0) */
        crossbar = Flipped ? ACIOPHY_CROSSBAR_USB4_SWAP : ACIOPHY_CROSSBAR_USB4;
    } else if (Mode == APPLE_TYPEC_MODE_DP) {
        if (DpTwoLane) {
            /* Pin Assignment D (2-lane DP + USB3): route DP lanes 0/1 to the DP pair
             * and keep the USB3 pair OFF (3u) (for proxy-shared ports where Aura owns
             * USB2/PIPE, and non-proxy UFP ports where host USB3 is gated off). */
            laneMode = Flipped ? ((2u << 0) | (2u << 3) | (3u << 6) | (3u << 9))
                               : ((3u << 0) | (3u << 3) | (2u << 6) | (2u << 9));
            crossbar = Flipped ? ACIOPHY_CROSSBAR_USB3_SWAP : ACIOPHY_CROSSBAR_USB3_DP;
        } else {
            /* All 4 sublanes = DP (2) */
            laneMode = (2u << 0) | (2u << 3) | (2u << 6) | (2u << 9);
            crossbar = Flipped ? ACIOPHY_CROSSBAR_DP_SWAP : ACIOPHY_CROSSBAR_DP;
        }
    }

    RegMask32(Port->Core, ACIOPHY_LANE_MODE_T8122, 0xFFFu, laneMode);
    RegMask32(Port->Core, ACIOPHY_CROSSBAR_T8122, 0x3FFFFu, crossbar);
    /* ATCPHY_MISC_LANE_SWAP (BIT2): set only for flipped USB3; intentionally clear for USB4 (Linux atc.c:1156) */
    if (Mode == APPLE_TYPEC_MODE_USB3 && Flipped) {
        RegSet32(Port->Core, ATCPHY_MISC, (1u << 2));
    } else {
        RegClear32(Port->Core, ATCPHY_MISC, (1u << 2));
    }

    /* Release PHY reset and wait for RCAL1 calibration done (Linux atc.c:4287-4308) */
    RegSet32(Port->Core, ATCPHY_POWER_CTRL, ATCPHY_POWER_PHY_RESET_N);
    if (wakeAndRcal &&
        !PollReg32(Port->Core, AUS_COMMON_DIG_RCAL1, AUS_COMMON_DIG_RCAL1_DONE,
                   AUS_COMMON_DIG_RCAL1_DONE, 100000)) {
        TYPEC_LOG(DPFLTR_ERROR_LEVEL, "port%u: RCAL1 calibration timeout (mode=%u, RCAL1=0x%x)\n",
                  Port->PortIndex, Mode, RegRead32(Port->Core, AUS_COMMON_DIG_RCAL1));
        AtcPhyFinishDeferredUsb2Bringup(Ctx, Port, deferUsb2Bringup, usb2NeedsOffDelay);
        Port->LastError = (uint32_t)STATUS_IO_TIMEOUT;
        return STATUS_IO_TIMEOUT;
    }

    /* Finish deferred USB2 bring-up AFTER ATCPHY power-on and RCAL1 complete
     * (so PHY rail transitions do not glitch USB2), and BEFORE
     * PipeSwitchToUsb3Host() wakes the xHCI root hub out of D2. */
    AtcPhyFinishDeferredUsb2Bringup(Ctx, Port, deferUsb2Bringup, usb2NeedsOffDelay);

    if (Mode == APPLE_TYPEC_MODE_USB3) {
        st = PipeSwitchToUsb3Host(Ctx, Port);
        if (!NT_SUCCESS(st)) {
            TYPEC_LOG(DPFLTR_ERROR_LEVEL, "port%u: USB3 PIPE switch failed 0x%08x; parking DUMMY\n",
                      Port->PortIndex, st);
            (void)PipeSwitchToDummy(Ctx, Port, FALSE);
            Port->LastError = (uint32_t)st;
            return st;
        }
    }

    Port->ActivePhyMode = Mode;
    Port->ActiveFlipped = Flipped;
    Port->ActiveDpTwoLane = (Mode == APPLE_TYPEC_MODE_DP && DpTwoLane) ? TRUE : FALSE;
    Port->ReconfigCount++;
    Port->LastError = 0;

    TYPEC_LOG(DPFLTR_INFO_LEVEL,
              "port%u: configured mode=%u flip=%u tunables=(%lu,%lu,%lu) RCAL1=0x%x MUX=0x%x\n",
              Port->PortIndex, Mode, Flipped ? 1 : 0, nAxi, nCmn, nLn,
              RegRead32(Port->Core, AUS_COMMON_DIG_RCAL1),
              Port->Pipe ? RegRead32(Port->Pipe, PIPE_MUX_CTRL) : 0u);
    return STATUS_SUCCESS;
}

/* -------------------------------------------------------------------------
 * Port state polling & hotplug state machine
 * ------------------------------------------------------------------------- */

static void UpdatePortSnapshot(PAPPLE_TYPEC_DEVICE_CONTEXT Ctx, PAPPLE_TYPEC_PORT_STATE Port, uint32_t ModeCc,
                               uint32_t Status, uint32_t DataStatus,
                               uint32_t PwrStatus, uint32_t ActivePdo,
                               uint32_t Vid, uint32_t Pid)
{
    APPLE_TYPEC_PORT_STATUS *s = &Port->Snapshot;
    RtlZeroMemory(s, sizeof(*s));
    s->Present         = Port->Present ? (Port->ProxyUsb4Only ? 2u : 1u) : 0u;
    s->PortIndex       = Port->PortIndex;
    s->HpmUsid         = Port->HpmUsid;
    s->ModeFourCc      = ModeCc;
    s->AceStatus       = Status;
    s->AceDataStatus   = DataStatus;
    s->AcePowerStatus  = PwrStatus;
    s->ActivePdo       = ActivePdo;
    s->PartnerVid      = Vid;
    s->PartnerPid      = Pid;
    s->PlugPresent     = (Status & ACE3_STATUS_PLUG_PRESENT) ? 1u : 0u;
    s->Flipped         = (Status & ACE3_STATUS_PLUG_FLIPPED) ? 1u : 0u;
    s->PowerRoleSource = (Status & ACE3_STATUS_PORT_ROLE_SRC) ? 1u : 0u;
    s->DataRoleHost    = (Status & ACE3_STATUS_DATA_ROLE_DFP) ? 1u : 0u;
    s->Usb2Conn        = (DataStatus & ACE3_DS_USB2_CONN) ? 1u : 0u;
    s->Usb3Conn        = (DataStatus & ACE3_DS_USB3_CONN) ? 1u : 0u;
    s->Usb3Gen2        = (DataStatus & ACE3_DS_USB3_SPEED_GEN2) ? 1u : 0u;
    s->Usb4Conn        = (DataStatus & ACE3_DS_USB4_CONN) ? 1u : 0u;
    s->TbtConn         = (DataStatus & ACE3_DS_TBT_CONN) ? 1u : 0u;
    s->DpConn          = (DataStatus & ACE3_DS_DP_CONN) ? 1u : 0u;
    s->CableSpeed      = (DataStatus & ACE3_DS_CABLE_SPEED_MASK) >> ACE3_DS_CABLE_SPEED_SHIFT;
    s->OverrideMode    = Port->OverrideMode;
    s->ActivePhyMode   = Port->ActivePhyMode;
    s->PipeState       = Port->PipeState;
    if (Port->Core != NULL) {
        if (Ctx->Profile != NULL && Ctx->Profile->IsT6050ComboPhy) {
            if (Port->CoreLen >= T6050_ATC_RESET_OFF + 4u) {
                s->RegPowerCtrl = RegRead32(Port->Core, T6050_ATC_RESET_OFF);
            }
            if ((Port->T6050Usb3Prepared || Port->T6050CioPrepared) &&
                (s->RegPowerCtrl & 0xFu) == 0xBu) {
                s->RegLaneMode = RegRead32(Port->Core, 0x06Cu);
                s->RegCrossbar = RegRead32(Port->Core, 0x078u);
                s->RegRcal1    = RegRead32(Port->Core, 0x260u);
            }
        } else {
            s->RegPowerCtrl = RegRead32(Port->Core, ATCPHY_POWER_CTRL);
            s->RegLaneMode  = RegRead32(Port->Core, ACIOPHY_LANE_MODE_T8122);
            s->RegCrossbar  = RegRead32(Port->Core, ACIOPHY_CROSSBAR_T8122);
            s->RegRcal1     = RegRead32(Port->Core, AUS_COMMON_DIG_RCAL1);
        }
    }
    if (Port->Pipe != NULL) {
        s->RegPipeMux = RegRead32(Port->Pipe, PIPE_MUX_CTRL);
        s->RegPipeAon = RegRead32(Port->Pipe, PIPE_AON_GEN);
        s->RegPipeNso = RegRead32(Port->Pipe, PIPE_NONSELECTED_OVERRIDE);
    }
    if (Port->Usb2Phy != NULL) {
        s->RegUsb2UsbCtl = RegRead32(Port->Usb2Phy, USB2PHY_USBCTL);
        s->RegUsb2Ctl    = RegRead32(Port->Usb2Phy, USB2PHY_CTL);
        s->RegUsb2Sig    = RegRead32(Port->Usb2Phy, USB2PHY_SIG);
    }
    s->ReconfigCount = Port->ReconfigCount;
    s->LastError     = Port->LastError;
}

static NTSTATUS TypecCallSmcDp2HdmiPower(UCHAR Action, BOOLEAN *OutHdmi5vWasOn) {
    APPLE_SMCGPIO_DIAG_OUT out;
    uint8_t key[4] = { Action, 0u, 0u, 0u };
    NTSTATUS status;

    if (OutHdmi5vWasOn != NULL) {
        *OutHdmi5vWasOn = FALSE;
    }
    status = AppleSmcClientOneShot(WdfDriverWdmGetDriverObject(WdfGetDriver()),
                                   APPLE_SMCGPIO_DIAG_SET_DP2HDMI_POWER,
                                   key, 0u, &out);
    if (NT_SUCCESS(status) && OutHdmi5vWasOn != NULL && out.Size >= 4u) {
        uint32_t wasOn = 0u;
        RtlCopyMemory(&wasOn, out.Data, sizeof(wasOn));
        *OutHdmi5vWasOn = (wasOn != 0u) ? TRUE : FALSE;
    }
    return status;
}

static void EnsureFixedHdmiPmgrOn(PAPPLE_TYPEC_PORT_STATE Port) {
    for (uint32_t i = 0u; i < Port->HdmiPmgrCount && i < ARRAYSIZE(Port->HdmiPmgrEntryPage); i++) {
        uint8_t pageIdx = Port->HdmiPmgrEntryPage[i];
        uint32_t off    = Port->HdmiPmgrEntryOff[i];
        volatile uint8_t *base;
        if (pageIdx >= Port->HdmiPmgrPageCount || pageIdx >= ARRAYSIZE(Port->HdmiPmgrPages)) {
            continue;
        }
        base = Port->HdmiPmgrPages[pageIdx];
        if (base == NULL || off + 4u > 0x1000u) {
            continue;
        }
        uint32_t val = RegRead32(base, off);
        if ((val & 0xF0u) != 0xF0u) {
            RegWrite32(base, off, (val & ~0xFu) | 0xFu);
            (void)PollReg32(base, off, 0xF0u, 0xF0u, 5000);
        }
    }
}

static void UnmapFixedHdmiPmgrPages(PAPPLE_TYPEC_PORT_STATE Port) {
    for (uint32_t i = 0u; i < Port->HdmiPmgrPageCount && i < ARRAYSIZE(Port->HdmiPmgrPages); i++) {
        if (Port->HdmiPmgrPages[i] != NULL) {
            MmUnmapIoSpace((PVOID)Port->HdmiPmgrPages[i], 0x1000u);
            Port->HdmiPmgrPages[i] = NULL;
        }
        Port->HdmiPmgrPagePas[i] = 0ULL;
    }
    Port->HdmiPmgrPageCount = 0u;
    Port->HdmiPmgrCount     = 0u;
}

static void PowerOffFixedHdmiRailsLocked(PAPPLE_TYPEC_DEVICE_CONTEXT Ctx) {
    for (uint32_t p = 0; p < APPLE_TYPEC_MAX_PORTS; p++) {
        PAPPLE_TYPEC_PORT_STATE port = &Ctx->Ports[p];
        if (!port->Present || !port->FixedHdmi) {
            continue;
        }
        if (port->HdmiPowerRequested) {
            NTSTATUS pwrSt = TypecCallSmcDp2HdmiPower(0u, NULL);
            TYPEC_LOG(NT_SUCCESS(pwrSt) ? DPFLTR_INFO_LEVEL : DPFLTR_WARNING_LEVEL,
                      "port%u (fixed-hdmi): PCON + HDMI +5V power OFF via SMC (status=0x%08x)\n",
                      port->PortIndex, (uint32_t)pwrSt);
        }
        port->HdmiPowerRequested    = FALSE;
        port->Hdmi5vWasOn           = FALSE;
        port->HdmiInitialSettleDone = FALSE;
    }
}

static int SampleFixedHdmiHpd(PAPPLE_TYPEC_PORT_STATE Port, uint32_t *OutCfg) {
    if (Port->HdmiHpdGpio == NULL || (Port->HdmiHpdPin + 1u) * 4u > Port->HdmiHpdGpioLen) {
        if (OutCfg != NULL) *OutCfg = 0u;
        return -1;
    }
    uint32_t cfg = RegRead32(Port->HdmiHpdGpio, Port->HdmiHpdPin * 4u);
    if (OutCfg != NULL) {
        *OutCfg = cfg;
    }
    if ((cfg & TYPEC_GPIO_PIN_MODE_MASK) == TYPEC_GPIO_PIN_MODE_OUT ||
        (cfg & TYPEC_GPIO_PIN_PERIPH) != 0u ||
        (cfg & TYPEC_GPIO_PIN_INPUT_EN) == 0u) {
        return -1;
    }
    BOOLEAN high = ((cfg & TYPEC_GPIO_PIN_DATA) != 0u) ? TRUE : FALSE;
    return (high == Port->HdmiHpdActiveHigh) ? 1 : 0;
}

static void PollFixedHdmiPortLocked(PAPPLE_TYPEC_DEVICE_CONTEXT Ctx, PAPPLE_TYPEC_PORT_STATE Port, BOOLEAN ForceApply) {
    EnsureFixedHdmiPmgrOn(Port);

    if (!Port->HdmiPowerRequested) {
        BOOLEAN wasOn = FALSE;
        NTSTATUS pwrSt = TypecCallSmcDp2HdmiPower(1u, &wasOn);
        if (NT_SUCCESS(pwrSt)) {
            Port->HdmiPowerRequested = TRUE;
            Port->Hdmi5vWasOn        = wasOn;
            TYPEC_LOG(DPFLTR_INFO_LEVEL,
                      "port%u (fixed-hdmi): PCON + HDMI +5V enabled via SMC (5v_was=%u)\n",
                      Port->PortIndex, wasOn ? 1u : 0u);
        } else {
            /* AppleSmcGpio may still be starting; retry on the next poll tick,
             * while still publishing live snapshot + GPIO cfg for diagnostics. */
            uint32_t earlyCfg = 0u;
            int earlyHpd = SampleFixedHdmiHpd(Port, &earlyCfg);
            Port->LastError = (uint32_t)pwrSt;
            Port->Snapshot.Present        = 1u;
            Port->Snapshot.PortIndex      = Port->PortIndex;
            Port->Snapshot.HpmUsid        = 0xFFu;
            Port->Snapshot.ModeFourCc     = 0x494D4448u; /* 'HDMI' */
            Port->Snapshot.AceStatus      = earlyCfg;
            Port->Snapshot.AcePowerStatus = (earlyHpd >= 0 ? 4u : 0u) | (earlyHpd > 0 ? 8u : 0u);
            Port->Snapshot.ActivePhyMode  = Port->ActivePhyMode;
            Port->Snapshot.LastError      = Port->LastError;
            return;
        }
    }

    uint32_t cfg = 0u;
    int hpd = SampleFixedHdmiHpd(Port, &cfg);
    if (hpd == 0 && !Port->HdmiInitialSettleDone && !Port->Hdmi5vWasOn) {
        /* Sinks assert HPD only after seeing +5 V; allow up to 2 s settle once after turning 5 V on. */
        LARGE_INTEGER delay;
        delay.QuadPart = -(20LL * 10000LL); /* 20 ms */
        for (int i = 0; i < 100 && hpd == 0 && !Ctx->Stopping; i++) {
            KeDelayExecutionThread(KernelMode, FALSE, &delay);
            hpd = SampleFixedHdmiHpd(Port, &cfg);
        }
    }
    if (!Port->HdmiInitialSettleDone) {
        Port->HdmiInitialSettleDone = TRUE;
        TYPEC_LOG(DPFLTR_INFO_LEVEL,
                  "port%u (fixed-hdmi): initial HPD=%d cfg=0x%08x (5v_was=%u)\n",
                  Port->PortIndex, hpd, cfg, Port->Hdmi5vWasOn ? 1u : 0u);
    }

    Port->HdmiLastGpioCfg = cfg;
    Port->DpHpdValid      = (hpd >= 0) ? TRUE : FALSE;
    Port->DpHpdLevel      = (hpd > 0) ? TRUE : FALSE;

    BOOLEAN dpActive = (hpd > 0) ? TRUE : FALSE;
    BOOLEAN flipped  = FALSE;
    uint32_t desiredMode = dpActive ? APPLE_TYPEC_MODE_DP : APPLE_TYPEC_MODE_OFF;
    if (Port->OverrideMode != APPLE_TYPEC_MODE_AUTO) {
        desiredMode = Port->OverrideMode;
        if (Port->ForceFlip) {
            flipped = Port->ForcedFlipped;
        }
        if (desiredMode == APPLE_TYPEC_MODE_DP) {
            dpActive = TRUE;
        }
    }

    if (ForceApply ||
        desiredMode != Port->ActivePhyMode ||
        (desiredMode == APPLE_TYPEC_MODE_DP && flipped != Port->ActiveFlipped)) {
        BOOLEAN allowAttempt = TRUE;
        if (!ForceApply && Port->ModeRetryCooldown > 0u && desiredMode == Port->LastFailedDesiredMode) {
            Port->ModeRetryCooldown--;
            allowAttempt = FALSE;
        }
        if (allowAttempt) {
            TYPEC_LOG(DPFLTR_INFO_LEVEL,
                      "port%u (fixed-hdmi): transition hpd=%d cfg=0x%08x -> mode %u->%u flip=%u\n",
                      Port->PortIndex, hpd, cfg, Port->ActivePhyMode, desiredMode, flipped ? 1u : 0u);
            WdfWaitLockAcquire(Ctx->DpLock, NULL);
            NTSTATUS cfgSt = AtcPhyConfigureMode(Ctx, Port, desiredMode, flipped, FALSE, FALSE);
            WdfWaitLockRelease(Ctx->DpLock);
            if (!NT_SUCCESS(cfgSt)) {
                Port->ModeRetryCooldown = 8u; /* ~2s backoff (8 x 250ms full ticks) */
                Port->LastFailedDesiredMode = desiredMode;
            } else {
                Port->ModeRetryCooldown = 0u;
                Port->LastFailedDesiredMode = APPLE_TYPEC_MODE_AUTO;
            }
        }
    } else {
        Port->ModeRetryCooldown = 0u;
        Port->LastFailedDesiredMode = APPLE_TYPEC_MODE_AUTO;
    }

    if (Ctx->Profile != NULL && Ctx->Profile->SupportsDpAltMode && Port->Core != NULL) {
        BOOLEAN dpConn = dpActive && (Port->ActivePhyMode == APPLE_TYPEC_MODE_DP);
        if ((dpConn && !Port->DpAuxOn) || (!dpConn && Port->DpAuxOn)) {
            volatile uint8_t *xbar = PortDpxbarBase(Ctx->Profile, Port);
            WdfWaitLockAcquire(Ctx->DpLock, NULL);
            if (dpConn && !Port->DpAuxOn) {
                Port->DpAuxOn     = AtcT8122DpAuxOn(Port->Core);
                Port->DpXbarState = PortDpxbarState(Ctx->Profile, Port);
                if (xbar != NULL) {
                    TypecDpxbarRoute(Ctx->Profile->DpXbarKind, xbar, Port->DpXbarState);
                    Port->DpXbarRouted = TRUE;
                }
                TYPEC_LOG(DPFLTR_INFO_LEVEL,
                          "port%u (fixed-hdmi): DP ready (aux=%u xbar_state=%u flip=%u)\n",
                          Port->PortIndex, Port->DpAuxOn ? 1u : 0u,
                          Port->DpXbarState, Port->ActiveFlipped ? 1u : 0u);
            } else if (!dpConn && Port->DpAuxOn) {
                if (Port->DpXbarLinkUp && xbar != NULL) {
                    (void)TypecDpxbarLinkDown(Ctx->Profile->DpXbarKind, xbar, Port->DpXbarState);
                    Port->DpXbarLinkUp = FALSE;
                }
                if (Port->DpLinkRateMbps != 0u || Port->DpActivePairs != 0u) {
                    (void)AtcT8122DpLinkStop(Port->Core, Port->DpActivePairs);
                    Port->DpLinkRateMbps = 0u;
                    Port->DpActivePairs = 0u;
                }
                AtcT8122DpAuxOff(Port->Core);
                Port->DpAuxOn = FALSE;
            }
            WdfWaitLockRelease(Ctx->DpLock);
        }
        Port->DpRegPclkStatus = DpRegRd(Port->Core, ATC_T8122_DP_PCLK_STATUS);
        Port->DpRegAuxPwr     = DpRegRd(Port->Core, ATC_T8122_AUX_PWR);
        Port->DpRegAuxCtrl    = DpRegRd(Port->Core, ATC_T8122_AUX_CTRL);
    }

    uint32_t prevDpConn = Port->Snapshot.DpConn;
    uint32_t newDpConn  = (dpActive && Port->ActivePhyMode == APPLE_TYPEC_MODE_DP) ? 1u : 0u;
    if (newDpConn != prevDpConn) {
        Port->DpConnGen++;
    }

    APPLE_TYPEC_PORT_STATUS *s = &Port->Snapshot;
    RtlZeroMemory(s, sizeof(*s));
    s->Present        = 1u;
    s->PortIndex      = Port->PortIndex;
    s->HpmUsid        = 0xFFu;
    s->ModeFourCc     = 0x494D4448u; /* 'HDMI' */
    s->AceStatus      = cfg;
    s->AcePowerStatus = (Port->HdmiPowerRequested ? 1u : 0u) |
                        (Port->Hdmi5vWasOn ? 2u : 0u) |
                        (Port->DpHpdValid ? 4u : 0u) |
                        (Port->DpHpdLevel ? 8u : 0u);
    s->PlugPresent    = dpActive ? 1u : 0u;
    s->Flipped        = Port->ActiveFlipped ? 1u : 0u;
    s->DpConn         = newDpConn;
    s->OverrideMode   = Port->OverrideMode;
    s->ActivePhyMode  = Port->ActivePhyMode;
    s->PipeState      = APPLE_TYPEC_PIPE_DUMMY;
    if (Port->Core != NULL) {
        s->RegPowerCtrl = RegRead32(Port->Core, ATCPHY_POWER_CTRL);
        s->RegLaneMode  = RegRead32(Port->Core, ACIOPHY_LANE_MODE_T8122);
        s->RegCrossbar  = RegRead32(Port->Core, ACIOPHY_CROSSBAR_T8122);
        s->RegRcal1     = RegRead32(Port->Core, AUS_COMMON_DIG_RCAL1);
    }
    s->ReconfigCount = Port->ReconfigCount;
    s->LastError     = Port->LastError;
}

static void PollOnePortLocked(PAPPLE_TYPEC_DEVICE_CONTEXT Ctx, PAPPLE_TYPEC_PORT_STATE Port, BOOLEAN ForceApply) {
    if (!Port->Present) {
        return;
    }
    if (Port->FixedHdmi) {
        PollFixedHdmiPortLocked(Ctx, Port, ForceApply);
        return;
    }

    /*
     * After a bounded HPM cold reset ("Gaid") on a proxy-shared port, pause SPMI
     * polling while Ace3 reloads APP firmware in S5/Rd-only sink state so the peer
     * host attaches as SRC/DFP, then wake HPM0 back to S0 ("SSPS 0").
     */
    if (Port->ProxyUsb4Only && Port->ProxyGaidNeedsWake) {
        if (Port->ProxyGaidWaitTicks > 0u) {
            Port->ProxyGaidWaitTicks--;
            return;
        }
        if (NT_SUCCESS(SpmiWakeup(Ctx, Port->SpmiBus, Port->HpmUsid))) {
            Port->HpmAwake = TRUE;
        }
        uint32_t wakeMode = 0;
        NTSTATUS modeSt = Ace3ReadReg(Ctx, Port, ACE3_REG_MODE, (uint8_t *)&wakeMode, 4);
        if (NT_SUCCESS(modeSt) && wakeMode == 0x20505041u /* 'APP ' */) {
            uint8_t pstate = 0xFF;
            if (NT_SUCCESS(Ace3ReadReg(Ctx, Port, ACE3_REG_POWER_STATE, &pstate, 1)) && pstate != 0u) {
                uint8_t s0 = 0u;
                NTSTATUS sspsSt = Ace3Exec4cc(Ctx, Port, "SSPS", &s0, 1, NULL, 0);
                TYPEC_LOG(DPFLTR_INFO_LEVEL,
                          "port%u (proxy-usb4): post-Gaid SSPS 0 wake (prev pstate=0x%02x) st=0x%08x\n",
                          Port->PortIndex, pstate, sspsSt);
            }
            Port->ProxyGaidNeedsWake   = FALSE;
            Port->ProxyGaidWakeRetries = 0u;
            /* Force proxy state re-evaluation so Aura receives REATTACH on the new link. */
            Port->ProxyUsb2State       = 0u;
        } else if (Port->ProxyGaidWakeRetries < 12u) {
            Port->ProxyGaidWakeRetries++;
            return;
        } else {
            TYPEC_LOG(DPFLTR_WARNING_LEVEL,
                      "port%u (proxy-usb4): post-Gaid APP wait timed out (st=0x%08x mode=0x%08x)\n",
                      Port->PortIndex, modeSt, wakeMode);
            Port->ProxyGaidNeedsWake   = FALSE;
            Port->ProxyGaidWakeRetries = 0u;
            Port->ProxyUsb2State       = 0u;
        }
    }

    uint32_t modeCc = 0, status = 0, dataStatus = 0, pwrStatus = 0, activePdo = 0;
    uint32_t vid = 0, pid = 0;
    uint8_t  evBuf[11] = { 0 };
    uint8_t  rxId[24]  = { 0 };

    /* Acknowledge any pending Ace3 interrupt event bits */
    if (NT_SUCCESS(Ace3ReadReg(Ctx, Port, ACE3_REG_INT_EVENT1, evBuf, 11))) {
        BOOLEAN any = FALSE;
        for (int i = 0; i < 11; i++) {
            if (evBuf[i] != 0) any = TRUE;
        }
        if (any) {
            (void)Ace3WriteReg(Ctx, Port, ACE3_REG_INT_CLEAR1, evBuf, 11);
        }
    }

    (void)Ace3ReadReg(Ctx, Port, ACE3_REG_MODE, (uint8_t *)&modeCc, 4);
    if (!NT_SUCCESS(Ace3ReadReg(Ctx, Port, ACE3_REG_STATUS, (uint8_t *)&status, 4))) {
        return;
    }
    (void)Ace3ReadReg(Ctx, Port, ACE3_REG_DATA_STATUS, (uint8_t *)&dataStatus, 4);
    (void)Ace3ReadReg(Ctx, Port, ACE3_REG_POWER_STATUS, (uint8_t *)&pwrStatus, 2);
    (void)Ace3ReadReg(Ctx, Port, ACE3_REG_ACTIVE_PDO, (uint8_t *)&activePdo, 4);

    BOOLEAN peerIsUsbHost = FALSE;
    if ((status & ACE3_STATUS_PLUG_PRESENT) != 0 &&
        NT_SUCCESS(Ace3ReadReg(Ctx, Port, ACE3_REG_RX_ID_SOP, rxId, sizeof(rxId)))) {
        /* Byte 0 = count, bytes 1..4 = ID Header VDO (bit 31 = USB Host Capable,
         * VID in [15:0]), bytes 9..12 = Product VDO (PID in [31:16]). */
        uint32_t idHdr = 0, prodVdo = 0;
        RtlCopyMemory(&idHdr, rxId + 1, 4);
        RtlCopyMemory(&prodVdo, rxId + 9, 4);
        vid = idHdr & 0xFFFFu;
        pid = (prodVdo >> 16) & 0xFFFFu;
        peerIsUsbHost = ((idHdr & 0x80000000u) != 0u);
    }

    BOOLEAN plugPresent = (status & ACE3_STATUS_PLUG_PRESENT) != 0;
    BOOLEAN flipped     = (status & ACE3_STATUS_PLUG_FLIPPED) != 0;

    /*
     * On a proxy-shared port, Aura runs a USB2 DWC3 device gadget (CDC serial)
     * rather than a guest xHCI host. When two awake DRP hosts connect after an
     * untethered boot or cable replug, Ace3 may negotiate DFP (host) data role,
     * leaving the attached host in UFP so it never enumerates Aura's CDC device.
     * Request a bounded USB-PD data-role swap to UFP ("SWUF") -- and if rejected
     * while sourcing power, a power-role swap to sink ("SWSk") -- only when an
     * actual USB2 connection is active (never on charge-only or USB4/TBT links).
     * If a sinking peer (SNK/DFP, e.g. an awake macOS host) rejects SWUF, fall
     * back once per physical attach to a bounded HPM cold reset ("Gaid") so the
     * peer re-attaches as SRC/DFP while Ace3 reloads in Rd-only sink state, then
     * wake HPM0 back to S0 ("SSPS 0").
     */
    if (Port->ProxyUsb4Only) {
        if (!plugPresent) {
            Port->ProxyPlugSettleTicks = 0u;
            Port->ProxyUfpSwapAttempts = 0u;
            Port->ProxyUfpSwapCooldown = 0u;
            if (Port->ProxyUnplugStreakTicks < 100u) {
                Port->ProxyUnplugStreakTicks++;
            }
            if (Port->ProxyUnplugStreakTicks >= 2u) {
                Port->ProxyGaidAttempted = FALSE;
            }
        } else {
            Port->ProxyUnplugStreakTicks = 0u;
            BOOLEAN usb4OrTbt = ((dataStatus & (ACE3_DS_USB4_CONN | ACE3_DS_TBT_CONN)) != 0u);
            BOOLEAN dpAltConn = ((dataStatus & ACE3_DS_DP_CONN) != 0u);
            BOOLEAN isDfp     = ((status & ACE3_STATUS_DATA_ROLE_DFP) != 0u);
            BOOLEAN isSrc     = ((status & ACE3_STATUS_PORT_ROLE_SRC) != 0u);
            BOOLEAN usb2Conn  = ((dataStatus & ACE3_DS_USB2_CONN) != 0u);
            /* Swap DFP -> UFP on non-USB4/non-DP links, or on USB4/TBT links only when
             * the partner advertises USB Host Capable (ID Header VDO bit 31, e.g. a peer
             * Mac/PC) so USB-C DP monitors/adapters, USB4 docks, and eGPUs are never touched. */
            BOOLEAN allowUfpSwap = ((!usb4OrTbt && !dpAltConn) || (usb4OrTbt && peerIsUsbHost));
            if (!isDfp || !usb2Conn) {
                Port->ProxyUfpSwapAttempts = 0u;
                Port->ProxyUfpSwapCooldown = 0u;
            } else if (allowUfpSwap) {
                if (Port->ProxyPlugSettleTicks < 3u) {
                    Port->ProxyPlugSettleTicks++;
                } else if (Port->ProxyUfpSwapCooldown > 0u) {
                    Port->ProxyUfpSwapCooldown--;
                } else if (Port->ProxyUfpSwapAttempts < 3u) {
                    BOOLEAN swappedToSinkThisTick = FALSE;
                    uint8_t swOut[16] = { 0 };
                    NTSTATUS swSt = Ace3Exec4cc(Ctx, Port, "SWUF", NULL, 0, swOut, sizeof(swOut));
                    Port->ProxyUfpSwapAttempts++;
                    Port->ProxyUfpSwapCooldown = 4u; /* ~1 s between bounded retries */
                    TYPEC_LOG(DPFLTR_INFO_LEVEL,
                              "port%u (proxy-usb4): DFP negotiated (STATUS=0x%08x DS=0x%08x); issued SWUF attempt=%u st=0x%08x rc=0x%02x\n",
                              Port->PortIndex, status, dataStatus, Port->ProxyUfpSwapAttempts, swSt, swOut[0] & 0x0Fu);
                    /* Refresh STATUS/DATA_STATUS so snapshot reflects any immediate swap. */
                    (void)Ace3ReadReg(Ctx, Port, ACE3_REG_STATUS, (uint8_t *)&status, 4);
                    (void)Ace3ReadReg(Ctx, Port, ACE3_REG_DATA_STATUS, (uint8_t *)&dataStatus, 4);
                    plugPresent = (status & ACE3_STATUS_PLUG_PRESENT) != 0;
                    flipped     = (status & ACE3_STATUS_PLUG_FLIPPED) != 0;
                    isDfp       = (status & ACE3_STATUS_DATA_ROLE_DFP) != 0;
                    isSrc       = (status & ACE3_STATUS_PORT_ROLE_SRC) != 0;
                    usb2Conn    = (dataStatus & ACE3_DS_USB2_CONN) != 0u;
                    usb4OrTbt   = (dataStatus & (ACE3_DS_USB4_CONN | ACE3_DS_TBT_CONN)) != 0u;
                    dpAltConn   = (dataStatus & ACE3_DS_DP_CONN) != 0u;

                    if (plugPresent && isDfp && isSrc && !dpAltConn &&
                        (!NT_SUCCESS(swSt) || (swOut[0] & 0x0Fu) != 0u)) {
                        uint8_t prOut[16] = { 0 };
                        NTSTATUS prSt = Ace3Exec4cc(Ctx, Port, "SWSk", NULL, 0, prOut, sizeof(prOut));
                        TYPEC_LOG(DPFLTR_INFO_LEVEL,
                                  "port%u (proxy-usb4): SWUF did not flip SRC/DFP; issued SWSk st=0x%08x rc=0x%02x\n",
                                  Port->PortIndex, prSt, prOut[0] & 0x0Fu);
                        if (NT_SUCCESS(prSt) && (prOut[0] & 0x0Fu) == 0u) {
                            swappedToSinkThisTick = TRUE;
                            Port->ProxyUfpSwapCooldown = 1u; /* follow up with SWUF on next tick */
                        }
                        (void)Ace3ReadReg(Ctx, Port, ACE3_REG_STATUS, (uint8_t *)&status, 4);
                        (void)Ace3ReadReg(Ctx, Port, ACE3_REG_DATA_STATUS, (uint8_t *)&dataStatus, 4);
                        plugPresent = (status & ACE3_STATUS_PLUG_PRESENT) != 0;
                        flipped     = (status & ACE3_STATUS_PLUG_FLIPPED) != 0;
                        isDfp       = (status & ACE3_STATUS_DATA_ROLE_DFP) != 0;
                        isSrc       = (status & ACE3_STATUS_PORT_ROLE_SRC) != 0;
                        usb2Conn    = (dataStatus & ACE3_DS_USB2_CONN) != 0u;
                        usb4OrTbt   = (dataStatus & (ACE3_DS_USB4_CONN | ACE3_DS_TBT_CONN)) != 0u;
                        dpAltConn   = (dataStatus & ACE3_DS_DP_CONN) != 0u;
                    }

                    /*
                     * If SWUF was rejected in SNK/DFP (partner is sourcing VBUS, such as
                     * an awake peer Mac) after at least two SWUF attempts without a fresh
                     * SWSk transition on this tick, issue one bounded HPM cold reset
                     * ("Gaid") for this physical attach. Bus-powered peripherals (SRC/DFP),
                     * DP Alt Mode sinks, and non-host USB4/TBT devices never enter this
                     * path. If USB4/CIO is currently active, quiesce AppleUsb4 and power
                     * off ATCPHY before resetting HPM0.
                     */
                    if (!swappedToSinkThisTick && Port->ProxyUfpSwapAttempts >= 2u &&
                        plugPresent && isDfp && !isSrc && usb2Conn &&
                        !dpAltConn && (!usb4OrTbt || peerIsUsbHost) &&
                        !Port->ProxyGaidAttempted && Ctx->AuraUsbProxyCtlSupported) {
                        if (Port->ActivePhyMode == APPLE_TYPEC_MODE_USB4) {
                            Port->ActivePhyMode = APPLE_TYPEC_MODE_OFF;
                            Port->Snapshot.ActivePhyMode = APPLE_TYPEC_MODE_OFF;
                            WdfWaitLockRelease(Ctx->Lock);
                            NotifyUsb4Quiesce(Port->PortIndex);
                            WdfWaitLockAcquire(Ctx->Lock, NULL);
                            if (Ctx->Stopping) {
                                return;
                            }
                            WdfWaitLockAcquire(Ctx->DpLock, NULL);
                            (void)AtcPhyConfigureMode(Ctx, Port, APPLE_TYPEC_MODE_OFF, flipped, FALSE, FALSE);
                            WdfWaitLockRelease(Ctx->DpLock);
                        }
                        NTSTATUS gaidSt = Ace3WriteReg(Ctx, Port, ACE3_REG_CMD1, (const uint8_t *)"Gaid", 4);
                        TYPEC_LOG(DPFLTR_INFO_LEVEL,
                                  "port%u (proxy-usb4): SWUF rejected in SNK/DFP; issued bounded HPM cold reset (Gaid) st=0x%08x\n",
                                  Port->PortIndex, gaidSt);
                        if (NT_SUCCESS(gaidSt)) {
                            Port->HpmAwake             = FALSE;
                            Port->ProxyGaidAttempted   = TRUE;
                            Port->ProxyGaidNeedsWake   = TRUE;
                            Port->ProxyGaidWaitTicks   = 6u; /* ~1.5 s settle before SSPS 0 */
                            Port->ProxyGaidWakeRetries = 0u;
                            Port->ProxyUfpSwapAttempts = 3u;
                            Port->ProxyUfpSwapCooldown = 0u;
                            if (Port->ProxyUsb2State != 0u) {
                                Port->ProxyUsb2State = 0u;
                                NotifyAuraUsbProxyCtl(Ctx, AURA_USB_PROXY_CTL_DETACH);
                            }
                            return;
                        }
                    }
                }
            }
        }

        /*
         * Synchronize Aura's USB2 DWC3 proxy and eUSB2 PHY with Port 0 attach,
         * unplug, charge-only, UFP data-role swap, and USB4/TBT transitions.
         *
         * On a USB4/Thunderbolt peer-to-peer link (e.g. a host Mac tethered to
         * Port 0 for concurrent USB serial and ThunderboltIP networking), USB2
         * D+/D- and the high-speed CIO lanes are independent physical paths:
         * Ace3 reports SNK/UFP + USB2=1 + USB4=1 simultaneously, and
         * AtcPhyConfigureMode() leaves USB2PHY/DWC3/PIPEHANDLER untouched for
         * ProxyUsb4Only ports. Keep Aura's USB2 CDC serial proxy active
         * whenever !isDfp && usb2Conn, and only pause it for USB4/TBT links
         * where this port is DFP (docks/eGPUs) or has no USB2 UFP path.
         */
        uint8_t proxyState = 0u; /* 0=UNPLUGGED, 1=USB2_UFP, 2=USB4/DP, 3=PLUGGED_OTHER */
        if (plugPresent) {
            BOOLEAN usb4OrTbt = ((dataStatus & (ACE3_DS_USB4_CONN | ACE3_DS_TBT_CONN)) != 0u);
            BOOLEAN dpAltConn = ((dataStatus & ACE3_DS_DP_CONN) != 0u);
            BOOLEAN isDfp     = ((status & ACE3_STATUS_DATA_ROLE_DFP) != 0u);
            BOOLEAN usb2Conn  = ((dataStatus & ACE3_DS_USB2_CONN) != 0u);
            if (!isDfp && usb2Conn) {
                proxyState = 1u;
            } else if (usb4OrTbt || dpAltConn) {
                proxyState = 2u;
            } else {
                proxyState = 3u;
            }
        }
        if (ForceApply || proxyState != Port->ProxyUsb2State) {
            uint8_t prevState = Port->ProxyUsb2State;
            Port->ProxyUsb2State = proxyState;
            if (proxyState == 1u) {
                ULONG64 act = ForceApply ? AURA_USB_PROXY_CTL_REATTACH_UNSEEN
                                         : AURA_USB_PROXY_CTL_REATTACH;
                TYPEC_LOG(DPFLTR_INFO_LEVEL,
                          "port%u (proxy-usb4): USB2 UFP ready (%u->%u force=%u); notifying Aura act=%llu\n",
                          Port->PortIndex, prevState, proxyState, ForceApply ? 1u : 0u, act);
                NotifyAuraUsbProxyCtl(Ctx, act);
            } else if (proxyState == 2u) {
                TYPEC_LOG(DPFLTR_INFO_LEVEL,
                          "port%u (proxy-usb4): USB4/TBT active (%u->%u); pausing Aura USB2 proxy\n",
                          Port->PortIndex, prevState, proxyState);
                NotifyAuraUsbProxyCtl(Ctx, AURA_USB_PROXY_CTL_PAUSE);
            } else {
                TYPEC_LOG(DPFLTR_INFO_LEVEL,
                          "port%u (proxy-usb4): non-USB2-UFP state (%u->%u force=%u); detaching Aura USB2 proxy\n",
                          Port->PortIndex, prevState, proxyState, ForceApply ? 1u : 0u);
                NotifyAuraUsbProxyCtl(Ctx, AURA_USB_PROXY_CTL_DETACH);
            }
        }
    }

    LARGE_INTEGER qpcFreqLi;
    ULONGLONG nowQpc = (ULONGLONG)KeQueryPerformanceCounter(&qpcFreqLi).QuadPart;
    ULONGLONG qpcFreq = (qpcFreqLi.QuadPart > 0) ? (ULONGLONG)qpcFreqLi.QuadPart : 24000000ULL;
    if (!plugPresent) {
        Port->PlugWasPresent      = FALSE;
        Port->AttachSettlePending = FALSE;
        Port->PlugAttachQpc       = 0ULL;
    } else if (!Port->PlugWasPresent) {
        Port->PlugWasPresent      = TRUE;
        Port->PlugAttachQpc       = ForceApply ? 0ULL : nowQpc;
        Port->AttachSettlePending = ForceApply ? FALSE : TRUE;
    }

    BOOLEAN isDfp = ((status & ACE3_STATUS_DATA_ROLE_DFP) != 0u);
    BOOLEAN wantUsb2Host = FALSE;
    BOOLEAN wantUsbHost  = FALSE;
    BOOLEAN desiredDpTwoLane = FALSE;
    uint32_t desiredMode = APPLE_TYPEC_MODE_OFF;
    if (Port->OverrideMode != APPLE_TYPEC_MODE_AUTO) {
        desiredMode = Port->OverrideMode;
        if (Port->ForceFlip) {
            flipped = Port->ForcedFlipped;
        }
        if (!Port->ProxyUsb4Only && !Port->FixedHdmi) {
            if (desiredMode != APPLE_TYPEC_MODE_OFF) {
                wantUsb2Host = TRUE;
            }
        }
    } else if (plugPresent) {
        /*
         * Windows guest xHCI on non-proxy ports is host-only (both USB2 and USB3
         * root hub ports). Only power on the USB2 host PHY or switch ATCPHY/PIPE
         * into USB3 host mode when Ace3 has negotiated DFP (host data role). When
         * UFP (e.g. a peer Mac host over Thunderbolt/USB4 or a USB-C charger),
         * keep USB2PHY off and PIPE parked on DUMMY so Windows xHCI does not
         * collide with the peer host on D+/D- or SuperSpeed lanes and report
         * "Unknown USB Device (Port Reset Failed)".
         */
        wantUsbHost  = (!Port->ProxyUsb4Only && !Port->FixedHdmi && isDfp) ? TRUE : FALSE;
        wantUsb2Host = wantUsbHost;
        if ((dataStatus & (ACE3_DS_USB4_CONN | ACE3_DS_TBT_CONN)) != 0) {
            desiredMode = APPLE_TYPEC_MODE_USB4;
        } else if (Port->ProxyUsb4Only) {
            if ((dataStatus & ACE3_DS_DP_CONN) != 0 &&
                Ctx->Profile != NULL && Ctx->Profile->SupportsDpAltMode) {
                desiredMode = APPLE_TYPEC_MODE_DP;
                desiredDpTwoLane = ((dataStatus & ACE3_DS_USB3_CONN) != 0u) ? TRUE : FALSE;
            } else {
                desiredMode = APPLE_TYPEC_MODE_OFF;
            }
        } else if (wantUsbHost && (dataStatus & ACE3_DS_USB3_CONN) != 0) {
            desiredMode = APPLE_TYPEC_MODE_USB3;
        } else if ((dataStatus & ACE3_DS_DP_CONN) != 0) {
            desiredMode = APPLE_TYPEC_MODE_DP;
            desiredDpTwoLane = ((dataStatus & ACE3_DS_USB3_CONN) != 0u) ? TRUE : FALSE;
        } else if (wantUsbHost) {
            desiredMode = APPLE_TYPEC_MODE_USB2;
        } else {
            desiredMode = APPLE_TYPEC_MODE_OFF;
        }

        /*
         * On a fresh hotplug from OFF, Ace3 can briefly report USB2/USB3 before
         * USB-PD Discover Identity + Enter_USB(USB4) finishes (~150-400 ms).
         * Wait APPLE_TYPEC_USB4_SETTLE_MS (tracked at 50 ms resolution in
         * FastCheckPortLocked) before committing OFF -> USB2/USB3 host bringup
         * so a USB4 or Thunderbolt peer/dock transitions cleanly OFF -> USB4
         * without adding 250 ms poll-timer jitter to USB3 SSD attaches.
         */
        if (!ForceApply &&
            Port->ActivePhyMode == APPLE_TYPEC_MODE_OFF &&
            Port->PlugAttachQpc != 0ULL &&
            (desiredMode == APPLE_TYPEC_MODE_USB3 || desiredMode == APPLE_TYPEC_MODE_USB2)) {
            ULONGLONG settleTicks = (qpcFreq * APPLE_TYPEC_USB4_SETTLE_MS) / 1000ULL;
            if ((ULONGLONG)(nowQpc - Port->PlugAttachQpc) < settleTicks) {
                Port->AttachSettlePending = TRUE;
                desiredMode = APPLE_TYPEC_MODE_OFF;
                if (Ctx->Profile != NULL && !Ctx->Profile->PowerOffUsb2WhenIdle) {
                    wantUsb2Host = Ctx->Profile->IsT6050ComboPhy ? Port->T6050Usb2Active : TRUE;
                } else {
                    wantUsb2Host = FALSE;
                }
            } else {
                Port->AttachSettlePending = FALSE;
            }
        } else {
            Port->AttachSettlePending = FALSE;
        }
    } else if (!Port->ProxyUsb4Only && !Port->FixedHdmi &&
               Ctx->Profile != NULL && !Ctx->Profile->PowerOffUsb2WhenIdle) {
        wantUsb2Host = Ctx->Profile->IsT6050ComboPhy ? Port->T6050Usb2Active : TRUE;
    }

    if (ForceApply ||
        desiredMode != Port->ActivePhyMode ||
        (desiredMode >= APPLE_TYPEC_MODE_USB3 && flipped != Port->ActiveFlipped) ||
        (desiredMode == APPLE_TYPEC_MODE_DP && desiredDpTwoLane != Port->ActiveDpTwoLane)) {
        BOOLEAN allowAttempt = TRUE;
        if (!ForceApply && Port->ModeRetryCooldown > 0u && desiredMode == Port->LastFailedDesiredMode) {
            Port->ModeRetryCooldown--;
            allowAttempt = FALSE;
        }
        if (allowAttempt) {
            TYPEC_LOG(DPFLTR_INFO_LEVEL,
                      "port%u: state transition STATUS=0x%08x DS=0x%08x -> mode %u->%u flip=%u dp2=%u usb2host=%u\n",
                      Port->PortIndex, status, dataStatus, Port->ActivePhyMode, desiredMode,
                      flipped ? 1 : 0, desiredDpTwoLane ? 1 : 0, wantUsb2Host ? 1 : 0);
            if (Port->ActivePhyMode == APPLE_TYPEC_MODE_USB4 ||
                desiredMode == APPLE_TYPEC_MODE_USB4) {
                /* Tell AppleUsb4 to stop ACIO BEFORE AtcPhyConfigureMode power-cycles
                 * ATCPHY (covers both leaving USB4 and a live AppleTypeC reload where
                 * ActivePhyMode starts at OFF while AppleUsb4 is already running). */
                Port->ActivePhyMode = APPLE_TYPEC_MODE_OFF;
                Port->Snapshot.ActivePhyMode = APPLE_TYPEC_MODE_OFF;
                WdfWaitLockRelease(Ctx->Lock);
                NotifyUsb4Quiesce(Port->PortIndex);
                WdfWaitLockAcquire(Ctx->Lock, NULL);
                if (Ctx->Stopping) {
                    return;
                }
            }
            WdfWaitLockAcquire(Ctx->DpLock, NULL);
            NTSTATUS cfgSt = AtcPhyConfigureMode(Ctx, Port, desiredMode, flipped, wantUsb2Host, desiredDpTwoLane);
            WdfWaitLockRelease(Ctx->DpLock);
            if (!NT_SUCCESS(cfgSt)) {
                Port->ModeRetryCooldown = 8u; /* ~2s backoff (8 x 250ms full ticks) so failed PHY transitions cannot starve IOCTLs */
                Port->LastFailedDesiredMode = desiredMode;
            } else {
                Port->ModeRetryCooldown = 0u;
                Port->LastFailedDesiredMode = APPLE_TYPEC_MODE_AUTO;
            }
        }
    } else {
        Port->ModeRetryCooldown = 0u;
        Port->LastFailedDesiredMode = APPLE_TYPEC_MODE_AUTO;
        BOOLEAN usb2LostClock = FALSE;
        if (!Port->ProxyUsb4Only && !Port->FixedHdmi &&
            Port->Usb2Phy != NULL &&
            !(Ctx->Profile != NULL && Ctx->Profile->IsT6050ComboPhy)) {
            ntasi_typec_usb2_regs u2regs;
            u2regs.usbctl   = RegRead32(Port->Usb2Phy, USB2PHY_USBCTL);
            u2regs.ctl      = RegRead32(Port->Usb2Phy, USB2PHY_CTL);
            u2regs.misctune = RegRead32(Port->Usb2Phy, USB2PHY_MISCTUNE);
            if (!ntasi_typec_usb2_is_clocked(&u2regs)) {
                usb2LostClock = TRUE;
            }
        }
        if (!Port->ProxyUsb4Only && !Port->FixedHdmi &&
            (wantUsb2Host != Port->ActiveUsb2Host || usb2LostClock)) {
            TYPEC_LOG(DPFLTR_INFO_LEVEL,
                      "port%u: USB2 host PHY %s (lost_clk=%u STATUS=0x%08x DS=0x%08x mode=%u)\n",
                      Port->PortIndex, wantUsb2Host ? "ON" : "OFF",
                      usb2LostClock ? 1u : 0u, status, dataStatus, Port->ActivePhyMode);
            WdfWaitLockAcquire(Ctx->DpLock, NULL);
            if (Ctx->Profile != NULL && Ctx->Profile->IsT6050ComboPhy) {
                T6050_IO_CTX ioCtx;
                struct apple_t6050_usb_io ioOps;
                struct apple_t6050_usb_platform plat;
                T6050BuildPlatform(Ctx, Port, &ioCtx, &ioOps, &plat);
                T6050EnsurePortDomains(Ctx, Port);
                T6050SetUsb2HostState(Ctx, Port, &plat, wantUsb2Host, wantUsb2Host);
            } else if (wantUsb2Host) {
                AtcPhyEnsureUsb2HostOn(Ctx, Port);
                Port->ActiveUsb2Host = TRUE;
            } else {
                AtcPhyQuiesceUsb2Host(Ctx, Port);
                Port->ActiveUsb2Host = FALSE;
            }
            WdfWaitLockRelease(Ctx->DpLock);
        }
    }

    /* DP Alt Mode: ensure DP AUX is powered and dpxbar routed whenever DP is connected */
    if (Ctx->Profile != NULL && Ctx->Profile->SupportsDpAltMode && Port->Core != NULL) {
        BOOLEAN dpConn = plugPresent && ((dataStatus & ACE3_DS_DP_CONN) != 0u) &&
                         (Port->ActivePhyMode == APPLE_TYPEC_MODE_USB3 ||
                          Port->ActivePhyMode == APPLE_TYPEC_MODE_DP);
        /* Count interruptions: an unplug and replug can fall between two reads of the
         * display driver, and a PHY mode or orientation change also ends its link. */
        if (Port->DpAuxOn &&
            (!dpConn || Port->DpConnMode != Port->ActivePhyMode ||
             Port->DpConnFlipped != Port->ActiveFlipped)) {
            Port->DpConnGen++;
        }
        Port->DpConnMode = Port->ActivePhyMode;
        Port->DpConnFlipped = Port->ActiveFlipped;
        if ((dpConn && !Port->DpAuxOn) || (!dpConn && Port->DpAuxOn)) {
            volatile uint8_t *xbar = PortDpxbarBase(Ctx->Profile, Port);
            WdfWaitLockAcquire(Ctx->DpLock, NULL);
            if (dpConn && !Port->DpAuxOn) {
                Port->DpAuxOn = AtcT8122DpAuxOn(Port->Core);
                Port->DpXbarState = PortDpxbarState(Ctx->Profile, Port);
                if (xbar != NULL) {
                    TypecDpxbarRoute(Ctx->Profile->DpXbarKind, xbar, Port->DpXbarState);
                    Port->DpXbarRouted = TRUE;
                }
                TYPEC_LOG(DPFLTR_INFO_LEVEL,
                          "port%u: DP Alt Mode ready (aux=%u xbar_state=%u mode=%u flip=%u)\n",
                          Port->PortIndex, Port->DpAuxOn ? 1u : 0u, Port->DpXbarState,
                          Port->ActivePhyMode, Port->ActiveFlipped ? 1u : 0u);
            } else if (!dpConn && Port->DpAuxOn) {
                if (Port->DpXbarLinkUp && xbar != NULL) {
                    (void)TypecDpxbarLinkDown(Ctx->Profile->DpXbarKind, xbar, Port->DpXbarState);
                    Port->DpXbarLinkUp = FALSE;
                }
                if (Port->DpLinkRateMbps != 0u || Port->DpActivePairs != 0u) {
                    (void)AtcT8122DpLinkStop(Port->Core, Port->DpActivePairs);
                    Port->DpLinkRateMbps = 0u;
                    Port->DpActivePairs = 0u;
                }
                AtcT8122DpAuxOff(Port->Core);
                Port->DpAuxOn = FALSE;
            }
            WdfWaitLockRelease(Ctx->DpLock);
        }
        Port->DpRegPclkStatus = DpRegRd(Port->Core, ATC_T8122_DP_PCLK_STATUS);
        Port->DpRegAuxPwr     = DpRegRd(Port->Core, ATC_T8122_AUX_PWR);
        Port->DpRegAuxCtrl    = DpRegRd(Port->Core, ATC_T8122_AUX_CTRL);
    }

    uint32_t prevDpConn = Port->Snapshot.DpConn;
    Port->LastAceStatus     = status;
    Port->LastAceDataStatus = dataStatus;
    UpdatePortSnapshot(Ctx, Port, modeCc, status, dataStatus, pwrStatus, activePdo, vid, pid);
    Port->DpHpdValid = TRUE;
    Port->DpHpdLevel = (Port->Snapshot.DpConn != 0u && (dataStatus & ACE3_DS_HPD_LEVEL) != 0u) ? TRUE : FALSE;
    if (Port->Snapshot.DpConn != prevDpConn) {
        Port->DpConnGen++;
    }
}

/* Power-only MagSafe 3 HPM (hpm5): SPMI status/contract poll without any ATCPHY/USB/DP touches. */
static void PollMagSafeLocked(PAPPLE_TYPEC_DEVICE_CONTEXT Ctx, BOOLEAN ForceDetail) {
    PAPPLE_TYPEC_PORT_STATE ms = &Ctx->MagSafePort;
    if (!ms->Present) {
        return;
    }

    uint8_t evBuf[11] = { 0 };
    uint8_t rdoBuf[8] = { 0 };
    uint32_t modeCc = 0, status = 0, activePdo = 0;
    uint16_t pwrStatus = 0;
    uint8_t pstate = 0xFFu;
    APPLE_TYPEC_MAGSAFE_STATUS snap = Ctx->MagSafeStatus;

    if (NT_SUCCESS(Ace3ReadReg(Ctx, ms, ACE3_REG_INT_EVENT1, evBuf, 11))) {
        BOOLEAN any = FALSE;
        for (int i = 0; i < 11; i++) {
            if (evBuf[i] != 0) any = TRUE;
        }
        if (any) {
            (void)Ace3WriteReg(Ctx, ms, ACE3_REG_INT_CLEAR1, evBuf, 11);
        }
        RtlCopyMemory(&snap.IntEventLo, evBuf, 4);
        RtlCopyMemory(&snap.IntEventHi, evBuf + 4, 4);
    }

    (void)Ace3ReadReg(Ctx, ms, ACE3_REG_MODE, (uint8_t *)&modeCc, 4);
    (void)Ace3ReadReg(Ctx, ms, ACE3_REG_POWER_STATE, &pstate, 1);
    if (!NT_SUCCESS(Ace3ReadReg(Ctx, ms, ACE3_REG_STATUS, (uint8_t *)&status, 4))) {
        return;
    }
    (void)Ace3ReadReg(Ctx, ms, ACE3_REG_POWER_STATUS, (uint8_t *)&pwrStatus, 2);
    (void)Ace3ReadReg(Ctx, ms, ACE3_REG_ACTIVE_PDO, (uint8_t *)&activePdo, 4);
    if (NT_SUCCESS(Ace3ReadReg(Ctx, ms, ACE3_REG_ACTIVE_RDO, rdoBuf, sizeof(rdoBuf)))) {
        RtlCopyMemory(&snap.ActiveRdo, rdoBuf, 4);
        if (activePdo == 0u) {
            RtlCopyMemory(&activePdo, rdoBuf + 4, 4);
        }
    }

    uint32_t plugNow = (status & ACE3_STATUS_PLUG_PRESENT) ? 1u : 0u;
    if (ForceDetail || plugNow != snap.PlugPresent) {
        uint8_t maskBuf[11] = { 0 };
        uint32_t pdStatus = 0, bootStatus = 0;
        if (NT_SUCCESS(Ace3ReadReg(Ctx, ms, ACE3_REG_INT_MASK1, maskBuf, 11))) {
            RtlCopyMemory(&snap.IntMaskLo, maskBuf, 4);
            RtlCopyMemory(&snap.IntMaskHi, maskBuf + 4, 4);
        }
        if (NT_SUCCESS(Ace3ReadReg(Ctx, ms, ACE3_REG_PD_STATUS, (uint8_t *)&pdStatus, 4))) {
            snap.PdStatus = pdStatus;
        }
        if (NT_SUCCESS(Ace3ReadReg(Ctx, ms, ACE3_REG_BOOT_STATUS, (uint8_t *)&bootStatus, 4))) {
            snap.BootStatus = bootStatus;
        }
    }

    snap.Present        = 1u;
    snap.SpmiBus        = ms->SpmiBus;
    snap.HpmUsid        = ms->HpmUsid;
    snap.ModeFourCc     = modeCc;
    snap.PowerState     = pstate;
    snap.AceStatus      = status;
    snap.AcePowerStatus = pwrStatus;
    snap.ActivePdo      = activePdo;
    snap.PlugPresent    = plugNow;
    snap.PollCount++;
    Ctx->MagSafeStatus  = snap;
}

/* The state PrepareHardware leaves, for a port whose hardware lost its power.
 * Soft state only; no MMIO. */
static void ResetPortAfterPowerLossLocked(PAPPLE_TYPEC_PORT_STATE port) {
    port->HpmAwake              = FALSE;
    port->ActivePhyMode         = APPLE_TYPEC_MODE_OFF;
    port->ActiveFlipped         = FALSE;
    port->ActiveDpTwoLane       = FALSE;
    port->ActiveUsb2Host        = FALSE;
    port->PlugWasPresent        = FALSE;
    port->AttachSettlePending   = FALSE;
    port->PlugAttachQpc         = 0ULL;
    port->PipeState             = APPLE_TYPEC_PIPE_DUMMY;
    port->ReconfigCount         = 0u;
    port->ModeRetryCooldown     = 0u;
    port->LastFailedDesiredMode = APPLE_TYPEC_MODE_AUTO;
    port->ProxyPlugSettleTicks   = 0u;
    port->ProxyUfpSwapAttempts   = 0u;
    port->ProxyUfpSwapCooldown   = 0u;
    port->ProxyUnplugStreakTicks = 0u;
    port->ProxyGaidWaitTicks     = 0u;
    port->ProxyGaidWakeRetries   = 0u;
    port->ProxyGaidAttempted     = FALSE;
    port->ProxyGaidNeedsWake     = FALSE;
    port->ProxyUsb2State         = 0u;
    port->DpAuxOn               = FALSE;
    port->DpXbarRouted          = FALSE;
    port->DpXbarLinkUp          = FALSE;
    port->DpActivePairs         = 0u;
    port->DpLinkRateMbps        = 0u;
    port->DpXbarState           = 0u;
    port->DpTunnelConnected     = FALSE;
    port->DpTunnelHpdLevel      = FALSE;
    port->DpTunnelDpIn          = 0u;
    port->DpTunnelMaxRateMbps   = 0u;
    port->DpTunnelMaxLanes      = 0u;
    RtlZeroMemory(port->DpTunnelRates, sizeof(port->DpTunnelRates));
    port->HdmiPowerRequested    = FALSE;
    port->Hdmi5vWasOn           = FALSE;
    port->HdmiInitialSettleDone = FALSE;
    port->T6050Usb2Active       = FALSE;
    port->T6050Usb3Prepared     = FALSE;
    port->T6050CioPrepared      = FALSE;
    port->T6050FwRunning        = FALSE;
    if (port->T6050FwDataSaved != NULL) {
        ExFreePoolWithTag(port->T6050FwDataSaved, APPLE_TYPEC_TAG);
        port->T6050FwDataSaved = NULL;
    }
    port->Snapshot.ActivePhyMode = APPLE_TYPEC_MODE_OFF;
}

/* A sleep of the SoC cuts the power of the ports while this device stays in D0,
 * so no D0Entry runs after it (README "Sleep of the SoC", S1-S7). */
static BOOLEAN PortLinkLostLocked(PAPPLE_TYPEC_DEVICE_CONTEXT Ctx, PAPPLE_TYPEC_PORT_STATE Port) {
    ntasi_typec_link_regs regs;

    if (!Port->Present || Port->FixedHdmi || Port->ProxyUsb4Only || Port->Core == NULL ||
        Ctx->Profile == NULL || Ctx->Profile->IsT6050ComboPhy) {
        return FALSE;
    }
    if (Port->ActivePhyMode != APPLE_TYPEC_MODE_USB3 &&
        Port->ActivePhyMode != APPLE_TYPEC_MODE_DP) {
        return FALSE;
    }
    RtlZeroMemory(&regs, sizeof(regs));
    regs.misc         = RegRead32(Port->Core, ATCPHY_MISC);
    regs.power_stat   = RegRead32(Port->Core, ATCPHY_POWER_STAT);
    regs.on_usb3_pipe = Port->Pipe != NULL && Port->PipeState == APPLE_TYPEC_PIPE_USB3;
    if (regs.on_usb3_pipe) {
        regs.mux      = RegRead32(Port->Pipe, PIPE_MUX_CTRL);
        regs.mux_mask = Ctx->Profile->PipeMuxReadbackMask;
        regs.mux_usb3 = Ctx->Profile->PipeMuxUsb3Expected;
    }
    if (!ntasi_typec_link_lost(&regs)) {
        return FALSE;
    }
    TYPEC_LOG(DPFLTR_INFO_LEVEL,
              "port%u: mode %u lost its power (MISC=0x%x STAT=0x%x MUX=0x%x); setting it up again\n",
              Port->PortIndex, Port->ActivePhyMode, regs.misc, regs.power_stat, regs.mux);
    return TRUE;
}

static void RecoverLostPortLocked(PAPPLE_TYPEC_DEVICE_CONTEXT Ctx, PAPPLE_TYPEC_PORT_STATE Port) {
    WdfWaitLockAcquire(Ctx->DpLock, NULL);
    if (Port->DpAuxOn) {
        Port->DpConnGen++; /* the display driver's link is gone too */
    }
    ResetPortAfterPowerLossLocked(Port);
    WdfWaitLockRelease(Ctx->DpLock);
}

typedef struct _APPLE_TYPEC_DP_NOTIFY_SNAP {
    uint32_t DpConn;
    uint32_t DpConnGen;
    BOOLEAN  DpHpdLevel;
    BOOLEAN  DpAuxOn;
} APPLE_TYPEC_DP_NOTIFY_SNAP;

static void SnapshotDpStatesLocked(
    PAPPLE_TYPEC_DEVICE_CONTEXT Ctx,
    APPLE_TYPEC_DP_NOTIFY_SNAP Snap[APPLE_TYPEC_MAX_PORTS])
{
    for (uint32_t i = 0; i < APPLE_TYPEC_MAX_PORTS; i++) {
        Snap[i].DpConn     = Ctx->Ports[i].Snapshot.DpConn;
        Snap[i].DpConnGen  = Ctx->Ports[i].DpConnGen;
        Snap[i].DpHpdLevel = Ctx->Ports[i].DpHpdLevel;
        Snap[i].DpAuxOn    = Ctx->Ports[i].DpAuxOn;
    }
}

static uint32_t DiffDpStatesLocked(
    PAPPLE_TYPEC_DEVICE_CONTEXT Ctx,
    const APPLE_TYPEC_DP_NOTIFY_SNAP Before[APPLE_TYPEC_MAX_PORTS])
{
    uint32_t mask = 0u;
    for (uint32_t i = 0; i < APPLE_TYPEC_MAX_PORTS; i++) {
        if (Ctx->Ports[i].Snapshot.DpConn != Before[i].DpConn ||
            Ctx->Ports[i].DpConnGen != Before[i].DpConnGen ||
            Ctx->Ports[i].DpHpdLevel != Before[i].DpHpdLevel ||
            Ctx->Ports[i].DpAuxOn != Before[i].DpAuxOn) {
            mask |= (1u << i);
        }
    }
    return mask;
}

/*
 * Fast-path probe on intermediate 25 ms / 50 ms ticks:
 * - Fixed built-in HDMI (every 25 ms): single MMIO GPIO read; triggers full
 *   PollFixedHdmiPortLocked immediately on any HPD edge (no USB/xHCI involved).
 * - USB-C ports (every 50 ms): read only Ace3 STATUS + DATA_STATUS (2 SPMI
 *   reads), and ONLY accelerate events that cannot disrupt active xHCI
 *   enumeration:
 *     1. Cable unplug (plug 1 -> 0)
 *     2. DP disconnect or HPD edge while DP is already active / AUX is on
 *   Fresh USB-C plug-ins (OFF -> USB2/USB3/DP/USB4) stay on the 250 ms full
 *   poll so multi-function USB-C hubs finish USB-PD negotiation before PHY
 *   configuration instead of hitting transient reconfigs mid-enumeration.
 */
static void FastCheckPortLocked(
    PAPPLE_TYPEC_DEVICE_CONTEXT Ctx,
    PAPPLE_TYPEC_PORT_STATE Port,
    BOOLEAN CheckUsbC)
{
    if (!Port->Present || Port->ModeRetryCooldown > 0u) {
        return;
    }
    if (Port->FixedHdmi) {
        if (!Port->HdmiPowerRequested || !Port->HdmiInitialSettleDone) {
            return;
        }
        uint32_t cfg = 0u;
        int hpd = SampleFixedHdmiHpd(Port, &cfg);
        BOOLEAN hpdHigh = (hpd > 0) ? TRUE : FALSE;
        if (hpd >= 0 && hpdHigh != Port->DpHpdLevel) {
            PollFixedHdmiPortLocked(Ctx, Port, FALSE);
        }
        return;
    }
    if (!CheckUsbC) {
        return;
    }
    if (Ctx->Profile != NULL && Ctx->Profile->IsT6050ComboPhy) {
        return;
    }
    if (Port->ProxyUsb4Only && Port->ProxyGaidNeedsWake) {
        return;
    }
    uint32_t status = 0u, dataStatus = 0u;
    if (!NT_SUCCESS(Ace3ReadReg(Ctx, Port, ACE3_REG_STATUS, (uint8_t *)&status, 4))) {
        return;
    }
    if (!NT_SUCCESS(Ace3ReadReg(Ctx, Port, ACE3_REG_DATA_STATUS, (uint8_t *)&dataStatus, 4))) {
        return;
    }
    if (Port->ProxyUsb4Only) {
        /* Keep Port 0 proxy USB2/USB4 tick timers strictly on 250 ms full ticks,
         * while still reacting immediately to DP Alt Mode / HPD transitions. */
        if (((dataStatus ^ Port->LastAceDataStatus) & (ACE3_DS_DP_CONN | ACE3_DS_HPD_LEVEL)) != 0u) {
            PollOnePortLocked(Ctx, Port, FALSE);
        }
        return;
    }
    BOOLEAN plugNow = ((status & ACE3_STATUS_PLUG_PRESENT) != 0u);
    BOOLEAN dpNow   = ((dataStatus & ACE3_DS_DP_CONN) != 0u);
    BOOLEAN hpdNow  = ((dataStatus & ACE3_DS_HPD_LEVEL) != 0u);
    BOOLEAN fastUnplug = (!plugNow && Port->Snapshot.PlugPresent != 0u);
    BOOLEAN fastDpEdge = (Port->DpAuxOn || Port->Snapshot.DpConn != 0u) &&
                         (!dpNow || (hpdNow != Port->DpHpdLevel));
    BOOLEAN fastAttachReady = FALSE;
    if (!plugNow && Port->PlugWasPresent && Port->Snapshot.PlugPresent == 0u) {
        Port->PlugWasPresent      = FALSE;
        Port->AttachSettlePending = FALSE;
        Port->PlugAttachQpc       = 0ULL;
    } else if (plugNow && Port->ActivePhyMode == APPLE_TYPEC_MODE_OFF) {
        LARGE_INTEGER qpcFreqLi;
        ULONGLONG nowQpc = (ULONGLONG)KeQueryPerformanceCounter(&qpcFreqLi).QuadPart;
        ULONGLONG qpcFreq = (qpcFreqLi.QuadPart > 0) ? (ULONGLONG)qpcFreqLi.QuadPart : 24000000ULL;
        if (!Port->PlugWasPresent) {
            Port->PlugWasPresent      = TRUE;
            Port->AttachSettlePending = TRUE;
            Port->PlugAttachQpc       = nowQpc;
        }
        if (Port->AttachSettlePending) {
            /* Short-circuit settle only for USB4/TBT (final negotiated mode);
             * let multi-function USB3+DP hubs finish the 400 ms PD settle so
             * they do not jump into 4-lane DP before USB3_CONN asserts. */
            BOOLEAN isUsb4OrTbt = ((dataStatus & (ACE3_DS_USB4_CONN | ACE3_DS_TBT_CONN)) != 0u);
            ULONGLONG settleTicks = (qpcFreq * APPLE_TYPEC_USB4_SETTLE_MS) / 1000ULL;
            if (isUsb4OrTbt ||
                (Port->PlugAttachQpc != 0ULL && (ULONGLONG)(nowQpc - Port->PlugAttachQpc) >= settleTicks)) {
                fastAttachReady = TRUE;
            }
        }
    }
    if (fastUnplug || fastDpEdge || fastAttachReady) {
        PollOnePortLocked(Ctx, Port, FALSE);
    }
}

VOID AppleTypeCEvtPollWorkItem(WDFWORKITEM WorkItem) {
    WDFDEVICE device = (WDFDEVICE)WdfWorkItemGetParentObject(WorkItem);
    PAPPLE_TYPEC_DEVICE_CONTEXT ctx = AppleTypeCGetContext(device);
    APPLE_TYPEC_DP_NOTIFY_SNAP before[APPLE_TYPEC_MAX_PORTS];
    uint32_t changedDpMask = 0u;

    WdfWaitLockAcquire(ctx->Lock, NULL);
    if (!ctx->Stopping) {
        SnapshotDpStatesLocked(ctx, before);
        uint32_t fastTick = ++ctx->FastPollTicks;
        BOOLEAN forcedFull = (InterlockedExchange(&ctx->ForceFullPoll, 0) != 0);
        BOOLEAN fullTick = forcedFull || (fastTick == 1u) || ((fastTick % 10u) == 0u);
        BOOLEAN usbFastTick = (!fullTick) && ((fastTick % 2u) == 0u);

        if (fullTick) {
            ctx->PollTicks++;
            for (uint32_t i = 0; i < APPLE_TYPEC_MAX_PORTS; i++) {
                BOOLEAN lost = PortLinkLostLocked(ctx, &ctx->Ports[i]);
                if (lost) {
                    RecoverLostPortLocked(ctx, &ctx->Ports[i]);
                }
                PollOnePortLocked(ctx, &ctx->Ports[i], lost);
            }
            PollMagSafeLocked(ctx, FALSE);
        } else {
            for (uint32_t i = 0; i < APPLE_TYPEC_MAX_PORTS; i++) {
                FastCheckPortLocked(ctx, &ctx->Ports[i], usbFastTick);
            }
        }
        changedDpMask = DiffDpStatesLocked(ctx, before);
    }
    WdfWaitLockRelease(ctx->Lock);

    /* Notify AppleDisplayExt outside ctx->Lock to avoid lock inversion. */
    if (changedDpMask != 0u && ctx->DpCallbackObj != NULL) {
        ExNotifyCallback(ctx->DpCallbackObj, (PVOID)(ULONG_PTR)changedDpMask, NULL);
    }
}

VOID AppleTypeCEvtPollTimer(WDFTIMER Timer) {
    WDFDEVICE device = (WDFDEVICE)WdfTimerGetParentObject(Timer);
    PAPPLE_TYPEC_DEVICE_CONTEXT ctx = AppleTypeCGetContext(device);
    if (!ctx->Stopping &&
        InterlockedCompareExchange(&ctx->DisplayOff, 0, 0) == 0 &&
        ctx->PollWorkItem != NULL) {
        WdfWorkItemEnqueue(ctx->PollWorkItem);
    }
}

/* -------------------------------------------------------------------------
 * IOCTL Interface (for typec-status.exe AND AppleUsb4.sys)
 * ------------------------------------------------------------------------- */

VOID AppleTypeCEvtIoDeviceControl(
    WDFQUEUE Queue,
    WDFREQUEST Request,
    size_t OutputBufferLength,
    size_t InputBufferLength,
    ULONG IoControlCode
    )
{
    WDFDEVICE device = WdfIoQueueGetDevice(Queue);
    PAPPLE_TYPEC_DEVICE_CONTEXT ctx = AppleTypeCGetContext(device);
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    size_t bytesReturned = 0;

    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    /* Handle read-only telemetry IOCTLs lock-free so polling/PHY work never stalls callers. */
    if (IoControlCode == IOCTL_APPLE_TYPEC_GET_STATUS) {
        APPLE_TYPEC_STATUS_RESPONSE *out = NULL;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
        if (NT_SUCCESS(status)) {
            RtlZeroMemory(out, sizeof(*out));
            out->Version         = 1u;
            out->ChipId          = ctx->ChipId;
            out->BoardId         = ctx->BoardId;
            out->GuestPortMask   = ctx->GuestPortMask;
            out->HandoffValid    = ctx->HandoffValid ? 1u : 0u;
            out->HandoffSections = ctx->HandoffSections;
            out->InterruptCount  = (uint32_t)ctx->InterruptCount;
            out->PollTicks       = ctx->PollTicks;
            for (uint32_t i = 0; i < APPLE_TYPEC_MAX_PORTS; i++) {
                out->Ports[i] = ctx->Ports[i].Snapshot;
            }
            bytesReturned = sizeof(*out);
        }
        WdfRequestCompleteWithInformation(Request, status, bytesReturned);
        return;
    }
    if (IoControlCode == IOCTL_APPLE_TYPEC_GET_MAGSAFE) {
        APPLE_TYPEC_MAGSAFE_STATUS *out = NULL;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
        if (NT_SUCCESS(status)) {
            *out = ctx->MagSafeStatus;
            bytesReturned = sizeof(*out);
        }
        WdfRequestCompleteWithInformation(Request, status, bytesReturned);
        return;
    }
    if (IoControlCode == IOCTL_APPLE_TYPEC_DP_GET_STATE) {
        APPLE_TYPEC_DP_STATE_REQUEST *in = NULL;
        PVOID outRaw = NULL;
        size_t outLen = 0;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in, NULL);
        if (NT_SUCCESS(status)) {
            status = WdfRequestRetrieveOutputBuffer(Request, APPLE_TYPEC_DP_STATE_RESPONSE_V1_SIZE, &outRaw, &outLen);
        }
        if (NT_SUCCESS(status)) {
            if (in->PortIndex >= APPLE_TYPEC_MAX_PORTS || !ctx->Ports[in->PortIndex].Present) {
                status = STATUS_INVALID_PARAMETER;
            } else {
                PAPPLE_TYPEC_PORT_STATE port = &ctx->Ports[in->PortIndex];
                APPLE_TYPEC_DP_STATE_RESPONSE resp;
                RtlZeroMemory(&resp, sizeof(resp));
                resp.PortIndex    = port->PortIndex;
                if (port->DpTunnelConnected) {
                    uint32_t dpIn = (port->DpTunnelDpIn < 4u) ? port->DpTunnelDpIn : 0u;
                    resp.DpConn            = 1u;
                    resp.Flipped           = port->ActiveFlipped ? 1u : 0u;
                    resp.AuxOn             = 1u;
                    resp.ActivePairs       = 0u;
                    resp.MaxLanes          = (port->DpTunnelMaxLanes >= 1u && port->DpTunnelMaxLanes <= 4u)
                                                 ? port->DpTunnelMaxLanes : 4u;
                    resp.LinkRateMbps      = port->DpTunnelRates[dpIn];
                    resp.XbarState         = port->DpXbarState;
                    resp.XbarLinkUp        = port->DpXbarLinkUp ? 1u : 0u;
                    resp.HpdValid          = 1u;
                    resp.HpdLevel          = port->DpTunnelHpdLevel ? 1u : 0u;
                    resp.ConnGen           = port->DpConnGen;
                    resp.IsDp2Hdmi         = 0u;
                    resp.IsTunneled        = 1u;
                    resp.TunnelDpIn        = dpIn;
                    resp.TunnelMaxRateMbps = port->DpTunnelMaxRateMbps;
                    resp.TunnelMaxLanes    = resp.MaxLanes;
                } else {
                    /* Usable only once the PHY is in a DP mode, which follows the plug event. */
                    resp.DpConn       = (port->Snapshot.DpConn && port->DpAuxOn) ? 1u : 0u;
                    resp.Flipped      = port->ActiveFlipped ? 1u : 0u;
                    resp.AuxOn        = port->DpAuxOn ? 1u : 0u;
                    if (port->FixedHdmi ||
                        (port->ActivePhyMode == APPLE_TYPEC_MODE_DP && !port->ActiveDpTwoLane)) {
                        resp.ActivePairs = 0x3u;
                        resp.MaxLanes    = 4u;
                    } else if ((port->ActivePhyMode == APPLE_TYPEC_MODE_USB3 ||
                                (port->ActivePhyMode == APPLE_TYPEC_MODE_DP && port->ActiveDpTwoLane)) &&
                               port->Snapshot.DpConn) {
                        resp.ActivePairs = port->ActiveFlipped ? 0x1u : 0x2u;
                        resp.MaxLanes    = 2u;
                    }
                    resp.LinkRateMbps  = port->DpLinkRateMbps;
                    resp.XbarState     = port->DpXbarState;
                    resp.XbarLinkUp    = port->DpXbarLinkUp ? 1u : 0u;
                    resp.RegPclkStatus = port->DpRegPclkStatus;
                    resp.RegAuxPwr     = port->DpRegAuxPwr;
                    resp.RegAuxCtrl    = port->DpRegAuxCtrl;
                    resp.HpdValid      = port->DpHpdValid ? 1u : 0u;
                    resp.HpdLevel      = (resp.DpConn && port->DpHpdLevel) ? 1u : 0u;
                    resp.ConnGen       = port->DpConnGen;
                    resp.IsDp2Hdmi     = port->FixedHdmi ? 1u : 0u;
                }
                /* Older callers have a shorter buffer: they get the fields that fit. */
                bytesReturned = min(outLen, sizeof(resp));
                RtlCopyMemory(outRaw, &resp, bytesReturned);
                status = STATUS_SUCCESS;
            }
        }
        WdfRequestCompleteWithInformation(Request, status, bytesReturned);
        return;
    }

    /*
     * DP PHY / crossbar training & USB4 DP tunnel notify IOCTLs only acquire ctx->DpLock
     * so they complete promptly during DP link training and never deadlock against ctx->Lock.
     */
    if (IoControlCode == IOCTL_APPLE_TYPEC_DP_SET_RATE ||
        IoControlCode == IOCTL_APPLE_TYPEC_DP_SET_DRIVE ||
        IoControlCode == IOCTL_APPLE_TYPEC_DP_XBAR_LINK ||
        IoControlCode == IOCTL_APPLE_TYPEC_DP_TUNNEL_NOTIFY) {
        WdfWaitLockAcquire(ctx->DpLock, NULL);
        if (ctx->Stopping) {
            /* Out of D0: the queue is not power-managed (README Q3). */
            status = STATUS_DEVICE_NOT_READY;
        } else if (IoControlCode == IOCTL_APPLE_TYPEC_DP_TUNNEL_NOTIFY) {
            APPLE_TYPEC_DP_TUNNEL_NOTIFY_REQUEST *in = NULL;
            status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in, NULL);
            if (NT_SUCCESS(status)) {
                if (ctx->Profile == NULL || !ctx->Profile->SupportsDpTunnel ||
                    in->PortIndex >= APPLE_TYPEC_MAX_PORTS ||
                    !ctx->Ports[in->PortIndex].Present ||
                    in->DpInIndex >= 4u) {
                    status = STATUS_INVALID_PARAMETER;
                } else {
                    PAPPLE_TYPEC_PORT_STATE port = &ctx->Ports[in->PortIndex];
                    if (in->Connected != 0u) {
                        BOOLEAN changed = (!port->DpTunnelConnected ||
                                           port->DpTunnelDpIn != in->DpInIndex);
                        port->DpTunnelConnected   = TRUE;
                        port->DpTunnelDpIn        = in->DpInIndex;
                        port->DpTunnelMaxRateMbps = (in->MaxLinkRateMbps != 0u) ? in->MaxLinkRateMbps : 8100u;
                        port->DpTunnelMaxLanes    = (in->MaxLanes >= 1u && in->MaxLanes <= 4u) ? in->MaxLanes : 4u;
                        port->DpTunnelHpdLevel    = (in->HpdLevel != 0u) ? TRUE : FALSE;
                        port->DpXbarState         = PortDpxbarState(ctx->Profile, port);
                        if (changed) {
                            port->DpConnGen++;
                        }
                        TYPEC_LOG(DPFLTR_INFO_LEVEL,
                                  "port%u: USB4 DP tunnel CONNECTED (dpin%u max=%uMbpsx%u hpd=%u gen=%u)\n",
                                  port->PortIndex, port->DpTunnelDpIn, port->DpTunnelMaxRateMbps,
                                  port->DpTunnelMaxLanes, port->DpTunnelHpdLevel ? 1u : 0u, port->DpConnGen);
                    } else {
                        if (ctx->Profile->IsT6050ComboPhy) {
                            T6050StopAllDpTunnelClocksLocked(ctx, port);
                        } else {
                            port->DpTunnelConnected = FALSE;
                            port->DpTunnelHpdLevel  = FALSE;
                            port->DpConnGen++;
                        }
                        TYPEC_LOG(DPFLTR_INFO_LEVEL,
                                  "port%u: USB4 DP tunnel DISCONNECTED (gen=%u)\n",
                                  port->PortIndex, port->DpConnGen);
                    }
                    status = STATUS_SUCCESS;
                }
            }
        } else if (IoControlCode == IOCTL_APPLE_TYPEC_DP_SET_RATE) {
            APPLE_TYPEC_DP_RATE_REQUEST *in = NULL;
            status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in, NULL);
            if (NT_SUCCESS(status)) {
                if (ctx->Profile == NULL ||
                    (!ctx->Profile->SupportsDpAltMode && !ctx->Profile->SupportsDpTunnel) ||
                    in->PortIndex >= APPLE_TYPEC_MAX_PORTS ||
                    !ctx->Ports[in->PortIndex].Present || ctx->Ports[in->PortIndex].Core == NULL) {
                    status = STATUS_INVALID_PARAMETER;
                } else {
                    PAPPLE_TYPEC_PORT_STATE port = &ctx->Ports[in->PortIndex];
                    volatile uint8_t *xbar = PortDpxbarBase(ctx->Profile, port);
                    if (ctx->Profile->IsT6050ComboPhy && port->DpTunnelConnected) {
                        uint32_t dpIn = (port->DpTunnelDpIn < 4u) ? port->DpTunnelDpIn : 0u;
                        uint32_t muxIdx = 1u + dpIn;
                        uint32_t pclk   = 1u + dpIn;
                        uint32_t state  = PortDpxbarState(ctx->Profile, port);
                        port->DpXbarState = state;
                        if (in->LinkRateMbps == 0u) {
                            if (port->DpXbarLinkUp && xbar != NULL) {
                                (void)AtcT8142DpxbarLinkDownEx(xbar, muxIdx, state, pclk);
                                port->DpXbarLinkUp = FALSE;
                            }
                            port->DpTunnelRates[dpIn] = 0u;
                            port->DpLinkRateMbps = 0u;
                            status = T6050ApplyDpTunnelClocks(ctx, port);
                        } else {
                            uint32_t uhbr = 0u;
                            if (AppleTypeCT6050DpClkSourceCode(in->LinkRateMbps, &uhbr) == 0u) {
                                status = STATUS_INVALID_PARAMETER;
                            } else {
                                if (in->BringXbarUp && port->DpXbarLinkUp && xbar != NULL) {
                                    (void)AtcT8142DpxbarLinkDownEx(xbar, muxIdx, state, pclk);
                                    port->DpXbarLinkUp = FALSE;
                                }
                                port->DpTunnelRates[dpIn] = in->LinkRateMbps;
                                port->DpLinkRateMbps = in->LinkRateMbps;
                                status = T6050ApplyDpTunnelClocks(ctx, port);
                                if (NT_SUCCESS(status) && in->BringXbarUp && xbar != NULL) {
                                    AtcT8142DpxbarRouteEx(xbar, muxIdx, state);
                                    port->DpXbarRouted = TRUE;
                                    port->DpXbarLinkUp = AtcT8142DpxbarLinkUpEx(
                                        xbar, muxIdx, state, pclk, uhbr != 0u ? TRUE : FALSE);
                                }
                                TYPEC_LOG(DPFLTR_INFO_LEVEL,
                                          "port%u (t6050 tunnel): dpin%u rate=%u Mbps uhbr=%u xbar_up=%u st=0x%08x\n",
                                          port->PortIndex, dpIn, in->LinkRateMbps, uhbr,
                                          port->DpXbarLinkUp ? 1u : 0u, status);
                            }
                        }
                    } else if (!ctx->Profile->SupportsDpAltMode) {
                        status = STATUS_INVALID_DEVICE_STATE;
                    } else {
                        if (in->BringXbarUp && port->DpXbarLinkUp && xbar != NULL) {
                            (void)TypecDpxbarLinkDown(ctx->Profile->DpXbarKind, xbar, port->DpXbarState);
                            port->DpXbarLinkUp = FALSE;
                        }
                        if (port->DpLinkRateMbps != 0u || port->DpActivePairs != 0u) {
                            (void)AtcT8122DpLinkStop(port->Core, port->DpActivePairs);
                            port->DpLinkRateMbps = 0u;
                            port->DpActivePairs = 0u;
                        }
                        if (in->LinkRateMbps == 0u) {
                            status = STATUS_SUCCESS;
                        } else {
                            if (!port->DpAuxOn) {
                                port->DpAuxOn = AtcT8122DpAuxOn(port->Core);
                            }
                            uint8_t pairs = (port->FixedHdmi ||
                                             (port->ActivePhyMode == APPLE_TYPEC_MODE_DP && !port->ActiveDpTwoLane))
                                                ? 0x3u
                                                : (port->ActiveFlipped ? 0x1u : 0x2u);
                            if (!AtcT8122DpLinkStart(port->Core, in->LinkRateMbps, pairs)) {
                                (void)AtcT8122DpLinkStop(port->Core, pairs);
                                status = STATUS_IO_DEVICE_ERROR;
                            } else {
                                port->DpLinkRateMbps = in->LinkRateMbps;
                                port->DpActivePairs  = pairs;
                                if (in->BringXbarUp && xbar != NULL) {
                                    port->DpXbarState = PortDpxbarState(ctx->Profile, port);
                                    TypecDpxbarRoute(ctx->Profile->DpXbarKind, xbar, port->DpXbarState);
                                    port->DpXbarRouted = TRUE;
                                    port->DpXbarLinkUp = TypecDpxbarLinkUp(ctx->Profile->DpXbarKind, xbar, port->DpXbarState);
                                }
                                port->DpRegPclkStatus = DpRegRd(port->Core, ATC_T8122_DP_PCLK_STATUS);
                                port->DpRegAuxPwr     = DpRegRd(port->Core, ATC_T8122_AUX_PWR);
                                port->DpRegAuxCtrl    = DpRegRd(port->Core, ATC_T8122_AUX_CTRL);
                                TYPEC_LOG(DPFLTR_INFO_LEVEL,
                                          "port%u: DP rate=%u Mbps pairs=0x%x PCLK_STAT=0x%x xbar_up=%u\n",
                                          port->PortIndex, port->DpLinkRateMbps, port->DpActivePairs,
                                          port->DpRegPclkStatus,
                                          port->DpXbarLinkUp ? 1u : 0u);
                                status = STATUS_SUCCESS;
                            }
                        }
                    }
                }
            }
        } else if (IoControlCode == IOCTL_APPLE_TYPEC_DP_SET_DRIVE) {
            APPLE_TYPEC_DP_DRIVE_REQUEST *in = NULL;
            status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in, NULL);
            if (NT_SUCCESS(status)) {
                if (ctx->Profile == NULL ||
                    (!ctx->Profile->SupportsDpAltMode && !ctx->Profile->SupportsDpTunnel) ||
                    in->PortIndex >= APPLE_TYPEC_MAX_PORTS ||
                    !ctx->Ports[in->PortIndex].Present || ctx->Ports[in->PortIndex].Core == NULL ||
                    in->LaneCount == 0u || in->LaneCount > 4u) {
                    status = STATUS_INVALID_PARAMETER;
                } else if (ctx->Ports[in->PortIndex].DpTunnelConnected) {
                    /* Tunneled DP has no local analog Type-C TX PHY to program. */
                    status = STATUS_SUCCESS;
                } else if (!ctx->Profile->SupportsDpAltMode) {
                    status = STATUS_INVALID_DEVICE_STATE;
                } else {
                    PAPPLE_TYPEC_PORT_STATE port = &ctx->Ports[in->PortIndex];
                    uint8_t pairs = port->DpActivePairs;
                    if (pairs == 0u) {
                        pairs = (port->FixedHdmi ||
                                 (port->ActivePhyMode == APPLE_TYPEC_MODE_DP && !port->ActiveDpTwoLane))
                                    ? 0x3u
                                    : (port->ActiveFlipped ? 0x1u : 0x2u);
                    }
                    status = STATUS_SUCCESS;
                    for (uint32_t lane = 0; lane < in->LaneCount; lane++) {
                        uint8_t v = in->Voltage[lane];
                        uint8_t pre = in->PreEmph[lane];
                        if (v > 3u || pre > 3u || (v + pre) > 3u) {
                            status = STATUS_INVALID_PARAMETER;
                            break;
                        }
                        uint32_t preset = kAtcT8122DpPresets[v][pre];
                        uint32_t n = lane / 2u;
                        uint32_t pair = (pairs == 2u || (pairs == 3u && n != 0u)) ? 1u : 0u;
                        BOOLEAN isTx = ((lane & 1u) != 0u) ? TRUE : FALSE;
                        AtcT8122DpLaneDrive(port->Core, pair, isTx, preset);
                    }
                }
            }
        } else {
            APPLE_TYPEC_DP_XBAR_REQUEST *in = NULL;
            status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in, NULL);
            if (NT_SUCCESS(status)) {
                volatile uint8_t *xbar = (ctx->Profile != NULL &&
                                          (ctx->Profile->SupportsDpAltMode || ctx->Profile->SupportsDpTunnel) &&
                                          in->PortIndex < APPLE_TYPEC_MAX_PORTS &&
                                          ctx->Ports[in->PortIndex].Present)
                                             ? PortDpxbarBase(ctx->Profile, &ctx->Ports[in->PortIndex])
                                             : NULL;
                if (xbar == NULL) {
                    status = STATUS_INVALID_PARAMETER;
                } else {
                    PAPPLE_TYPEC_PORT_STATE port = &ctx->Ports[in->PortIndex];
                    port->DpXbarState = PortDpxbarState(ctx->Profile, port);
                    if (ctx->Profile->IsT6050ComboPhy && port->DpTunnelConnected) {
                        uint32_t dpIn   = (port->DpTunnelDpIn < 4u) ? port->DpTunnelDpIn : 0u;
                        uint32_t muxIdx = 1u + dpIn;
                        uint32_t pclk   = 1u + dpIn;
                        if (in->Up == 2u) {
                            /* Route-only during DPTX ACTIVATE before link rate clocks exist. */
                            AtcT8142DpxbarRouteEx(xbar, muxIdx, port->DpXbarState);
                            port->DpXbarRouted = TRUE;
                            status = STATUS_SUCCESS;
                        } else if (in->Up == 1u) {
                            if (port->DpXbarLinkUp) {
                                status = STATUS_SUCCESS;
                            } else {
                                BOOLEAN uhbr = (port->DpTunnelRates[dpIn] >= 10000u) ? TRUE : FALSE;
                                AtcT8142DpxbarRouteEx(xbar, muxIdx, port->DpXbarState);
                                port->DpXbarRouted = TRUE;
                                port->DpXbarLinkUp = AtcT8142DpxbarLinkUpEx(
                                    xbar, muxIdx, port->DpXbarState, pclk, uhbr);
                                if (!port->DpXbarLinkUp) {
                                    TYPEC_LOG(DPFLTR_WARNING_LEVEL,
                                              "port%u (t6050 tunnel): dpxbar dpin%u link up failed (804=0x%x 818=0x%x 82c=0x%x)\n",
                                              port->PortIndex, dpIn,
                                              DpRegRd(xbar, 0x804u),
                                              DpRegRd(xbar, 0x818u),
                                              DpRegRd(xbar, 0x82Cu));
                                }
                                status = port->DpXbarLinkUp ? STATUS_SUCCESS : STATUS_IO_DEVICE_ERROR;
                            }
                        } else {
                            if (port->DpXbarLinkUp) {
                                (void)AtcT8142DpxbarLinkDownEx(xbar, muxIdx, port->DpXbarState, pclk);
                                port->DpXbarLinkUp = FALSE;
                            }
                            status = STATUS_SUCCESS;
                        }
                    } else if (in->Up == 2u) {
                        TypecDpxbarRoute(ctx->Profile->DpXbarKind, xbar, port->DpXbarState);
                        port->DpXbarRouted = TRUE;
                        status = STATUS_SUCCESS;
                    } else if (in->Up != 0u) {
                        if (port->DpXbarLinkUp) {
                            status = STATUS_SUCCESS;
                        } else {
                            TypecDpxbarRoute(ctx->Profile->DpXbarKind, xbar, port->DpXbarState);
                            port->DpXbarRouted = TRUE;
                            port->DpXbarLinkUp = TypecDpxbarLinkUp(ctx->Profile->DpXbarKind, xbar, port->DpXbarState);
                            if (!port->DpXbarLinkUp) {
                                TYPEC_LOG(DPFLTR_WARNING_LEVEL,
                                          "port%u: dpxbar link up settle failed (804=0x%x 818=0x%x 82c=0x%x)\n",
                                          port->PortIndex,
                                          DpRegRd(xbar, 0x804u),
                                          DpRegRd(xbar, 0x818u),
                                          DpRegRd(xbar, 0x82Cu));
                            }
                            status = port->DpXbarLinkUp ? STATUS_SUCCESS : STATUS_IO_DEVICE_ERROR;
                        }
                    } else {
                        if (port->DpXbarLinkUp) {
                            (void)TypecDpxbarLinkDown(ctx->Profile->DpXbarKind, xbar, port->DpXbarState);
                            port->DpXbarLinkUp = FALSE;
                        }
                        status = STATUS_SUCCESS;
                    }
                }
            }
        }
        WdfWaitLockRelease(ctx->DpLock);
        WdfRequestCompleteWithInformation(Request, status, bytesReturned);
        return;
    }

    WdfWaitLockAcquire(ctx->Lock, NULL);
    if (ctx->Stopping) {
        /* Out of D0: the queue is not power-managed (README Q3). */
        WdfWaitLockRelease(ctx->Lock);
        WdfRequestCompleteWithInformation(Request, STATUS_DEVICE_NOT_READY, 0);
        return;
    }

    switch (IoControlCode) {

    case IOCTL_APPLE_TYPEC_SET_MODE: {
        APPLE_TYPEC_MODE_REQUEST *in = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in, NULL);
        if (NT_SUCCESS(status)) {
            if (in->PortIndex >= APPLE_TYPEC_MAX_PORTS || !ctx->Ports[in->PortIndex].Present ||
                in->Mode > APPLE_TYPEC_MODE_USB4) {
                status = STATUS_INVALID_PARAMETER;
            } else {
                PAPPLE_TYPEC_PORT_STATE port = &ctx->Ports[in->PortIndex];
                port->OverrideMode  = in->Mode;
                port->ForceFlip     = in->ForceFlip ? TRUE : FALSE;
                port->ForcedFlipped = in->Flipped ? TRUE : FALSE;
                PollOnePortLocked(ctx, port, TRUE);
                status = (port->LastError == 0) ? STATUS_SUCCESS : (NTSTATUS)port->LastError;
            }
        }
        break;
    }

    case IOCTL_APPLE_TYPEC_SET_PIPE: {
        APPLE_TYPEC_PIPE_REQUEST *in = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in, NULL);
        if (NT_SUCCESS(status)) {
            if (in->PortIndex >= APPLE_TYPEC_MAX_PORTS || !ctx->Ports[in->PortIndex].Present) {
                status = STATUS_INVALID_PARAMETER;
            } else {
                PAPPLE_TYPEC_PORT_STATE port = &ctx->Ports[in->PortIndex];
                if (port->ProxyUsb4Only || port->FixedHdmi) {
                    status = STATUS_SUCCESS;
                } else if (in->PipeTarget == APPLE_TYPEC_PIPE_DUMMY) {
                    status = PipeSwitchToDummy(ctx, port, TRUE);
                } else if (in->PipeTarget == APPLE_TYPEC_PIPE_USB3) {
                    status = PipeSwitchToUsb3Host(ctx, port);
                } else if (in->PipeTarget == APPLE_TYPEC_PIPE_USB4) {
                    status = PipeSwitchToUsb4Routed(ctx, port);
                } else {
                    status = STATUS_INVALID_PARAMETER;
                }
            }
        }
        break;
    }

    case IOCTL_APPLE_TYPEC_SEND_CMD: {
        APPLE_TYPEC_CMD_REQUEST *in = NULL;
        APPLE_TYPEC_CMD_RESPONSE *out = NULL;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID *)&in, NULL);
        if (NT_SUCCESS(status)) {
            status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID *)&out, NULL);
        }
        if (NT_SUCCESS(status)) {
            PAPPLE_TYPEC_PORT_STATE targetPort = NULL;
            if (in->PortIndex < APPLE_TYPEC_MAX_PORTS && ctx->Ports[in->PortIndex].Present) {
                targetPort = &ctx->Ports[in->PortIndex];
            } else if (in->PortIndex == APPLE_TYPEC_MAGSAFE_PORT_INDEX && ctx->MagSafePort.Present) {
                targetPort = &ctx->MagSafePort;
            }
            if (targetPort == NULL || targetPort->FixedHdmi || in->DataInLen > sizeof(in->DataIn)) {
                status = STATUS_INVALID_PARAMETER;
            } else {
                /* METHOD_BUFFERED aliases input and output SystemBuffer; snapshot request first. */
                APPLE_TYPEC_CMD_REQUEST req = *in;
                RtlZeroMemory(out, sizeof(*out));
                NTSTATUS cmdSt = Ace3Exec4cc(ctx, targetPort, req.FourCc,
                                             req.DataInLen ? req.DataIn : NULL, req.DataInLen,
                                             out->DataOut, sizeof(out->DataOut));
                out->Status = (uint32_t)cmdSt;
                out->DataOutLen = NT_SUCCESS(cmdSt) ? sizeof(out->DataOut) : 0;
                bytesReturned = sizeof(*out);
                status = STATUS_SUCCESS;
            }
        }
        break;
    }

    case IOCTL_APPLE_TYPEC_FORCE_POLL: {
        for (uint32_t i = 0; i < APPLE_TYPEC_MAX_PORTS; i++) {
            PollOnePortLocked(ctx, &ctx->Ports[i], TRUE);
        }
        PollMagSafeLocked(ctx, TRUE);
        status = STATUS_SUCCESS;
        break;
    }

    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    WdfWaitLockRelease(ctx->Lock);
    WdfRequestCompleteWithInformation(Request, status, bytesReturned);
}

/* -------------------------------------------------------------------------
 * KMDF PnP / Power / Interrupt Callbacks
 * ------------------------------------------------------------------------- */

static volatile uint8_t *MapMmio(PHYSICAL_ADDRESS Pa, ULONG Len, BOOLEAN Cached) {
    return (volatile uint8_t *)MmMapIoSpaceEx(
        Pa, Len,
        Cached ? (PAGE_READONLY) : (PAGE_READWRITE | PAGE_NOCACHE));
}

NTSTATUS AppleTypeCEvtDevicePrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated
    )
{
    PAPPLE_TYPEC_DEVICE_CONTEXT ctx = AppleTypeCGetContext(Device);
    ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
    CM_PARTIAL_RESOURCE_DESCRIPTOR mems[48];
    ULONG memCount = 0;

    ctx->InterruptObjCount = 0;
    RtlZeroMemory(ctx->Interrupts, sizeof(ctx->Interrupts));

    for (ULONG i = 0; i < count; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
        if (d == NULL) {
            continue;
        }
        if (d->Type == CmResourceTypeMemory && memCount < ARRAYSIZE(mems)) {
            mems[memCount++] = *d;
        } else if (d->Type == CmResourceTypeInterrupt &&
                   ctx->InterruptObjCount < APPLE_TYPEC_MAX_SPMI_BUSES) {
            WDF_INTERRUPT_CONFIG irqCfg;
            WDF_INTERRUPT_CONFIG_INIT(&irqCfg, AppleTypeCEvtInterruptIsr, AppleTypeCEvtInterruptDpc);
            irqCfg.InterruptRaw = WdfCmResourceListGetDescriptor(ResourcesRaw, i);
            irqCfg.InterruptTranslated = d;
            NTSTATUS irqStatus = WdfInterruptCreate(
                Device, &irqCfg, WDF_NO_OBJECT_ATTRIBUTES,
                &ctx->Interrupts[ctx->InterruptObjCount]);
            if (NT_SUCCESS(irqStatus)) {
                ctx->InterruptObjCount++;
            } else {
                TYPEC_LOG(DPFLTR_WARNING_LEVEL,
                          "WdfInterruptCreate[%lu] failed 0x%08x (continuing polled)\n",
                          ctx->InterruptObjCount, irqStatus);
                ctx->Interrupts[ctx->InterruptObjCount] = NULL;
            }
        }
    }

    TYPEC_LOG(DPFLTR_INFO_LEVEL, "PrepareHardware: %lu memory resources, %lu interrupts\n",
              memCount, ctx->InterruptObjCount);
    if (memCount < 4) {
        TYPEC_LOG(DPFLTR_ERROR_LEVEL, "expected >= 4 memory resources, got %lu\n", memCount);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    ctx->SpmiBase[0] = MapMmio(mems[0].u.Memory.Start, mems[0].u.Memory.Length, FALSE);
    ctx->SpmiLen[0]  = mems[0].u.Memory.Length;
    ctx->PmgrNubPa   = mems[1].u.Memory.Start;
    ctx->PmgrNubBase = MapMmio(mems[1].u.Memory.Start, mems[1].u.Memory.Length, FALSE);
    ctx->PmgrNubLen  = mems[1].u.Memory.Length;
    ctx->PmgrAtcPa   = mems[2].u.Memory.Start;
    ctx->PmgrAtcBase = MapMmio(mems[2].u.Memory.Start, mems[2].u.Memory.Length, FALSE);
    ctx->PmgrAtcLen  = mems[2].u.Memory.Length;
    ctx->HandoffBase = (uint8_t *)MapMmio(mems[3].u.Memory.Start, mems[3].u.Memory.Length, TRUE);
    ctx->HandoffLen  = mems[3].u.Memory.Length;

    if (!ctx->SpmiBase[0] || !ctx->PmgrNubBase || !ctx->PmgrAtcBase || !ctx->HandoffBase) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    NTSTATUS handoffStatus = ValidateHandoff(ctx);
    if (!NT_SUCCESS(handoffStatus)) {
        return handoffStatus;
    }

    const APPLE_TYPEC_SOC_PROFILE *prof = ctx->Profile;
    ULONG idx = 4;
    if (prof->SpmiBusCount > 1u) {
        if (memCount < 5) {
            TYPEC_LOG(DPFLTR_ERROR_LEVEL, "%s expected >= 5 shared memory resources, got %lu\n",
                      prof->Name, memCount);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        ctx->SpmiBase[1] = MapMmio(mems[4].u.Memory.Start, mems[4].u.Memory.Length, FALSE);
        ctx->SpmiLen[1]  = mems[4].u.Memory.Length;
        if (!ctx->SpmiBase[1]) {
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        idx = 5;
    }
    ULONG perPortMems = prof->HasLioaAperture ? 7u : 6u;

    if (prof->IsT6050ComboPhy) {
        PHYSICAL_ADDRESS clkPa;
        clkPa.QuadPart = (LONGLONG)T6050_DP_CLK_SRC_PAGE_PA;
        ctx->T6050DpClkSrcPage = MapMmio(clkPa, 0x1000u, FALSE);
        if (ctx->T6050DpClkSrcPage != NULL) {
            ctx->T6050DpClkSrcPageLen = 0x1000u;
        }
        if ((uint64_t)ctx->PmgrNubPa.QuadPart > T6050_PMGR_COMMON_DP_PA(0u, 0u)) {
            PHYSICAL_ADDRESS nubPagePa;
            nubPagePa.QuadPart = (LONGLONG)T6050_PMGR_NUB_PAGE_PA;
            ctx->T6050PmgrNubPage = MapMmio(nubPagePa, 0x1000u, FALSE);
            if (ctx->T6050PmgrNubPage != NULL) {
                ctx->T6050PmgrNubPageLen = 0x1000u;
            }
        }
    }

    for (uint32_t p = 0; p < APPLE_TYPEC_MAX_PORTS; p++) {
        if ((ctx->GuestPortMask & (1u << p)) == 0) {
            continue;
        }
        if (idx + perPortMems > memCount) {
            TYPEC_LOG(DPFLTR_ERROR_LEVEL, "port%u missing MMIO resources (idx=%lu count=%lu)\n",
                      p, idx, memCount);
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        PAPPLE_TYPEC_PORT_STATE port = &ctx->Ports[p];
        RtlZeroMemory(port, sizeof(*port));
        port->Present       = TRUE;
        port->ProxyUsb4Only = ((ctx->ProxyUsb4PortMask & (1u << p)) != 0) ? TRUE : FALSE;
        port->PortIndex     = p;
        port->SpmiBus       = prof->HpmBus[p];
        port->HpmUsid       = prof->HpmUsid[p];
        port->CorePa        = mems[idx].u.Memory.Start;
        port->Core          = MapMmio(mems[idx].u.Memory.Start, mems[idx].u.Memory.Length, FALSE);
        port->CoreLen       = mems[idx].u.Memory.Length;
        if ((prof->SupportsDpAltMode || prof->SupportsDpTunnel) &&
            prof->DpXbarKind != AppleTypeCDpXbarNone &&
            port->CoreLen < prof->DpXbarOffset + 0x1000u && port->CorePa.QuadPart != 0) {
            PHYSICAL_ADDRESS xbarPa;
            xbarPa.QuadPart = port->CorePa.QuadPart + (LONGLONG)prof->DpXbarOffset;
            port->DpXbar    = MapMmio(xbarPa, 0x4000u, FALSE);
            port->DpXbarLen = (port->DpXbar != NULL) ? 0x4000u : 0u;
        }
        idx++;
        port->Axi2af        = MapMmio(mems[idx].u.Memory.Start, mems[idx].u.Memory.Length, FALSE);
        port->Axi2afLen     = mems[idx].u.Memory.Length;
        idx++;
        if (prof->HasLioaAperture) {
            port->Lioa    = MapMmio(mems[idx].u.Memory.Start, mems[idx].u.Memory.Length, FALSE);
            port->LioaLen = mems[idx].u.Memory.Length;
            idx++;
        }
        if (port->ProxyUsb4Only) {
            /* Leave USB2PHY, USB2EVT, PIPEHANDLER, and DRD unmapped so Aura's USB2 proxy is untouchable. */
            idx += 4;
            if (!port->Core || !port->Axi2af || (prof->HasLioaAperture && !port->Lioa)) {
                return STATUS_INSUFFICIENT_RESOURCES;
            }
            TYPEC_LOG(DPFLTR_INFO_LEVEL, "port%u: proxy-shared USB4-only mode enabled (USB2/PIPE unmapped)\n", p);
        } else {
            port->Usb2Phy    = MapMmio(mems[idx].u.Memory.Start, mems[idx].u.Memory.Length, FALSE);
            port->Usb2PhyLen = mems[idx].u.Memory.Length;
            idx++;
            port->Usb2Evt    = MapMmio(mems[idx].u.Memory.Start, mems[idx].u.Memory.Length, FALSE);
            port->Usb2EvtLen = mems[idx].u.Memory.Length;
            idx++;
            port->Pipe       = MapMmio(mems[idx].u.Memory.Start, mems[idx].u.Memory.Length, FALSE);
            port->PipeLen    = mems[idx].u.Memory.Length;
            idx++;
            port->DrdCfg     = MapMmio(mems[idx].u.Memory.Start, mems[idx].u.Memory.Length, FALSE);
            port->DrdCfgLen  = mems[idx].u.Memory.Length;
            idx++;

            if (!port->Core || !port->Axi2af || (prof->HasLioaAperture && !port->Lioa) ||
                !port->Usb2Phy || !port->Usb2Evt || !port->Pipe || !port->DrdCfg) {
                return STATUS_INSUFFICIENT_RESOURCES;
            }
            if (prof->DrdDwc3Pa[p] != 0ULL) {
                PHYSICAL_ADDRESS dwcGlblPa;
                dwcGlblPa.QuadPart = (LONGLONG)(prof->DrdDwc3Pa[p] + DWC3_GLBL_PAGE_OFF);
                port->Dwc3Global = MapMmio(dwcGlblPa, DWC3_GLBL_PAGE_LEN, FALSE);
                if (port->Dwc3Global != NULL) {
                    port->Dwc3GlobalLen = DWC3_GLBL_PAGE_LEN;
                    if (Dwc3IsOutOfReset(port)) {
                        uint32_t snpsId = RegRead32(port->Dwc3Global, DWC3_GLBL_GSNPSID_OFF);
                        if (!Dwc3SnpsIdValid(snpsId)) {
                            TYPEC_LOG(DPFLTR_WARNING_LEVEL,
                                      "port%u: unexpected DWC3 GSNPSID=0x%08x at 0x%llx; skipping PIPE3 reset\n",
                                      p, snpsId, (unsigned long long)prof->DrdDwc3Pa[p]);
                            MmUnmapIoSpace((PVOID)port->Dwc3Global, port->Dwc3GlobalLen);
                            port->Dwc3Global = NULL;
                            port->Dwc3GlobalLen = 0;
                        }
                    }
                }
            }
        }
        port->ActivePhyMode = APPLE_TYPEC_MODE_OFF;
        port->PipeState     = APPLE_TYPEC_PIPE_DUMMY;
    }

    /* Discover fixed built-in HDMI ATCPHY port (port-type=6 + dp2hdmi-gpio0) from live ADT */
    if (prof->SupportsDpAltMode) {
        APPLE_ADT_WIN_MAP full;

        if (AppleAdtWinMapLive(&full)) {
            APPLE_ADT_DP2HDMI_INFO *hInfo = (APPLE_ADT_DP2HDMI_INFO *)ExAllocatePool2(
                POOL_FLAG_NON_PAGED, sizeof(*hInfo), APPLE_TYPEC_TAG);
            if (hInfo != NULL) {
                if (AppleAdtQueryDp2Hdmi(full.Bytes, full.Size, hInfo) &&
                            hInfo->AtcPortValid &&
                            hInfo->HpdValid &&
                            hInfo->AtcPortIndex < APPLE_TYPEC_MAX_PORTS &&
                            !ctx->Ports[hInfo->AtcPortIndex].Present) {
                            uint32_t hp = hInfo->AtcPortIndex;
                            PAPPLE_TYPEC_PORT_STATE port = &ctx->Ports[hp];
                            PHYSICAL_ADDRESS pa;

                            RtlZeroMemory(port, sizeof(*port));
                            port->PortIndex         = hp;
                            port->FixedHdmi         = TRUE;
                            port->HpmUsid           = 0xFFu;
                            port->HdmiHpdActiveHigh = TRUE;
                            port->HdmiHpdPin        = hInfo->HpdGpioPin;
                            for (uint32_t pi = 0u;
                                 pi < hInfo->AtcPmgrPsCount && port->HdmiPmgrCount < ARRAYSIZE(port->HdmiPmgrEntryPage);
                                 pi++) {
                                uint64_t psPa = hInfo->AtcPmgrPsPas[pi];
                                uint64_t pagePa;
                                uint32_t pageIdx = ARRAYSIZE(port->HdmiPmgrPages);
                                if (psPa == 0ULL) {
                                    continue;
                                }
                                pagePa = psPa & ~0xFFFULL;
                                for (uint32_t m = 0u; m < port->HdmiPmgrPageCount; m++) {
                                    if (port->HdmiPmgrPagePas[m] == pagePa) {
                                        pageIdx = m;
                                        break;
                                    }
                                }
                                if (pageIdx == ARRAYSIZE(port->HdmiPmgrPages) &&
                                    port->HdmiPmgrPageCount < ARRAYSIZE(port->HdmiPmgrPages)) {
                                    PHYSICAL_ADDRESS pmgrPa;
                                    volatile uint8_t *mapped;
                                    pmgrPa.QuadPart = (LONGLONG)pagePa;
                                    mapped = MapMmio(pmgrPa, 0x1000u, FALSE);
                                    if (mapped != NULL) {
                                        pageIdx = port->HdmiPmgrPageCount++;
                                        port->HdmiPmgrPagePas[pageIdx] = pagePa;
                                        port->HdmiPmgrPages[pageIdx]   = mapped;
                                    }
                                }
                                if (pageIdx < port->HdmiPmgrPageCount) {
                                    uint32_t ei = port->HdmiPmgrCount++;
                                    port->HdmiPmgrEntryPage[ei] = (uint8_t)pageIdx;
                                    port->HdmiPmgrEntryOff[ei]  = (uint16_t)(psPa & 0xFFFULL);
                                }
                            }

                            pa.QuadPart    = (LONGLONG)hInfo->AtcCorePa;
                            port->CorePa   = pa;
                            port->CoreLen  = (ULONG)hInfo->AtcCoreSize;
                            port->Core     = MapMmio(pa, port->CoreLen, FALSE);

                            if (hInfo->AtcAxi2afPa != 0ULL && hInfo->AtcAxi2afSize != 0ULL) {
                                pa.QuadPart     = (LONGLONG)hInfo->AtcAxi2afPa;
                                port->Axi2afLen = (ULONG)hInfo->AtcAxi2afSize;
                                port->Axi2af    = MapMmio(pa, port->Axi2afLen, FALSE);
                            }
                            if (hInfo->AtcDpXbarPa != 0ULL && hInfo->AtcDpXbarSize != 0ULL) {
                                pa.QuadPart     = (LONGLONG)hInfo->AtcDpXbarPa;
                                port->DpXbarLen = (ULONG)hInfo->AtcDpXbarSize;
                                port->DpXbar    = MapMmio(pa, port->DpXbarLen, FALSE);
                            }
                            pa.QuadPart          = (LONGLONG)hInfo->HpdGpioPa;
                            port->HdmiHpdGpioLen = (ULONG)hInfo->HpdGpioSize;
                            port->HdmiHpdGpio    = MapMmio(pa, port->HdmiHpdGpioLen, FALSE);

                            if (port->Core != NULL && port->Axi2af != NULL && port->HdmiHpdGpio != NULL) {
                                /* Extract live ADT tunables for this fixed HDMI atc-phy */
                                APPLE_ADT_TUNABLE_TRIPLE *axiBuf = (APPLE_ADT_TUNABLE_TRIPLE *)ExAllocatePool2(
                                    POOL_FLAG_NON_PAGED, 128u * sizeof(*axiBuf), APPLE_TYPEC_TAG);
                                APPLE_ADT_TUNABLE_TRIPLE *cmnBuf = (APPLE_ADT_TUNABLE_TRIPLE *)ExAllocatePool2(
                                    POOL_FLAG_NON_PAGED, 256u * sizeof(*cmnBuf), APPLE_TYPEC_TAG);
                                if (axiBuf != NULL && cmnBuf != NULL) {
                                    uint32_t na = 0u, nc = 0u;
                                    AppleAdtQueryAtcPhyDpTunables(full.Bytes, full.Size, hp, axiBuf, 128u, &na, cmnBuf, 256u, &nc);
                                    if (na > 0u) {
                                        port->AdtAxiTunables     = (AURA_USBC_TUNABLE_TRIPLE *)axiBuf;
                                        port->AdtAxiTunableCount = na;
                                        axiBuf = NULL;
                                    }
                                    if (nc > 0u) {
                                        port->AdtCmnTunables     = (AURA_USBC_TUNABLE_TRIPLE *)cmnBuf;
                                        port->AdtCmnTunableCount = nc;
                                        cmnBuf = NULL;
                                    }
                                }
                                if (axiBuf != NULL) ExFreePoolWithTag(axiBuf, APPLE_TYPEC_TAG);
                                if (cmnBuf != NULL) ExFreePoolWithTag(cmnBuf, APPLE_TYPEC_TAG);

                                port->Present       = TRUE;
                                port->ActivePhyMode = APPLE_TYPEC_MODE_OFF;
                                port->PipeState     = APPLE_TYPEC_PIPE_DUMMY;
                                port->Snapshot.Present    = 1u;
                                port->Snapshot.PortIndex  = hp;
                                port->Snapshot.HpmUsid    = 0xFFu;
                                port->Snapshot.ModeFourCc = 0x494D4448u; /* 'HDMI' */
                                TYPEC_LOG(DPFLTR_INFO_LEVEL,
                                          "port%u (fixed-hdmi) discovered from live ADT: core=0x%llx+0x%lx axi=0x%llx+0x%lx xbar=0x%llx hpd_gpio=0x%llx[%u] pmgr=%u(%u pg) tunables=(%u,%u)\n",
                                          hp,
                                          (unsigned long long)hInfo->AtcCorePa,
                                          port->CoreLen,
                                          (unsigned long long)hInfo->AtcAxi2afPa,
                                          port->Axi2afLen,
                                          (unsigned long long)hInfo->AtcDpXbarPa,
                                          (unsigned long long)hInfo->HpdGpioPa,
                                          hInfo->HpdGpioPin,
                                          port->HdmiPmgrCount,
                                          port->HdmiPmgrPageCount,
                                          port->AdtAxiTunableCount,
                                          port->AdtCmnTunableCount);
                            } else {
                                UnmapFixedHdmiPmgrPages(port);
                                if (port->DpXbar != NULL)      { MmUnmapIoSpace((PVOID)port->DpXbar, port->DpXbarLen); port->DpXbar = NULL; port->DpXbarLen = 0; }
                                if (port->Core != NULL)        { MmUnmapIoSpace((PVOID)port->Core, port->CoreLen); port->Core = NULL; port->CoreLen = 0; }
                                if (port->Axi2af != NULL)      { MmUnmapIoSpace((PVOID)port->Axi2af, port->Axi2afLen); port->Axi2af = NULL; port->Axi2afLen = 0; }
                                if (port->HdmiHpdGpio != NULL) { MmUnmapIoSpace((PVOID)port->HdmiHpdGpio, port->HdmiHpdGpioLen); port->HdmiHpdGpio = NULL; port->HdmiHpdGpioLen = 0; }
                                port->FixedHdmi = FALSE;
                            }
                        } else if (hInfo->AtcUnsupportedLayout) {
                            TYPEC_LOG(DPFLTR_WARNING_LEVEL,
                                      "port%u (fixed-hdmi): skipping unverified atc-phy reg layout (entries=%u; verified layout is 30-entry T6030/T8122)\n",
                                      hInfo->AtcUnsupportedPortIndex,
                                      hInfo->AtcUnsupportedRegCount);
                        }
                        ExFreePoolWithTag(hInfo, APPLE_TYPEC_TAG);
                    }
                    AppleAdtWinUnmap(&full);
                }
            }

    RtlZeroMemory(&ctx->MagSafePort, sizeof(ctx->MagSafePort));
    RtlZeroMemory(&ctx->MagSafeStatus, sizeof(ctx->MagSafeStatus));
    if (prof->HasMagSafeHpm &&
        prof->MagSafeHpmBus < 2u &&
        ctx->SpmiBase[prof->MagSafeHpmBus] != NULL &&
        prof->MagSafeHpmUsid != 0u &&
        prof->MagSafeHpmUsid != 0xFFu) {
        BOOLEAN collision = FALSE;
        for (uint32_t p = 0; p < APPLE_TYPEC_MAX_PORTS; p++) {
            if (ctx->Ports[p].Present &&
                ctx->Ports[p].SpmiBus == prof->MagSafeHpmBus &&
                ctx->Ports[p].HpmUsid == prof->MagSafeHpmUsid) {
                collision = TRUE;
                break;
            }
        }
        if (!collision) {
            ctx->MagSafePort.Present   = TRUE;
            ctx->MagSafePort.PortIndex = APPLE_TYPEC_MAGSAFE_PORT_INDEX;
            ctx->MagSafePort.SpmiBus   = prof->MagSafeHpmBus;
            ctx->MagSafePort.HpmUsid   = prof->MagSafeHpmUsid;
            ctx->MagSafeStatus.Present = 1u;
            ctx->MagSafeStatus.SpmiBus = prof->MagSafeHpmBus;
            ctx->MagSafeStatus.HpmUsid = prof->MagSafeHpmUsid;
            TYPEC_LOG(DPFLTR_INFO_LEVEL, "MagSafe 3 HPM discovered: bus=%u usid=0x%02x\n",
                      prof->MagSafeHpmBus, prof->MagSafeHpmUsid);
        }
    }

    if (ctx->DisplayStateHandle == NULL) {
        NTSTATUS pwrSt = PoRegisterPowerSettingCallback(
            WdfDeviceWdmGetDeviceObject(Device),
            &kTypecGuidConsoleDisplayState,
            AppleTypeCDisplayStateCallback,
            ctx,
            &ctx->DisplayStateHandle);
        if (!NT_SUCCESS(pwrSt))
            ctx->DisplayStateHandle = NULL;
    }

    if (ctx->DpCallbackObj == NULL) {
        UNICODE_STRING dpCbName;
        OBJECT_ATTRIBUTES dpCbOa;
        RtlInitUnicodeString(&dpCbName, APPLE_TYPEC_DP_CALLBACK_NAME);
        InitializeObjectAttributes(&dpCbOa, &dpCbName, OBJ_CASE_INSENSITIVE | OBJ_PERMANENT, NULL, NULL);
        if (!NT_SUCCESS(ExCreateCallback(&ctx->DpCallbackObj, &dpCbOa, TRUE, TRUE))) {
            ctx->DpCallbackObj = NULL;
        }
    }

    return STATUS_SUCCESS;
}

static void UnmapIf(volatile uint8_t **Ptr, ULONG *Len) {
    if (*Ptr != NULL && *Len != 0) {
        MmUnmapIoSpace((PVOID)*Ptr, *Len);
        *Ptr = NULL;
        *Len = 0;
    }
}

NTSTATUS AppleTypeCEvtDeviceReleaseHardware(WDFDEVICE Device, WDFCMRESLIST ResourcesTranslated) {
    PAPPLE_TYPEC_DEVICE_CONTEXT ctx = AppleTypeCGetContext(Device);
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    ctx->Stopping = TRUE;
    if (ctx->DisplayStateHandle != NULL) {
        PoUnregisterPowerSettingCallback(ctx->DisplayStateHandle);
        ctx->DisplayStateHandle = NULL;
    }
    if (ctx->PollTimer != NULL) {
        WdfTimerStop(ctx->PollTimer, TRUE);
    }
    if (ctx->PollWorkItem != NULL) {
        WdfWorkItemFlush(ctx->PollWorkItem);
    }
    if (ctx->DpCallbackObj != NULL) {
        ObDereferenceObject(ctx->DpCallbackObj);
        ctx->DpCallbackObj = NULL;
    }

    WdfWaitLockAcquire(ctx->Lock, NULL);
    PowerOffFixedHdmiRailsLocked(ctx);
    WdfWaitLockRelease(ctx->Lock);

    for (uint32_t p = 0; p < APPLE_TYPEC_MAX_PORTS; p++) {
        UnmapFixedHdmiPmgrPages(&ctx->Ports[p]);
        UnmapIf(&ctx->Ports[p].DpXbar,  &ctx->Ports[p].DpXbarLen);
        UnmapIf(&ctx->Ports[p].Core,    &ctx->Ports[p].CoreLen);
        UnmapIf(&ctx->Ports[p].Axi2af,  &ctx->Ports[p].Axi2afLen);
        UnmapIf(&ctx->Ports[p].Lioa,    &ctx->Ports[p].LioaLen);
        UnmapIf(&ctx->Ports[p].Usb2Phy, &ctx->Ports[p].Usb2PhyLen);
        UnmapIf(&ctx->Ports[p].Usb2Evt, &ctx->Ports[p].Usb2EvtLen);
        UnmapIf(&ctx->Ports[p].Pipe,        &ctx->Ports[p].PipeLen);
        UnmapIf(&ctx->Ports[p].DrdCfg,      &ctx->Ports[p].DrdCfgLen);
        UnmapIf(&ctx->Ports[p].Dwc3Global,  &ctx->Ports[p].Dwc3GlobalLen);
        UnmapIf(&ctx->Ports[p].HdmiHpdGpio, &ctx->Ports[p].HdmiHpdGpioLen);
        if (ctx->Ports[p].AdtAxiTunables != NULL) {
            ExFreePoolWithTag(ctx->Ports[p].AdtAxiTunables, APPLE_TYPEC_TAG);
            ctx->Ports[p].AdtAxiTunables = NULL;
            ctx->Ports[p].AdtAxiTunableCount = 0u;
        }
        if (ctx->Ports[p].AdtCmnTunables != NULL) {
            ExFreePoolWithTag(ctx->Ports[p].AdtCmnTunables, APPLE_TYPEC_TAG);
            ctx->Ports[p].AdtCmnTunables = NULL;
            ctx->Ports[p].AdtCmnTunableCount = 0u;
        }
        if (ctx->Ports[p].T6050FwDataSaved != NULL) {
            ExFreePoolWithTag(ctx->Ports[p].T6050FwDataSaved, APPLE_TYPEC_TAG);
            ctx->Ports[p].T6050FwDataSaved = NULL;
        }
        ctx->Ports[p].ActiveDpTwoLane   = FALSE;
        ctx->Ports[p].ActiveUsb2Host    = FALSE;
        ctx->Ports[p].PlugWasPresent    = FALSE;
        ctx->Ports[p].PlugAttachQpc     = 0ULL;
        ctx->Ports[p].T6050Usb2Active   = FALSE;
        ctx->Ports[p].T6050Usb3Prepared = FALSE;
        ctx->Ports[p].T6050CioPrepared  = FALSE;
        ctx->Ports[p].T6050FwRunning    = FALSE;
        ctx->Ports[p].Present = FALSE;
        ctx->Ports[p].FixedHdmi = FALSE;
    }
    ctx->MagSafePort.Present = FALSE;
    /* KMDF deletes PrepareHardware-created WDFINTERRUPT objects automatically. */
    RtlZeroMemory(ctx->Interrupts, sizeof(ctx->Interrupts));
    ctx->InterruptObjCount = 0;
    UnmapIf(&ctx->SpmiBase[0], &ctx->SpmiLen[0]);
    UnmapIf(&ctx->SpmiBase[1], &ctx->SpmiLen[1]);
    UnmapIf(&ctx->PmgrNubBase, &ctx->PmgrNubLen);
    UnmapIf(&ctx->PmgrAtcBase, &ctx->PmgrAtcLen);
    UnmapIf(&ctx->T6050PmgrNubPage, &ctx->T6050PmgrNubPageLen);
    UnmapIf(&ctx->T6050DpClkSrcPage, &ctx->T6050DpClkSrcPageLen);
    if (ctx->HandoffBase != NULL && ctx->HandoffLen != 0) {
        MmUnmapIoSpace(ctx->HandoffBase, ctx->HandoffLen);
        ctx->HandoffBase = NULL;
        ctx->HandoffLen = 0;
    }
    return STATUS_SUCCESS;
}

/* After S4 the SoC was cold-booted: put each port back to what PrepareHardware
 * leaves (README "Hibernation", H1-H6). Soft state only; no MMIO. */
static void ResetPortsAfterColdBootLocked(PAPPLE_TYPEC_DEVICE_CONTEXT Ctx) {
    for (uint32_t p = 0; p < APPLE_TYPEC_MAX_PORTS; p++) {
        if (Ctx->Ports[p].Present) {
            ResetPortAfterPowerLossLocked(&Ctx->Ports[p]);
        }
    }
    Ctx->MagSafePort.HpmAwake = FALSE;
}

/* Detect cold SoC power loss via ATCPHY hardware state (covers hybrid sleep as
 * well as S4 hibernate when PowerActionHibernate was not signaled). */
static BOOLEAN DetectHardwareColdResetLocked(PAPPLE_TYPEC_DEVICE_CONTEXT Ctx) {
    for (uint32_t p = 0; p < APPLE_TYPEC_MAX_PORTS; p++) {
        PAPPLE_TYPEC_PORT_STATE port = &Ctx->Ports[p];
        if (!port->Present || port->ActivePhyMode == APPLE_TYPEC_MODE_OFF || port->Core == NULL) {
            continue;
        }
        if (Ctx->Profile != NULL && Ctx->Profile->IsT6050ComboPhy) {
            if ((port->ActivePhyMode == APPLE_TYPEC_MODE_USB3 ||
                 port->ActivePhyMode == APPLE_TYPEC_MODE_USB4) &&
                port->CoreLen >= T6050_ATC_RESET_OFF + 8u &&
                (RegRead32(port->Core, T6050_ATC_RESET_OFF + 4u) & 0x3u) != 0x3u) {
                return TRUE;
            }
            continue;
        }
        if ((RegRead32(port->Core, ATCPHY_MISC) & ATCPHY_MISC_RESET_N) == 0u ||
            (RegRead32(port->Core, ATCPHY_POWER_STAT) & ATCPHY_POWER_SLEEP_SMALL) == 0u) {
            return TRUE;
        }
    }
    return FALSE;
}

NTSTATUS AppleTypeCEvtDeviceD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState) {
    PAPPLE_TYPEC_DEVICE_CONTEXT ctx = AppleTypeCGetContext(Device);

    WdfWaitLockAcquire(ctx->Lock, NULL);
    ctx->Stopping = FALSE;
    if (PreviousState == WdfPowerDeviceD3 &&
        (ctx->HibernateExit || DetectHardwareColdResetLocked(ctx))) {
        TYPEC_LOG(DPFLTR_INFO_LEVEL, "resume from S4/cold-D3: resetting port state to first-start values\n");
        WdfWaitLockAcquire(ctx->DpLock, NULL);
        ResetPortsAfterColdBootLocked(ctx);
        WdfWaitLockRelease(ctx->DpLock);
    }
    ctx->HibernateExit = FALSE;
    ctx->AuraUsbProxyCtlSupported = QueryAuraUsbProxyCtlCap();
    TYPEC_LOG(DPFLTR_INFO_LEVEL, "D0Entry: AuraUsbProxyCtlSupported=%u\n",
              ctx->AuraUsbProxyCtlSupported ? 1u : 0u);

    for (uint32_t p = 0; p < APPLE_TYPEC_MAX_PORTS; p++) {
        PAPPLE_TYPEC_PORT_STATE port = &ctx->Ports[p];
        if (!port->Present) {
            continue;
        }
        if (port->FixedHdmi) {
            /* Always re-request PCON + HDMI +5V rails after any D0Exit -> D0Entry transition. */
            port->HdmiPowerRequested    = FALSE;
            port->Hdmi5vWasOn           = FALSE;
            port->HdmiInitialSettleDone = FALSE;
            PollOnePortLocked(ctx, port, TRUE);
            continue;
        }
        /* Wake guest Ace3 HPM, ensure S0 power state (SSPS 0), and bring up ATCPHY! */
        if (NT_SUCCESS(SpmiWakeup(ctx, port->SpmiBus, port->HpmUsid))) {
            port->HpmAwake = TRUE;
            uint32_t modeCc = 0;
            uint8_t pstate = 0xFF;
            (void)Ace3ReadReg(ctx, port, ACE3_REG_MODE, (uint8_t *)&modeCc, 4);
            if (modeCc != 0x614D4244u /* 'DBMa' */ &&
                NT_SUCCESS(Ace3ReadReg(ctx, port, ACE3_REG_POWER_STATE, &pstate, 1)) && pstate != 0) {
                uint8_t s0 = 0;
                (void)Ace3Exec4cc(ctx, port, "SSPS", &s0, 1, NULL, 0);
            }
            port->ProxyGaidNeedsWake   = FALSE;
            port->ProxyGaidWaitTicks   = 0u;
            port->ProxyGaidWakeRetries = 0u;
        }
        PollOnePortLocked(ctx, port, TRUE);
    }

    if (ctx->MagSafePort.Present) {
        PAPPLE_TYPEC_PORT_STATE ms = &ctx->MagSafePort;
        NTSTATUS wakeSt = SpmiWakeup(ctx, ms->SpmiBus, ms->HpmUsid);
        ctx->MagSafeStatus.WakeStatus = (uint32_t)wakeSt;
        ctx->MagSafeStatus.SspsStatus = (uint32_t)STATUS_SUCCESS;
        if (NT_SUCCESS(wakeSt)) {
            ms->HpmAwake = TRUE;
            uint32_t modeCc = 0, preStatus = 0;
            uint8_t pstate = 0xFFu;
            (void)Ace3ReadReg(ctx, ms, ACE3_REG_MODE, (uint8_t *)&modeCc, 4);
            (void)Ace3ReadReg(ctx, ms, ACE3_REG_POWER_STATE, &pstate, 1);
            (void)Ace3ReadReg(ctx, ms, ACE3_REG_STATUS, (uint8_t *)&preStatus, 4);
            ctx->MagSafeStatus.PreWakeMode       = modeCc;
            ctx->MagSafeStatus.PreWakePowerState = pstate;
            ctx->MagSafeStatus.PreWakeStatus     = preStatus;
            if (modeCc != 0x614D4244u /* 'DBMa' */ && pstate != 0u && pstate != 0xFFu) {
                uint8_t s0 = 0u;
                NTSTATUS sspsSt = Ace3Exec4cc(ctx, ms, "SSPS", &s0, 1, NULL, 0);
                ctx->MagSafeStatus.SspsStatus = (uint32_t)sspsSt;
            }
            TYPEC_LOG(DPFLTR_INFO_LEVEL,
                      "MagSafe3 D0Entry: bus=%u usid=0x%02x preMode=0x%08x prePstate=0x%02x preSt=0x%08x sspsSt=0x%08x\n",
                      ms->SpmiBus, ms->HpmUsid, modeCc, pstate, preStatus, ctx->MagSafeStatus.SspsStatus);
        } else {
            TYPEC_LOG(DPFLTR_WARNING_LEVEL,
                      "MagSafe3 D0Entry: SpmiWakeup(bus=%u usid=0x%02x) failed 0x%08x\n",
                      ms->SpmiBus, ms->HpmUsid, wakeSt);
        }
        PollMagSafeLocked(ctx, TRUE);
    }

    ctx->FastPollTicks = 0u;
    WdfWaitLockRelease(ctx->Lock);

    if (ctx->PollTimer != NULL && InterlockedCompareExchange(&ctx->DisplayOff, 0, 0) == 0) {
        WdfTimerStart(ctx->PollTimer, WDF_REL_TIMEOUT_IN_MS(25));
    }
    return STATUS_SUCCESS;
}

NTSTATUS AppleTypeCEvtDeviceD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState) {
    PAPPLE_TYPEC_DEVICE_CONTEXT ctx = AppleTypeCGetContext(Device);

    ctx->Stopping = TRUE;
    if (ctx->PollTimer != NULL) {
        WdfTimerStop(ctx->PollTimer, TRUE);
    }
    if (ctx->PollWorkItem != NULL) {
        WdfWorkItemFlush(ctx->PollWorkItem);
    }
    /* Fence: a hardware IOCTL already past its Stopping check finishes here (README Q4). */
    WdfWaitLockAcquire(ctx->Lock, NULL);
    POWER_ACTION powerAction = WdfDeviceGetSystemPowerAction(Device);
    if (ctx->Profile != NULL && ctx->Profile->IsT6050ComboPhy &&
        TargetState == WdfPowerDeviceD3Final &&
        powerAction == PowerActionNone) {
        for (uint32_t p = 0; p < APPLE_TYPEC_MAX_PORTS; p++) {
            if (ctx->Ports[p].Present && !ctx->Ports[p].T6050CioPrepared) {
                T6050ComboStop(ctx, &ctx->Ports[p]);
                ctx->Ports[p].ActivePhyMode = APPLE_TYPEC_MODE_OFF;
            }
        }
    }
    WdfWaitLockAcquire(ctx->DpLock, NULL);
    WdfWaitLockRelease(ctx->DpLock);
    if (TargetState != WdfPowerDeviceD0) {
        PowerOffFixedHdmiRailsLocked(ctx);
    }
    WdfWaitLockRelease(ctx->Lock);
    ctx->HibernateExit =
        (TargetState == WdfPowerDeviceD3 &&
         (powerAction == PowerActionHibernate ||
          powerAction == PowerActionShutdownOff)) ? TRUE : FALSE;
    return STATUS_SUCCESS;
}

BOOLEAN AppleTypeCEvtInterruptIsr(WDFINTERRUPT Interrupt, ULONG MessageID) {
    WDFDEVICE device = WdfInterruptGetDevice(Interrupt);
    PAPPLE_TYPEC_DEVICE_CONTEXT ctx = AppleTypeCGetContext(device);
    UNREFERENCED_PARAMETER(MessageID);

    InterlockedIncrement(&ctx->InterruptCount);
    WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

VOID AppleTypeCEvtInterruptDpc(WDFINTERRUPT Interrupt, WDFOBJECT AssociatedObject) {
    WDFDEVICE device = WdfInterruptGetDevice(Interrupt);
    PAPPLE_TYPEC_DEVICE_CONTEXT ctx = AppleTypeCGetContext(device);
    UNREFERENCED_PARAMETER(AssociatedObject);

    if (!ctx->Stopping && ctx->PollWorkItem != NULL) {
        InterlockedExchange(&ctx->ForceFullPoll, 1);
        WdfWorkItemEnqueue(ctx->PollWorkItem);
    }
}

NTSTATUS AppleTypeCEvtDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit) {
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_TIMER_CONFIG timerCfg;
    WDF_WORKITEM_CONFIG workCfg;
    WDF_IO_QUEUE_CONFIG queueCfg;
    UNICODE_STRING ntName;
    UNICODE_STRING dosName;
    WDFDEVICE device;
    PAPPLE_TYPEC_DEVICE_CONTEXT ctx;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    RtlInitUnicodeString(&ntName, APPLE_TYPEC_NT_DEVICE_NAME);
    status = WdfDeviceInitAssignName(DeviceInit, &ntName);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = AppleTypeCEvtDevicePrepareHardware;
    pnp.EvtDeviceReleaseHardware = AppleTypeCEvtDeviceReleaseHardware;
    pnp.EvtDeviceD0Entry         = AppleTypeCEvtDeviceD0Entry;
    pnp.EvtDeviceD0Exit          = AppleTypeCEvtDeviceD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, APPLE_TYPEC_DEVICE_CONTEXT);
    status = WdfDeviceCreate(&DeviceInit, &attrs, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    ctx = AppleTypeCGetContext(device);
    RtlZeroMemory(ctx, sizeof(*ctx));
    ctx->Device = device;
    ctx->Stopping = TRUE; /* no hardware IOCTLs before the first D0Entry (README Q3) */

    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = device;
    status = WdfWaitLockCreate(&attrs, &ctx->Lock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = device;
    status = WdfWaitLockCreate(&attrs, &ctx->DpLock);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_WORKITEM_CONFIG_INIT(&workCfg, AppleTypeCEvtPollWorkItem);
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = device;
    status = WdfWorkItemCreate(&workCfg, &attrs, &ctx->PollWorkItem);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_TIMER_CONFIG_INIT_PERIODIC(&timerCfg, AppleTypeCEvtPollTimer, 25);
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = device;
    status = WdfTimerCreate(&timerCfg, &attrs, &ctx->PollTimer);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* SPMI bus interrupts are connected dynamically in PrepareHardware for every
     * CmResourceTypeInterrupt (up to APPLE_TYPEC_MAX_SPMI_BUSES), independent of HWID. */
    ctx->InterruptObjCount = 0;

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queueCfg, WdfIoQueueDispatchParallel);
    queueCfg.EvtIoDeviceControl = AppleTypeCEvtIoDeviceControl;
    /* Not power-managed: AppleUsb4 calls in synchronously from its own D0Exit
     * path, and a held request would hang sleep (README Q1/Q2). */
    queueCfg.PowerManaged = WdfFalse;
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfIoQueueCreate(device, &queueCfg, &attrs, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    RtlInitUnicodeString(&dosName, APPLE_TYPEC_DOS_DEVICE_NAME);
    status = WdfDeviceCreateSymbolicLink(device, &dosName);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    return STATUS_SUCCESS;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath) {
    WDF_DRIVER_CONFIG config;
    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);
    WDF_DRIVER_CONFIG_INIT(&config, AppleTypeCEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}
