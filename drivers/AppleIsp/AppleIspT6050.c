/* SPDX-License-Identifier: MIT */
/*
 * AppleIspT6050.c -- Apple M5 Pro (T6050 / J714s) ISP17a backend.
 *
 * Register layouts, non-overlapping PMGR group-1 power sequence, 4-level
 * T8110 v2 DART + DAPF setup (HOST_SID_MASK 0x0CC3, remap {1,6,7,10,11}),
 * H17 0x290-byte boot handshake, H17 CISP commands, and capture watchdog
 * verified against live J714s ADT (/arm-io/isp0, /arm-io/dart-isp0,
 * /arm-io/eic mmio-wd-isp, /arm-io/pmp0, /arm-io/pmgr).
 */

#include "AppleIsp.h"

static VOID AppleIspT6050UnmapResources(_Inout_ PNTASI_ISP_DEVICE Device);
static VOID AppleIspT6050Teardown(_Inout_ PNTASI_ISP_DEVICE Device);

#define NTASI_ISP_T6050_COPROC_PA     0x580000000ULL
#define NTASI_ISP_T6050_COPROC_LEN    0x1604000u /* T6050 ISP17c coproc window */
#define NTASI_ISP_T6050_MBOX_PA       0x582924000ULL
#define NTASI_ISP_T6050_MBOX_LEN      0x1000u
#define NTASI_ISP_T6050_GPIO_OFF      0x1d0u     /* 0x5829241d0 (0x20 B) */
#define NTASI_ISP_T6050_MBOX2_OFF     0x464u     /* 0x582924464 (0x10 B) */
#define NTASI_ISP_T6050_WDT_PA        0x5c3b50000ULL
#define NTASI_ISP_T6050_WDT_LEN       0x8000u
#define NTASI_ISP_T6050_DART0_PA      0x5828c0000ULL
#define NTASI_ISP_T6050_DART1_PA      0x5828e0000ULL
#define NTASI_ISP_T6050_DART2_PA      0x582900000ULL
#define NTASI_ISP_T6050_DART_LEN      0xc000u
#define NTASI_ISP_T6050_DAPF_PA       0x5828d0000ULL
#define NTASI_ISP_T6050_DAPF_LEN      0x4000u

/* Non-overlapping PMGR group-1 windows (0x280900000; avoids ANE at 0x3A8 and 0x3C0..0x3D3) */
#define NTASI_ISP_T6050_PMGR_PA       0x280900000ULL
#define NTASI_ISP_T6050_PMGR_LEN      0x400u
#define T6050_PS_ISPSENS0             0x100u
#define T6050_PS_ISP_SYS              0x3a0u
#define T6050_PS_ISP_CPU              0x3b0u
#define T6050_PS_ISP_FE               0x3b8u
#define T6050_PS_DPRX                 0x3d8u
#define T6050_PS_ISP_SECURE           0x3e0u
#define T6050_PS_ISP_BE               0x3e8u
#define T6050_PS_ISP_CLR              0x3f0u

static const ULONG g_T6050SubDomains[] = {
    T6050_PS_ISP_CPU,
    T6050_PS_ISP_FE,
    T6050_PS_DPRX,
    T6050_PS_ISP_SECURE,
    T6050_PS_ISP_BE,
    T6050_PS_ISP_CLR,
};

#define NTASI_ISP_T6050_IOVA_BASE         0x10000000000ULL /* BIT(40) */
#define NTASI_ISP_T6050_FW_IOVA_MASK      0x3ffffffffffULL /* 42-bit DVA */
#define NTASI_ISP_T6050_HEAP_TOP          0x2000000ULL     /* 32 MiB main memory */
#define NTASI_ISP_T6050_SHARED_SIZE       0xde000000ULL
#define NTASI_ISP_T6050_DART_VM_LIMIT     (NTASI_ISP_T6050_IOVA_BASE + NTASI_ISP_T6050_HEAP_TOP + NTASI_ISP_T6050_SHARED_SIZE)
#define NTASI_ISP_T6050_PLATFORM_ID       0x74u
#define NTASI_ISP_T6050_CAM_SCHEME        0x10ULL
#define NTASI_ISP_T6050_META_SIZE         0x4d00u
#define NTASI_ISP_T6050_META_STRIDE       0x8000u
#define NTASI_ISP_T6050_CAPMETA_BUFFERS   8u
#define NTASI_ISP_T6050_CAPMETA_SIZE      0x29fc0u
#define NTASI_ISP_T6050_CAPMETA_STRIDE    0x2c000u
#define NTASI_ISP_T6050_SENSOR_IMX958     0x958u
#define NTASI_ISP_T6050_CONFIG_INDEX      8u
#define NTASI_ISP_T6050_MLVNR_CONFIG_INDEX 7u
#define NTASI_ISP_T6050_BASE_INPUT_W      1520u
#define NTASI_ISP_T6050_BASE_INPUT_H      1440u
#define NTASI_ISP_T6050_LENS_CIRCLE       470u
#define T6050_PEER_DOORBELL_PA            0x581668000ULL
#define T6050_PEER_DOORBELL_VAL           0x10u

static __forceinline ULONGLONG T6050FwIova(_In_ ULONGLONG Raw)
{
    return Raw & NTASI_ISP_T6050_FW_IOVA_MASK;
}

static BOOLEAN T6050SetfileValidate(_In_reads_bytes_(Len) const uint8_t *Buf, _In_ ULONG Len)
{
    return ntasi_isp_setfile_is_imx958(Buf, Len) ? TRUE : FALSE;
}

static VOID T6050SetfileFixup(_Inout_updates_bytes_(Len) uint8_t *Buf, _In_ ULONG Len)
{
    (VOID)ntasi_isp_setfile_fixup_h17(Buf, Len);
}

static const PCWSTR g_T6050SetfilePaths[6] = {
    L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\isp_2226_02XX.dat",
    L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\isp_2226_01XX.dat",
    L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\isp_2224_01XX.dat",
    L"\\SystemRoot\\System32\\drivers\\apple\\isp_2226_02XX.dat",
    L"\\SystemRoot\\System32\\drivers\\apple\\isp_2224_01XX.dat",
    L"\\SystemRoot\\System32\\drivers\\apple-isp-imx958-setfile.bin",
};

/* Coprocessor registers within 0x580000000 (size 0x1801000) */
#define T6050_COPROC_FABRIC_0      0x748u
#define T6050_COPROC_FABRIC_1      0x848u
#define T6050_COPROC_FABRIC_2      0x948u
#define T6050_COPROC_FABRIC_3      0xa50u
#define T6050_COPROC_EDPRCR        0x1010310u
#define T6050_COPROC_RVBAR         0x1050000u
#define T6050_COPROC_QUIESCE       0x1600040u
#define T6050_COPROC_CONTROL       0x1600044u
#define T6050_COPROC_STATUS        0x1600048u
#define T6050_COPROC_RESET_ACK_0   0x1600818u
#define T6050_COPROC_RESET_ACK_1   0x160081cu
#define T6050_COPROC_IRQ_MASK_0    0x1600a00u
#define T6050_COPROC_IRQ_MASK_1    0x1600a04u
#define T6050_COPROC_IRQ_MASK_2    0x1600a08u
#define T6050_COPROC_IRQ_MASK_3    0x1600a0cu
#define T6050_COPROC_QUIESCED      (1u << 25)
#define T6050_COPROC_START         0x10u
#define T6050_COPROC_IN_WFI        0x3u

/* Mbox registers within 0x582924000 (no MBOX_IRQ_ROUTE on T6050 ISP17c) */
#define T6050_MBOX_IRQ_INT         0x00u
#define T6050_MBOX_IRQ_ENABLE      0x08u
#define T6050_MBOX_IRQ_ENABLE1     0x18u
#define T6050_MBOX_IRQ_ENABLE2     0x38u
#define T6050_MBOX_IRQ_ENABLE1_VAL 0x70000000u
#define T6050_MBOX_IRQ_ENABLE2_VAL 0x00700000u
#define T6050_MBOX2_DOORBELL       0x00u
#define T6050_MBOX2_ACK            0x0cu

/* Capture watchdog within 0x5c3b50000 */
#define T6050_WDT_KICK             0x00u
#define T6050_WDT_RELOAD           0x08u
#define T6050_WDT_CLEAR            0x0cu
#define T6050_WDT_RELOAD_VAL       0x244140u

/* DART v2 (T8110 layout, 4-level page tables) */
#define T6050_DART_PARAMS2         0x04u
#define T6050_DART_PARAMS2_CTC     (1u << 4)
#define T6050_DART_PARAMS3         0x08u
#define T6050_DART_TLB_CMD         0x80u
#define T6050_DART_TLB_CMD_BUSY    (1u << 31)
#define T6050_DART_TLB_CMD_V2      (1u << 15)
#define T6050_DART_TLB_CMD_SID     (1u << 8)
#define T6050_DART_CTC_FLUSH       0x600u
#define T6050_DART_ENABLE_STREAMS  0xc00u
#define T6050_DART_DISABLE_STREAMS 0xc20u
#define T6050_DART_TCR_BASE        0x1000u
#define T6050_DART_TTBR_BASE       0x1400u
#define T6050_DART_ERR_SID_BASE    0x8000u
#define T6050_DART_TCR_TRANSLATE   (1u << 0)
#define T6050_DART_TCR_FOUR_LEVEL  (1u << 3)
#define T6050_DART_TCR_REMAP_EN    (1u << 7)
#define T6050_DART_TTBR_VALID      (1u << 0)

/* Host-owned streams on T6050 dart-isp0: SID 0 + remapped {1,6,7,10,11} -> 0 + SID 12 */
static const ULONG g_T6050RemapSids[] = { 1u, 6u, 7u, 10u, 11u };
#define T6050_DART_SID12           12u
#define T6050_DART_HOST_SID_MASK   0x1cc3u

/* DAPF slice layout at 0x5828d0000 */
#define T6050_DAPF_STRIDE          0x40u
#define T6050_DAPF_CTRL0           0x00u
#define T6050_DAPF_CTRL1           0x04u
#define T6050_DAPF_START           0x08u
#define T6050_DAPF_END             0x10u
#define T6050_DAPF_CTRL2           0x20u
#define T6050_DAPF_CTRL0_ISP       0x31u
#define T6050_DAPF_CTRL2_DEFAULT   0x0cc3u

/* All 15 J714s fw_mmio windows (16 KiB aligned, cacheable 1:1, matching ADT dapf-instance-0) */
typedef struct _T6050_MMIO_WIN {
    ULONGLONG Base;
    ULONGLONG Size;
} T6050_MMIO_WIN;

static const T6050_MMIO_WIN g_T6050FwMmio[] = {
    { 0x0280900000ULL, 0x04000ULL }, /* PMGR ISP sub-domains (0x3B0..0x3F3) */
    { 0x0280680000ULL, 0x08000ULL }, /* pmgr reg[0]+0x80000 */
    { 0x0284e3c000ULL, 0x04000ULL }, /* pmp0 reg[0]+0x3c000 */
    { 0x029062c000ULL, 0x20000ULL }, /* aop reg[4] */
    { 0x0509660000ULL, 0x04000ULL }, /* ane0 peer doorbell */
    { 0x0286724000ULL, 0x04000ULL }, /* disp0 reg[4]+0x24000 */
    { 0x0284240000ULL, 0x28000ULL }, /* PMP PTD / scratch */
    { 0x2220004000ULL, 0x14000ULL }, /* AMCC0 */
    { 0x2222004000ULL, 0x14000ULL }, /* AMCC1 */
    { 0x2224004000ULL, 0x14000ULL }, /* AMCC2 */
    { 0x2226004000ULL, 0x14000ULL }, /* AMCC3 */
    { 0x2228004000ULL, 0x14000ULL }, /* AMCC4 */
    { 0x222a004000ULL, 0x14000ULL }, /* AMCC5 */
    { 0x222c004000ULL, 0x14000ULL }, /* AMCC6 */
    { 0x222e004000ULL, 0x14000ULL }, /* AMCC7 */
};

/* Fallback T6050 DAPF windows (exact inclusive ranges from J714s dart-isp0) */
typedef struct _T6050_DAPF_WIN {
    ULONGLONG Start;
    ULONGLONG End;
} T6050_DAPF_WIN;

static const T6050_DAPF_WIN g_T6050DefaultDapf[] = {
    { 0x02809003b0ULL, 0x02809003f3ULL },
    { 0x0280680000ULL, 0x0280687fffULL },
    { 0x0284e3c000ULL, 0x0284e3c003ULL },
    { 0x029062c000ULL, 0x0290648003ULL },
    { 0x0509660000ULL, 0x0509660003ULL },
    { 0x0286724000ULL, 0x0286724004ULL },
    { 0x0284240000ULL, 0x0284264000ULL },
    { 0x2220004000ULL, 0x22200162fcULL },
    { 0x2222004000ULL, 0x22220162fcULL },
    { 0x2224004000ULL, 0x22240162fcULL },
    { 0x2226004000ULL, 0x22260162fcULL },
    { 0x2228004000ULL, 0x22280162fcULL },
    { 0x222a004000ULL, 0x222a0162fcULL },
    { 0x222c004000ULL, 0x222c0162fcULL },
    { 0x222e004000ULL, 0x222e0162fcULL },
};

/* H17 CISP DSID broadcast-clear bases (T6050 AMCC0..7, stride 0x2000000) */
static const ULONGLONG g_T6050DsidClrBases[8] = {
    0x2220016000ULL,
    0x2222016000ULL,
    0x2224016000ULL,
    0x2226016000ULL,
    0x2228016000ULL,
    0x222a016000ULL,
    0x222c016000ULL,
    0x222e016000ULL,
};
#define T6050_DSID_CLR_RANGE       0x2fcu

/* H17 CISP opcodes */
#define H17_CMD_SET_DSID_MULTI_BC  0x3206u
#define H17_CMD_LOCAL_RAW_ENABLE   0x0125u
#define H17_CMD_MASTER_SLAVE_SYNC  0x0138u
#define H17_CMD_AE_FLICKER_FREQ    0x8212u
#define H17_CMD_TNR_BAND0_MOD      0xc11cu
#define H17_CMD_TNR_BAND0_THRESH   0xc11du
#define H17_CMD_TNR_HIGH_STRENGTH  0xc120u

#define H17_POOL_META              0x0u
#define H17_POOL_META_CAPTURE      0x8u
#define H17_POOL_RENDERED_SCL1     0x9u
#define H17_BUFLIST_POOL_CAPMETA   0x2u

#define H17_BOOTARGS_SIZE          0x290u
#define H17_CH_INFO_SIZE           0x190u

/* ----------------------------------------------------- Detect & Map */

static BOOLEAN AppleIspT6050Detect(_In_opt_ PCM_RESOURCE_LIST Translated)
{
    if (Translated == NULL || Translated->Count == 0u)
        return FALSE;

    PCM_PARTIAL_RESOURCE_LIST partial = &Translated->List[0].PartialResourceList;
    ULONG memCount = 0;
    for (ULONG i = 0; i < partial->Count; ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &partial->PartialDescriptors[i];
        if (d->Type == CmResourceTypeMemory || d->Type == CmResourceTypeMemoryLarge) {
            if (memCount == 0u &&
                (ULONGLONG)d->u.Memory.Start.QuadPart == NTASI_ISP_T6050_COPROC_PA) {
                return TRUE;
            }
            memCount++;
        }
    }
    return FALSE;
}

static NTSTATUS AppleIspT6050MapResources(_Inout_ PNTASI_ISP_DEVICE Device,
                                          _In_opt_ PCM_RESOURCE_LIST Translated)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;

    if (Translated != NULL && Translated->Count > 0u) {
        PCM_PARTIAL_RESOURCE_LIST partial = &Translated->List[0].PartialResourceList;
        for (ULONG i = 0; i < partial->Count; ++i) {
            PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &partial->PartialDescriptors[i];
            if (d->Type == CmResourceTypeInterrupt && Device->Gsiv == 0u) {
                Device->Gsiv = d->u.Interrupt.Vector;
                Device->InterruptLevel = (KIRQL)d->u.Interrupt.Level;
                Device->InterruptAffinity = d->u.Interrupt.Affinity;
                Device->InterruptLatched = (d->Flags & CM_RESOURCE_INTERRUPT_LATCHED) != 0;
                Device->Telemetry.Gsiv = Device->Gsiv;
            }
        }
    }

    ULONGLONG coprocPa = NTASI_ISP_T6050_COPROC_PA;
    ULONGLONG pmgrPa   = NTASI_ISP_T6050_PMGR_PA;
    ULONGLONG dart0Pa  = NTASI_ISP_T6050_DART0_PA;
    ULONGLONG dart1Pa  = NTASI_ISP_T6050_DART1_PA;
    ULONGLONG dart2Pa  = NTASI_ISP_T6050_DART2_PA;
    ULONGLONG dapfPa   = NTASI_ISP_T6050_DAPF_PA;

    if (s->HasAdtMmio) {
        if ((s->AdtMmio.ValidMask & APPLE_ISP_ADT_RES_COPROC) != 0u)
            coprocPa = s->AdtMmio.IspCoprocPa;
        if ((s->AdtMmio.ValidMask & APPLE_ISP_ADT_RES_PMGR) != 0u)
            pmgrPa = s->AdtMmio.PmgrPa;
        if ((s->AdtMmio.ValidMask & APPLE_ISP_ADT_RES_DARTS) != 0u) {
            dart0Pa = s->AdtMmio.DartPa[0];
            dart1Pa = s->AdtMmio.DartPa[1];
            dart2Pa = s->AdtMmio.DartPa[2];
        }
        if ((s->AdtMmio.ValidMask & APPLE_ISP_ADT_RES_DAPF) != 0u)
            dapfPa = s->AdtMmio.DapfPa;
    }

    s->Coproc  = AppleIspDirectMapPhys(coprocPa, NTASI_ISP_T6050_COPROC_LEN);
    s->Mbox    = AppleIspDirectMapPhys(NTASI_ISP_T6050_MBOX_PA,   NTASI_ISP_T6050_MBOX_LEN);
    s->Wdt     = AppleIspDirectMapPhys(NTASI_ISP_T6050_WDT_PA,    NTASI_ISP_T6050_WDT_LEN);
    s->Pmgr    = AppleIspDirectMapPhys(pmgrPa,   NTASI_ISP_T6050_PMGR_LEN);
    s->Dart[0] = AppleIspDirectMapPhys(dart0Pa,  NTASI_ISP_T6050_DART_LEN);
    s->Dart[1] = AppleIspDirectMapPhys(dart1Pa,  NTASI_ISP_T6050_DART_LEN);
    s->Dart[2] = AppleIspDirectMapPhys(dart2Pa,  NTASI_ISP_T6050_DART_LEN);
    s->Dapf    = AppleIspDirectMapPhys(dapfPa,   NTASI_ISP_T6050_DAPF_LEN);

    if (!s->Coproc || !s->Mbox || !s->Wdt || !s->Pmgr ||
        !s->Dart[0] || !s->Dart[1] || !s->Dart[2] || !s->Dapf) {
        AppleIspT6050UnmapResources(Device);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    s->Gpio  = s->Mbox + NTASI_ISP_T6050_GPIO_OFF;
    s->Mbox2 = s->Mbox + NTASI_ISP_T6050_MBOX2_OFF;
    s->ResourcesMapped = TRUE;
    return STATUS_SUCCESS;
}

static VOID AppleIspT6050UnmapResources(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;

    if (s->Coproc)  { MmUnmapIoSpace(s->Coproc,  NTASI_ISP_T6050_COPROC_LEN); s->Coproc = NULL; }
    if (s->Mbox)    { MmUnmapIoSpace(s->Mbox,    NTASI_ISP_T6050_MBOX_LEN);   s->Mbox = NULL; }
    s->Gpio = NULL;
    s->Mbox2 = NULL;
    if (s->Wdt)     { MmUnmapIoSpace(s->Wdt,     NTASI_ISP_T6050_WDT_LEN);    s->Wdt = NULL; }
    if (s->Pmgr)    { MmUnmapIoSpace(s->Pmgr,    NTASI_ISP_T6050_PMGR_LEN);   s->Pmgr = NULL; }
    if (s->Dart[0]) { MmUnmapIoSpace(s->Dart[0], NTASI_ISP_T6050_DART_LEN);   s->Dart[0] = NULL; }
    if (s->Dart[1]) { MmUnmapIoSpace(s->Dart[1], NTASI_ISP_T6050_DART_LEN);   s->Dart[1] = NULL; }
    if (s->Dart[2]) { MmUnmapIoSpace(s->Dart[2], NTASI_ISP_T6050_DART_LEN);   s->Dart[2] = NULL; }
    if (s->Dapf)    { MmUnmapIoSpace(s->Dapf,    NTASI_ISP_T6050_DAPF_LEN);   s->Dapf = NULL; }
    if (s->FwDataMap) {
        MmUnmapIoSpace(s->FwDataMap, s->FwDataMapSize);
        s->FwDataMap = NULL;
        s->FwDataMapSize = 0;
    }
    if (s->PristineData) {
        ExFreePoolWithTag(s->PristineData, NTASI_ISP_POOL_TAG);
        s->PristineData = NULL;
        s->PristineDataSize = 0;
    }
    s->ResourcesMapped = FALSE;
}

/* ----------------------------------------------------- WDT & ISR Helpers */

static VOID AppleIspT6050WdtKick(_Inout_ PNTASI_ISP_DEVICE Device)
{
    PUCHAR wdt = Device->Direct.Wdt;
    if (wdt == NULL)
        return;
    AppleIspWr32(wdt, T6050_WDT_CLEAR, 0u);
    AppleIspWr32(wdt, T6050_WDT_RELOAD, T6050_WDT_RELOAD_VAL);
    AppleIspWr32(wdt, T6050_WDT_KICK, 1u);
}

static BOOLEAN AppleIspT6050IsrAck(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;
    if (!s->Mbox || !s->Mbox2 || !s->PmgrSubUp)
        return FALSE;
    ULONG pending = AppleIspRd32(s->Mbox, T6050_MBOX_IRQ_INT);
    if (pending == 0u)
        return FALSE;
    AppleIspWr32(s->Mbox2, T6050_MBOX2_ACK, pending);
    KeInsertQueueDpc(&Device->Dpc, NULL, NULL);
    return TRUE;
}

/* ----------------------------------------------------- 4-Level T8110 v2 DART & DAPF */

static VOID T6050DartFlushSid0(_Inout_ APPLE_ISP_DIRECT_STATE *S)
{
    KeMemoryBarrier();
    __dsb(_ARM64_BARRIER_SY);

    for (ULONG d = 0; d < 3u; ++d) {
        PUCHAR dart = S->Dart[d];
        if (!dart)
            continue;
        if (S->DartHasCtc[d]) {
            AppleIspWr32(dart, T6050_DART_CTC_FLUSH, 1u);
            __dsb(_ARM64_BARRIER_SY);
            for (ULONG tries = 0; tries < 2000u; ++tries) {
                if ((AppleIspRd32(dart, T6050_DART_CTC_FLUSH) & 1u) == 0u)
                    break;
                KeStallExecutionProcessor(5);
            }
        }
        ULONG ver = AppleIspRd32(dart, T6050_DART_PARAMS3) & 0x0fffu;
        ULONG baseCmd = T6050_DART_TLB_CMD_SID | ((ver >= 0x202u) ? T6050_DART_TLB_CMD_V2 : 0u);
        static const ULONG flushSids[2] = { 0u, T6050_DART_SID12 };
        for (ULONG si = 0; si < 2u; ++si) {
            for (ULONG tries = 0; tries < 2000u; ++tries) {
                if ((AppleIspRd32(dart, T6050_DART_TLB_CMD) & T6050_DART_TLB_CMD_BUSY) == 0u)
                    break;
                KeStallExecutionProcessor(5);
            }
            AppleIspWr32(dart, T6050_DART_TLB_CMD, baseCmd | flushSids[si]);
            for (ULONG tries = 0; tries < 2000u; ++tries) {
                if ((AppleIspRd32(dart, T6050_DART_TLB_CMD) & T6050_DART_TLB_CMD_BUSY) == 0u)
                    break;
                KeStallExecutionProcessor(5);
            }
        }
    }
    __dsb(_ARM64_BARRIER_SY);
}

static VOID T6050DartCaptureErrors(_Inout_ APPLE_ISP_DIRECT_STATE *S)
{
    for (ULONG d = 0; d < 3u; ++d) {
        if (!S->Dart[d])
            continue;
        ULONG err = AppleIspRd32(S->Dart[d], T6050_DART_ERR_SID_BASE);
        ULONG err12 = AppleIspRd32(S->Dart[d], T6050_DART_ERR_SID_BASE + T6050_DART_SID12 * 0x40u);
        S->DartErr[d] = err ? err : err12;
        if (err != 0u) {
            ULONG lo = AppleIspRd32(S->Dart[d], T6050_DART_ERR_SID_BASE + 8u);
            ULONG hi = AppleIspRd32(S->Dart[d], T6050_DART_ERR_SID_BASE + 12u);
            AppleIspDirectLogStr(S, "DART"); AppleIspDirectLogHex(S, d);
            AppleIspDirectLogStr(S, " ERR=0x"); AppleIspDirectLogHex(S, err);
            AppleIspDirectLogStr(S, " @0x"); AppleIspDirectLogHex(S, ((ULONGLONG)hi << 32) | lo);
            AppleIspDirectLogStr(S, "\n");
            NTASI_ISP_ERR("T6050 DART%lu FAULT sid0 status=0x%08lx addr=0x%08lx%08lx",
                          d, err, hi, lo);
        }
        if (err12 != 0u) {
            ULONG off12 = T6050_DART_ERR_SID_BASE + T6050_DART_SID12 * 0x40u;
            ULONG lo = AppleIspRd32(S->Dart[d], off12 + 8u);
            ULONG hi = AppleIspRd32(S->Dart[d], off12 + 12u);
            AppleIspDirectLogStr(S, "DART"); AppleIspDirectLogHex(S, d);
            AppleIspDirectLogStr(S, " S12_ERR=0x"); AppleIspDirectLogHex(S, err12);
            AppleIspDirectLogStr(S, " @0x"); AppleIspDirectLogHex(S, ((ULONGLONG)hi << 32) | lo);
            AppleIspDirectLogStr(S, "\n");
            NTASI_ISP_ERR("T6050 DART%lu FAULT sid12 status=0x%08lx addr=0x%08lx%08lx",
                          d, err12, hi, lo);
        }
    }
}

static NTSTATUS T6050DartGetL1(_Inout_ APPLE_ISP_DIRECT_STATE *S,
                               _In_ ULONG L0Idx,
                               _In_ BOOLEAN Create,
                               _Out_ volatile ULONGLONG **OutL1)
{
    *OutL1 = NULL;
    if (L0Idx >= 2048u)
        return STATUS_INVALID_PARAMETER;

    for (ULONG i = 0; i < S->L1Count; ++i) {
        if (S->L1List[i].L0Index == L0Idx) {
            *OutL1 = S->L1List[i].Table;
            return STATUS_SUCCESS;
        }
    }
    if (!Create)
        return STATUS_NOT_FOUND;
    if (S->L1Count >= NTASI_ISP_DIRECT_L1_MAX)
        return STATUS_INSUFFICIENT_RESOURCES;

    PVOID alloc = NULL;
    volatile ULONGLONG *tbl = NULL;
    ULONGLONG phys = 0;
    NTSTATUS st = AppleIspDirectDartAllocTable(&alloc, &tbl, &phys);
    if (!NT_SUCCESS(st))
        return st;

    uint64_t desc = 0;
    if (!ntasi_isp_dart_table_descriptor_encode(phys, &desc)) {
        MmFreeContiguousMemorySpecifyCache(alloc, NTASI_ISP_DART_PAGE_SIZE, MmNonCached);
        return STATUS_INVALID_ADDRESS;
    }

    S->L1List[S->L1Count].Allocation = alloc;
    S->L1List[S->L1Count].Table = tbl;
    S->L1List[S->L1Count].L0Index = L0Idx;
    S->L1Count++;

    KeMemoryBarrier();
    S->L0[L0Idx] = desc;
    KeMemoryBarrier();
    *OutL1 = tbl;
    return STATUS_SUCCESS;
}

static NTSTATUS T6050DartGetL2(_Inout_ APPLE_ISP_DIRECT_STATE *S,
                               _In_ ULONG L0Idx,
                               _In_ ULONG L1Idx,
                               _In_ BOOLEAN Create,
                               _Out_ volatile ULONGLONG **OutL2)
{
    *OutL2 = NULL;
    if (L0Idx >= 2048u || L1Idx >= 2048u)
        return STATUS_INVALID_PARAMETER;

    for (ULONG i = 0; i < S->L2Count; ++i) {
        if (S->L2[i].L0Index == L0Idx && S->L2[i].L1Index == L1Idx) {
            *OutL2 = S->L2[i].Table;
            return STATUS_SUCCESS;
        }
    }
    if (!Create)
        return STATUS_NOT_FOUND;
    if (S->L2Count >= NTASI_ISP_DIRECT_L2_MAX)
        return STATUS_INSUFFICIENT_RESOURCES;

    volatile ULONGLONG *l1 = NULL;
    NTSTATUS st = T6050DartGetL1(S, L0Idx, TRUE, &l1);
    if (!NT_SUCCESS(st))
        return st;

    PVOID alloc = NULL;
    volatile ULONGLONG *tbl = NULL;
    ULONGLONG phys = 0;
    st = AppleIspDirectDartAllocTable(&alloc, &tbl, &phys);
    if (!NT_SUCCESS(st))
        return st;

    uint64_t desc = 0;
    if (!ntasi_isp_dart_table_descriptor_encode(phys, &desc)) {
        MmFreeContiguousMemorySpecifyCache(alloc, NTASI_ISP_DART_PAGE_SIZE, MmNonCached);
        return STATUS_INVALID_ADDRESS;
    }

    S->L2[S->L2Count].Allocation = alloc;
    S->L2[S->L2Count].Table = tbl;
    S->L2[S->L2Count].L0Index = L0Idx;
    S->L2[S->L2Count].L1Index = L1Idx;
    S->L2Count++;

    KeMemoryBarrier();
    l1[L1Idx] = desc;
    KeMemoryBarrier();
    *OutL2 = tbl;
    return STATUS_SUCCESS;
}

static NTSTATUS T6050DartMapRange(_Inout_ APPLE_ISP_DIRECT_STATE *S,
                                  _In_ ULONGLONG Iova,
                                  _In_ ULONGLONG Phys,
                                  _In_ ULONGLONG Size,
                                  _In_ uint64_t ExtraFlags)
{
    Iova = T6050FwIova(Iova);
    if ((Iova & (NTASI_ISP_DART_PAGE_SIZE - 1ULL)) != 0ULL ||
        (Phys & (NTASI_ISP_DART_PAGE_SIZE - 1ULL)) != 0ULL ||
        (Size & (NTASI_ISP_DART_PAGE_SIZE - 1ULL)) != 0ULL)
        return STATUS_INVALID_PARAMETER;

    ULONGLONG pages = Size >> 14;
    for (ULONGLONG i = 0; i < pages; ++i) {
        ULONGLONG curIova = Iova + (i << 14);
        ULONGLONG curPhys = Phys + (i << 14);
        ULONG l0Idx = (ULONG)((curIova >> 36) & 0x7ffu);
        ULONG l1Idx = (ULONG)((curIova >> 25) & 0x7ffu);
        ULONG l2Idx = (ULONG)((curIova >> 14) & 0x7ffu);
        volatile ULONGLONG *l2 = NULL;

        NTSTATUS st = T6050DartGetL2(S, l0Idx, l1Idx, TRUE, &l2);
        if (!NT_SUCCESS(st))
            return st;

        uint64_t pte = 0;
        if (ntasi_dart_pte_encode(&ntasi_dart_params_t8110, curPhys, ExtraFlags, &pte) !=
            NTASI_DART_OK)
            return STATUS_INVALID_ADDRESS;
        l2[l2Idx] = pte;
    }

    if (S->DartActive)
        T6050DartFlushSid0(S);
    return STATUS_SUCCESS;
}

static VOID T6050DartUnmapRange(_Inout_ APPLE_ISP_DIRECT_STATE *S,
                                _In_ ULONGLONG Iova,
                                _In_ ULONGLONG Size)
{
    if (!S->L0 || Size == 0ULL)
        return;
    Iova = T6050FwIova(Iova);
    ULONGLONG pages = Size >> 14;
    for (ULONGLONG i = 0; i < pages; ++i) {
        ULONGLONG curIova = Iova + (i << 14);
        ULONG l0Idx = (ULONG)((curIova >> 36) & 0x7ffu);
        ULONG l1Idx = (ULONG)((curIova >> 25) & 0x7ffu);
        ULONG l2Idx = (ULONG)((curIova >> 14) & 0x7ffu);
        volatile ULONGLONG *l2 = NULL;
        if (NT_SUCCESS(T6050DartGetL2(S, l0Idx, l1Idx, FALSE, &l2)))
            l2[l2Idx] = 0ULL;
    }
    if (S->DartActive)
        T6050DartFlushSid0(S);
}

static VOID T6050ProgramDapf(_Inout_ APPLE_ISP_DIRECT_STATE *S)
{
    if (!S->Dapf)
        return;

    if (S->Adt.IspDapfCount > 0u) {
        for (ULONG i = 0; i < S->Adt.IspDapfCount && i < 16u; ++i) {
            ULONG off = i * T6050_DAPF_STRIDE;
            ULONG r0  = S->Adt.IspDapf[i].R0 ? S->Adt.IspDapf[i].R0 : T6050_DAPF_CTRL0_ISP;
            ULONG r4  = S->Adt.IspDapf[i].R4;
            ULONG r20 = S->Adt.IspDapf[i].R20 ? S->Adt.IspDapf[i].R20 : T6050_DAPF_CTRL2_DEFAULT;
            AppleIspWr32(S->Dapf, off + T6050_DAPF_CTRL0, r0);
            AppleIspWr32(S->Dapf, off + T6050_DAPF_CTRL1, r4);
            AppleIspWr64(S->Dapf, off + T6050_DAPF_START, S->Adt.IspDapf[i].Start);
            AppleIspWr64(S->Dapf, off + T6050_DAPF_END,   S->Adt.IspDapf[i].End);
            AppleIspWr32(S->Dapf, off + T6050_DAPF_CTRL2, r20);
        }
    } else {
        for (ULONG i = 0; i < RTL_NUMBER_OF(g_T6050DefaultDapf); ++i) {
            ULONG off = i * T6050_DAPF_STRIDE;
            AppleIspWr32(S->Dapf, off + T6050_DAPF_CTRL0, T6050_DAPF_CTRL0_ISP);
            AppleIspWr32(S->Dapf, off + T6050_DAPF_CTRL1, 0u);
            AppleIspWr64(S->Dapf, off + T6050_DAPF_START, g_T6050DefaultDapf[i].Start);
            AppleIspWr64(S->Dapf, off + T6050_DAPF_END,   g_T6050DefaultDapf[i].End);
            AppleIspWr32(S->Dapf, off + T6050_DAPF_CTRL2, T6050_DAPF_CTRL2_DEFAULT);
        }
    }
    __dsb(_ARM64_BARRIER_SY);
}

static NTSTATUS T6050DartInitAndMap(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;
    NTSTATUS st;

    if (!s->L0) {
        st = AppleIspDirectDartAllocTable(&s->L0Alloc, &s->L0, &s->L0Phys);
        if (!NT_SUCCESS(st))
            return st;
    }

    /* Restore pristine __DATA before mapping & booting */
    if (s->FwDataMap && s->PristineData) {
        RtlCopyMemory(s->FwDataMap, s->PristineData, s->PristineDataSize);
        __dsb(_ARM64_BARRIER_SY);
    }

    ULONGLONG textIova = s->Adt.IspText.Remap
                             ? s->Adt.IspText.Remap
                             : (NTASI_ISP_T6050_IOVA_BASE + s->Adt.IspText.Iova);
    ULONGLONG dataIova = s->Adt.IspData.Remap
                             ? s->Adt.IspData.Remap
                             : (NTASI_ISP_T6050_IOVA_BASE + s->Adt.IspData.Iova);

    st = T6050DartMapRange(s, textIova, s->Adt.IspText.Phys,
                           AppleIspAlignUp(s->Adt.IspText.Size, NTASI_ISP_DART_PAGE_SIZE),
                           0ULL);
    if (!NT_SUCCESS(st))
        return st;

    st = T6050DartMapRange(s, dataIova, s->Adt.IspData.Phys,
                           AppleIspAlignUp(s->Adt.IspData.Size, NTASI_ISP_DART_PAGE_SIZE),
                           0ULL);
    if (!NT_SUCCESS(st))
        return st;

    /* Allocate & map isp-heap tail [dataTop, 0x100_0200_0000) */
    ULONGLONG dataTop = AppleIspAlignUp(dataIova + s->Adt.IspData.Size,
                                        NTASI_ISP_DART_PAGE_SIZE);
    ULONGLONG heapTopIova = NTASI_ISP_T6050_IOVA_BASE + NTASI_ISP_T6050_HEAP_TOP;
    if (dataTop < heapTopIova) {
        ULONGLONG tailSize = heapTopIova - dataTop;
        if (s->MainTailChunks.Count == 0u) {
            st = AppleIspDirectAllocChunkedAtIova(Device, dataTop, tailSize, &s->MainTailChunks);
            if (!NT_SUCCESS(st))
                return st;
            s->MainTailIova = dataTop;
            s->MainTailSize = tailSize;
        }
    }

    /* Map all 11 fw_mmio windows 1:1 CACHEABLE (NO_CACHE=0 avoids PMP SError!) */
    for (ULONG i = 0; i < RTL_NUMBER_OF(g_T6050FwMmio); ++i) {
        st = T6050DartMapRange(s, g_T6050FwMmio[i].Base, g_T6050FwMmio[i].Base,
                               g_T6050FwMmio[i].Size, 0ULL);
        if (!NT_SUCCESS(st))
            return st;
    }

    /* Program all three dart-isp instances (4-level SID 0 + remaps {1,6,7,10,11} -> 0) */
    ULONG ttbrVal = (ULONG)(((s->L0Phys >> 14) << 2) | T6050_DART_TTBR_VALID);
    for (ULONG d = 0; d < 3u; ++d) {
        PUCHAR dart = s->Dart[d];
        ULONG p2 = AppleIspRd32(dart, T6050_DART_PARAMS2);
        ULONG p3 = AppleIspRd32(dart, T6050_DART_PARAMS3);
        s->DartHasCtc[d] = (p2 & T6050_DART_PARAMS2_CTC) != 0u;
        if (d == 0u) {
            AppleIspDirectLogStr(s, "DART0 p2=0x"); AppleIspDirectLogHex(s, p2);
            AppleIspDirectLogStr(s, " p3=0x"); AppleIspDirectLogHex(s, p3);
            AppleIspDirectLogStr(s, " l0=0x"); AppleIspDirectLogHex(s, s->L0Phys);
            AppleIspDirectLogStr(s, "\n");
        }

        AppleIspWr32(dart, T6050_DART_TCR_BASE + 0u, 0u);
        AppleIspWr32(dart, T6050_DART_TTBR_BASE + 0u, 0u);
        AppleIspWr32(dart, T6050_DART_TCR_BASE + T6050_DART_SID12 * 4u, 0u);
        AppleIspWr32(dart, T6050_DART_TTBR_BASE + T6050_DART_SID12 * 4u, 0u);

        for (ULONG r = 0; r < RTL_NUMBER_OF(g_T6050RemapSids); ++r) {
            ULONG sid = g_T6050RemapSids[r];
            AppleIspWr32(dart, T6050_DART_TTBR_BASE + sid * 4u, 0u);
            AppleIspWr32(dart, T6050_DART_TCR_BASE + sid * 4u, T6050_DART_TCR_REMAP_EN);
        }

        AppleIspWr32(dart, T6050_DART_TTBR_BASE + 0u, ttbrVal);
        AppleIspWr32(dart, T6050_DART_TCR_BASE + 0u,
                     T6050_DART_TCR_FOUR_LEVEL | T6050_DART_TCR_TRANSLATE);
        AppleIspWr32(dart, T6050_DART_TTBR_BASE + T6050_DART_SID12 * 4u, ttbrVal);
        AppleIspWr32(dart, T6050_DART_TCR_BASE + T6050_DART_SID12 * 4u,
                     T6050_DART_TCR_FOUR_LEVEL | T6050_DART_TCR_TRANSLATE);

        /* RMW ENABLE_STREAMS so exclave SIDs 4/5/8/9 and bypass SID 15 stay intact */
        ULONG en = AppleIspRd32(dart, T6050_DART_ENABLE_STREAMS);
        AppleIspWr32(dart, T6050_DART_ENABLE_STREAMS, en | T6050_DART_HOST_SID_MASK);
    }

    s->DartActive = TRUE;
    T6050DartFlushSid0(s);
    T6050ProgramDapf(s);

    AppleIspAdvancePhase(Device, NtasiIspPhaseDartAdopted);
    AppleIspAdvancePhase(Device, NtasiIspPhaseFirmwareMappingVerified);
    return STATUS_SUCCESS;
}

static VOID T6050DartDeactivateAndFree(_Inout_ APPLE_ISP_DIRECT_STATE *S)
{
    if (S->DartActive && S->PmgrSysUp) {
        for (ULONG d = 0; d < 3u; ++d) {
            PUCHAR dart = S->Dart[d];
            if (!dart)
                continue;
            AppleIspWr32(dart, T6050_DART_DISABLE_STREAMS, T6050_DART_HOST_SID_MASK);
            AppleIspWr32(dart, T6050_DART_TCR_BASE, 0u);
            AppleIspWr32(dart, T6050_DART_TTBR_BASE, 0u);
            AppleIspWr32(dart, T6050_DART_TCR_BASE + T6050_DART_SID12 * 4u, 0u);
            AppleIspWr32(dart, T6050_DART_TTBR_BASE + T6050_DART_SID12 * 4u, 0u);
            for (ULONG r = 0; r < RTL_NUMBER_OF(g_T6050RemapSids); ++r) {
                ULONG sid = g_T6050RemapSids[r];
                AppleIspWr32(dart, T6050_DART_TCR_BASE + sid * 4u, 0u);
            }
        }
        T6050DartFlushSid0(S);
        S->DartActive = FALSE;
    }

    if (S->MainTailChunks.Count > 0u) {
        AppleIspDirectFreeChunkList(&S->MainTailChunks);
        S->MainTailIova = 0;
        S->MainTailSize = 0;
    }

    for (ULONG i = 0; i < S->L2Count; ++i) {
        if (S->L2[i].Allocation) {
            MmFreeContiguousMemorySpecifyCache(S->L2[i].Allocation,
                                               NTASI_ISP_DART_PAGE_SIZE,
                                               MmNonCached);
        }
    }
    RtlZeroMemory(S->L2, sizeof(S->L2));
    S->L2Count = 0;

    for (ULONG i = 0; i < S->L1Count; ++i) {
        if (S->L1List[i].Allocation) {
            MmFreeContiguousMemorySpecifyCache(S->L1List[i].Allocation,
                                               NTASI_ISP_DART_PAGE_SIZE,
                                               MmNonCached);
        }
    }
    RtlZeroMemory(S->L1List, sizeof(S->L1List));
    S->L1Count = 0;

    if (S->L0Alloc) {
        MmFreeContiguousMemorySpecifyCache(S->L0Alloc, NTASI_ISP_DART_PAGE_SIZE, MmNonCached);
        S->L0Alloc = NULL;
        S->L0 = NULL;
        S->L0Phys = 0;
    }
}

/* ----------------------------------------------------- 3-Stage Boot Handshake */

static NTSTATUS T6050ResetAndStage1(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;
    NTSTATUS st;

    /* 1. Raise ISP_SYS and ISPSENS0 first (DART lives inside ISP_SYS) */
    st = AppleIspDirectPmgrSet("T6050", s->Pmgr, T6050_PS_ISP_SYS, NTASI_ISP_PMGR_PS_ACTIVE);
    if (!NT_SUCCESS(st))
        return st;
    s->PmgrSysUp = TRUE;

    st = AppleIspDirectPmgrSet("T6050", s->Pmgr, T6050_PS_ISPSENS0, NTASI_ISP_PMGR_PS_ACTIVE);
    if (!NT_SUCCESS(st))
        return st;
    s->PmgrSensUp = TRUE;

    /* 2. Init 4-level DART + map firmware/heap/11 cacheable fw_mmio + DAPF */
    st = T6050DartInitAndMap(Device);
    if (!NT_SUCCESS(st))
        return st;

    /* 3. Raise remaining 6 T6050 ISP sub-domains (skips ANE at 0x3C0..0x3D3) */
    st = AppleIspDirectSubDomainsUp(Device, "T6050", s->Pmgr, g_T6050SubDomains,
                                    RTL_NUMBER_OF(g_T6050SubDomains));
    if (!NT_SUCCESS(st))
        return st;
    AppleIspAdvancePhase(Device, NtasiIspPhasePowerDomainsUp);

    /* Re-apply DAPF after power-up */
    T6050ProgramDapf(s);

    /* 4. ISP17c (T6050) coprocessor check — started directly as left by iBoot
     * without the legacy EDPRCR/FABRIC/IRQ_MASK reset sequence. */
    {
        ULONG ctrl = AppleIspRd32(s->Coproc, T6050_COPROC_CONTROL);
        ULONGLONG rvbar = AppleIspRd64(s->Coproc, T6050_COPROC_RVBAR);
        ULONGLONG expect = (s->Adt.IspText.Remap ? s->Adt.IspText.Remap : NTASI_ISP_T6050_IOVA_BASE) | 1ULL;
        AppleIspDirectLogStr(s, "T6050_CHK ctrl=0x"); AppleIspDirectLogHex(s, ctrl);
        AppleIspDirectLogStr(s, " rvbar=0x"); AppleIspDirectLogHex(s, rvbar);
        AppleIspDirectLogStr(s, "\n");
        if (s->SavedRvbar == 0ULL) {
            s->SavedRvbar = rvbar & ~1ULL;
            if (s->SavedRvbar == 0ULL)
                s->SavedRvbar = expect & ~1ULL;
        }
        if ((rvbar & 1ULL) == 0ULL && s->SavedRvbar != 0ULL) {
            AppleIspWr64(s->Coproc, T6050_COPROC_RVBAR, s->SavedRvbar | 1ULL);
        }
    }
    AppleIspAdvancePhase(Device, NtasiIspPhaseCoprocReset);

    /* 5. Scratch handshake (boot_mode = 1 in GPIO[6], mbox[0x08] = 0, CONTROL = 0 -> 0x10) */
    for (ULONG i = 0; i < 8u; ++i)
        AppleIspWr32(s->Gpio, i * 4u, (i == 6u) ? 1u : 0u);
    AppleIspWr32(s->Mbox, T6050_MBOX_IRQ_ENABLE, 0u);

    AppleIspWr32(s->Coproc, T6050_COPROC_CONTROL, 0u);
    __dsb(_ARM64_BARRIER_SY);
    AppleIspWr32(s->Coproc, T6050_COPROC_CONTROL, T6050_COPROC_START);
    s->CoprocStarted = TRUE;

    st = AppleIspDirectPollGpio("T6050", s->Gpio, 7u, NTASI_ISP_FW_MAGIC_ALIVE, 1000u);
    if (!NT_SUCCESS(st)) {
        T6050DartCaptureErrors(s);
        return st;
    }

    Device->Telemetry.Stage1Magic = NTASI_ISP_FW_MAGIC_ALIVE;
    AppleIspAdvancePhase(Device, NtasiIspPhaseFirmwareAlive);
    return STATUS_SUCCESS;
}

static NTSTATUS T6050Stage2(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;
    NTSTATUS st;

    ULONG numChans   = AppleIspRd32(s->Gpio, 0u * 4u);
    ULONG argsOffset = AppleIspRd32(s->Gpio, 1u * 4u);
    ULONG descFlags  = AppleIspRd32(s->Gpio, 2u * 4u);
    ULONG extraSize  = AppleIspRd32(s->Gpio, 3u * 4u);

    Device->Telemetry.ChannelCount = numChans;
    Device->Telemetry.ChannelCountExpected = (numChans == 7u) ? 1u : 0u;
    Device->Telemetry.ExtraHeapSize = extraSize;

    if (numChans == 0u || numChans > NTASI_ISP_IPC_MAX_CHANNELS ||
        (descFlags & 2u) == 0u || extraSize == 0u || extraSize > (512u * 1024u * 1024u)) {
        NTASI_ISP_ERR("T6050 Stage2 invalid: chans=%lu argsOff=0x%lx flags=0x%lx extra=0x%lx",
                      numChans, argsOffset, descFlags, extraSize);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    st = AppleIspDirectSurfaceCreate(Device, NTASI_ISP_FIRMWARE_IPC_SIZE, &Device->IpcSurface);
    if (!NT_SUCCESS(st))
        return st;
    st = AppleIspDirectSurfaceCreate(Device, NTASI_ISP_FIRMWARE_DATA_SIZE, &Device->DataSurface);
    if (!NT_SUCCESS(st))
        return st;
    st = AppleIspDirectSurfaceCreateChunked(Device, extraSize, &Device->ExtraSurface, &s->ExtraChunks);
    if (!NT_SUCCESS(st))
        return st;

    AppleIspAdvancePhase(Device, NtasiIspPhaseSurfacesMapped);

    ULONGLONG argsOffInSurf = (ULONGLONG)argsOffset + 0x40ULL;
    ULONGLONG cmdOffInSurf  = argsOffInSurf + H17_BOOTARGS_SIZE + 0x40ULL;
    if (cmdOffInSurf + 0xb00ULL > Device->IpcSurface.Size) {
        NTASI_ISP_ERR("T6050 Stage2 argsOffset=0x%lx does not fit IPC surface", argsOffset);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    Device->Layout.args_offset_in_surface = argsOffInSurf;
    Device->Layout.args_iova = Device->IpcSurface.Iova + argsOffInSurf;
    Device->Layout.cmd_offset_in_surface = cmdOffInSurf;
    Device->Layout.cmd_iova = Device->IpcSurface.Iova + cmdOffInSurf;
    Device->Layout.cmd_space = Device->IpcSurface.Size - cmdOffInSurf;
    Device->CommandIova = Device->Layout.cmd_iova;
    Device->CommandBlock = (PUCHAR)Device->IpcSurface.Virtual + cmdOffInSurf;

    /* Populate struct isp_firmware_bootargs_h16 (0x290 bytes) */
    PUCHAR ba = (PUCHAR)Device->IpcSurface.Virtual + argsOffInSurf;
    RtlZeroMemory(ba, H17_BOOTARGS_SIZE);
    AppleIspPut64(ba + 0x08u, Device->IpcSurface.Iova);
    AppleIspPut64(ba + 0x10u, NTASI_ISP_T6050_HEAP_TOP & 0xffffffffULL);
    AppleIspPut64(ba + 0x18u, NTASI_ISP_T6050_SHARED_SIZE);
    AppleIspPut64(ba + 0x20u, Device->ExtraSurface.Iova);
    AppleIspPut64(ba + 0x28u, Device->ExtraSurface.Size);
    AppleIspPut32(ba + 0x30u, s->Adt.IspPlatformId);
    AppleIspPut64(ba + 0x50u, (ULONGLONG)argsOffset + 1ULL);
    AppleIspPut32(ba + 0x68u, 0x40u);
    AppleIspPut64(ba + 0x70u + 0x60u, NTASI_ISP_T6050_CAM_SCHEME); /* cam_connections_scheme */
    ba[0x70u + 0xb0u] = 1u; /* no_optical_card_id */
    __dsb(_ARM64_BARRIER_SY);

    AppleIspWr32(s->Gpio, 0u * 4u, (ULONG)(Device->Layout.args_iova & 0xffffffffULL));
    AppleIspWr32(s->Gpio, 1u * 4u, (ULONG)(Device->Layout.args_iova >> 32));
    __dsb(_ARM64_BARRIER_SY);
    AppleIspWr32(s->Gpio, 7u * 4u, NTASI_ISP_FW_MAGIC_REQUEST);

    st = AppleIspDirectPollGpio("T6050", s->Gpio, 7u, NTASI_ISP_FW_MAGIC_ALIVE, 1000u);
    if (!NT_SUCCESS(st)) {
        T6050DartCaptureErrors(s);
        return st;
    }

    AppleIspAdvancePhase(Device, NtasiIspPhaseStage2Complete);
    return STATUS_SUCCESS;
}

static NTSTATUS T6050Stage3(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;

    ULONGLONG rawTable = (ULONGLONG)AppleIspRd32(s->Gpio, 0u * 4u) |
                         ((ULONGLONG)AppleIspRd32(s->Gpio, 1u * 4u) << 32);
    ULONGLONG tableIova = T6050FwIova(rawTable);
    if (tableIova < NTASI_ISP_T6050_IOVA_BASE &&
        (tableIova + NTASI_ISP_T6050_IOVA_BASE) >= Device->IpcSurface.Iova &&
        (tableIova + NTASI_ISP_T6050_IOVA_BASE) < Device->IpcSurface.Iova + Device->IpcSurface.Size) {
        tableIova += NTASI_ISP_T6050_IOVA_BASE;
    }
    ULONGLONG tableSize = (ULONGLONG)Device->Telemetry.ChannelCount * NTASI_ISP_CHAN_DESC_SIZE;

    if (tableIova < Device->IpcSurface.Iova ||
        tableIova - Device->IpcSurface.Iova + tableSize > Device->IpcSurface.Size) {
        NTASI_ISP_ERR("T6050 Stage3 channel table raw=0x%I64x masked=0x%I64x outside IPC 0x%I64x",
                      rawTable, tableIova, Device->IpcSurface.Iova);
        AppleIspDirectLogStr(s, "STG3_BAD_TBL raw=0x"); AppleIspDirectLogHex(s, rawTable);
        AppleIspDirectLogStr(s, " ipc=0x"); AppleIspDirectLogHex(s, Device->IpcSurface.Iova);
        AppleIspDirectLogStr(s, "\n");
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    ULONGLONG tableOff = tableIova - Device->IpcSurface.Iova;
    UCHAR localTable[NTASI_ISP_IPC_MAX_CHANNELS * NTASI_ISP_CHAN_DESC_SIZE];
    if (tableSize > sizeof(localTable))
        return STATUS_DEVICE_PROTOCOL_ERROR;
    RtlCopyMemory(localTable, (PUCHAR)Device->IpcSurface.Virtual + tableOff, (SIZE_T)tableSize);

    for (ULONG i = 0; i < Device->Telemetry.ChannelCount; ++i) {
        PUCHAR desc = localTable + i * NTASI_ISP_CHAN_DESC_SIZE;
        ULONGLONG ciova = (ULONGLONG)desc[0x50] | ((ULONGLONG)desc[0x51] << 8) |
                          ((ULONGLONG)desc[0x52] << 16) | ((ULONGLONG)desc[0x53] << 24) |
                          ((ULONGLONG)desc[0x54] << 32) | ((ULONGLONG)desc[0x55] << 40) |
                          ((ULONGLONG)desc[0x56] << 48) | ((ULONGLONG)desc[0x57] << 56);
        ULONGLONG norm = T6050FwIova(ciova);
        if (norm < NTASI_ISP_T6050_IOVA_BASE &&
            (norm + NTASI_ISP_T6050_IOVA_BASE) >= Device->IpcSurface.Iova &&
            (norm + NTASI_ISP_T6050_IOVA_BASE) < Device->IpcSurface.Iova + Device->IpcSurface.Size) {
            norm += NTASI_ISP_T6050_IOVA_BASE;
        }
        AppleIspPut64(desc + 0x50u, norm);
    }

    int parsed = ntasi_isp_channel_table_parse(
        localTable, (size_t)tableSize,
        Device->Telemetry.ChannelCount,
        Device->IpcSurface.Iova, Device->IpcSurface.Size,
        &Device->Channels);
    if (parsed != NTASI_ISP_IPC_OK) {
        NTASI_ISP_ERR("T6050 Stage3 channel table parse failed (%d)", parsed);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }

    for (ULONG i = 0; i < Device->Channels.count; ++i) {
        const struct ntasi_isp_channel *ch = &Device->Channels.channels[i];
        AppleIspDirectLogStr(s, "CH "); AppleIspDirectLogStr(s, ch->name);
        AppleIspDirectLogStr(s, " t="); AppleIspDirectLogHex(s, ch->type);
        AppleIspDirectLogStr(s, " s="); AppleIspDirectLogHex(s, ch->src);
        AppleIspDirectLogStr(s, " n="); AppleIspDirectLogHex(s, ch->num);
        AppleIspDirectLogStr(s, " iova=0x"); AppleIspDirectLogHex(s, ch->iova);
        AppleIspDirectLogStr(s, "\n");
    }

    for (ULONG i = 0; i < Device->Channels.count; ++i) {
        struct ntasi_isp_channel *ch = &Device->Channels.channels[i];
        if (ch->type != NTASI_ISP_IPC_CHAN_TYPE_COMMAND)
            continue;
        for (ULONG j = 0; j < ch->num; ++j) {
            PUCHAR slot = AppleIspDirectRingSlot(Device, ch, j);
            RtlZeroMemory(slot, NTASI_ISP_IPC_MESSAGE_SIZE);
            ntasi_isp_message_encode_arg0(slot, NTASI_ISP_IPC_FLAG_ACK);
        }
    }
    __dsb(_ARM64_BARRIER_SY);

    AppleIspWr32(s->Gpio, 3u * 4u, NTASI_ISP_FW_MAGIC_ALIVE);
    NTSTATUS st = AppleIspDirectPollGpio("T6050", s->Gpio, 3u, 0u, 2000u);
    if (!NT_SUCCESS(st)) {
        T6050DartCaptureErrors(s);
        AppleIspDirectLogAppend(s, "STAGE3_TIMEOUT\n", 15u);
        return st;
    }

    AppleIspWr32(s->Mbox, T6050_MBOX_IRQ_ENABLE,  0xfu);
    AppleIspWr32(s->Mbox, T6050_MBOX_IRQ_ENABLE1, T6050_MBOX_IRQ_ENABLE1_VAL);
    AppleIspWr32(s->Mbox, T6050_MBOX_IRQ_ENABLE2, T6050_MBOX_IRQ_ENABLE2_VAL);

    AppleIspAdvancePhase(Device, NtasiIspPhaseChannelsResolved);
    return STATUS_SUCCESS;
}

/* ----------------------------------------------------- H17 CISP Startup & Sensor ID */

static NTSTATUS T6050StartAndIdentify(_Inout_ PNTASI_ISP_DEVICE Device)
{
    PUCHAR blk = Device->CommandBlock;
    size_t spc = (size_t)Device->Layout.cmd_space;
    NTSTATUS st;
    size_t len;

    /* 1. PRINT_ENABLE(1) */
    len = ntasi_isp_cmd_print_enable(blk, spc, 1u);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, (ULONG)len);
    if (!NT_SUCCESS(st))
        return st;

    /* 2. SET_DSID_CLR_MULTI_BC (0x3206): 8-AMCC T6050 form (0x50 B), with 4/1 fallback.
     * Note: T6050 ISP17c does not take PMP_CTRL_SET (firmware manages PMP/BW directly). */
    RtlZeroMemory(blk, 0x50u);
    AppleIspPut64(blk + 0x00u, ntasi_isp_cisp_opcode(H17_CMD_SET_DSID_MULTI_BC));
    blk[0x08u] = 8u;
    AppleIspPut32(blk + 0x0cu, T6050_DSID_CLR_RANGE);
    for (ULONG i = 0; i < 8u; ++i)
        AppleIspPut64(blk + 0x10u + i * 8u, g_T6050DsidClrBases[i]);
    st = AppleIspDirectCommandSend(Device, 0x50u, 0u);
    if (!NT_SUCCESS(st)) {
        RtlZeroMemory(blk, 0x30u);
        AppleIspPut64(blk + 0x00u, ntasi_isp_cisp_opcode(H17_CMD_SET_DSID_MULTI_BC));
        blk[0x08u] = 4u;
        AppleIspPut32(blk + 0x0cu, T6050_DSID_CLR_RANGE);
        for (ULONG i = 0; i < 4u; ++i)
            AppleIspPut64(blk + 0x10u + i * 8u, g_T6050DsidClrBases[i]);
        st = AppleIspDirectCommandSend(Device, 0x30u, 0u);
        if (!NT_SUCCESS(st))
            return st;
    }

    /* 3. START(0) */
    len = ntasi_isp_cmd_start(blk, spc, 0u);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    AppleIspAdvancePhase(Device, NtasiIspPhaseCommandChannelLive);

    /* 4b. Attach ANE peer endpoint (MLVNR) if available. */
    AppleIspAneAttach(Device);

    /* 5. CONFIG_GET */
    len = ntasi_isp_cmd_config_get(blk, spc);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, (ULONG)len);
    if (!NT_SUCCESS(st))
        return st;
    struct ntasi_isp_config_get_result cfg;
    if (ntasi_isp_cmd_config_get_decode(blk, spc, &cfg)) {
        Device->Telemetry.TimestampFrequency = cfg.timestamp_freq;
    }

    /* 6. CH_INFO_GET (H17 0x190-byte form) */
    RtlZeroMemory(blk, H17_CH_INFO_SIZE);
    AppleIspPut64(blk + 0x00u, ntasi_isp_cisp_opcode(NTASI_ISP_CMD_CH_INFO_GET));
    AppleIspPut32(blk + 0x08u, 0u);
    st = AppleIspDirectCommandSend(Device, H17_CH_INFO_SIZE, H17_CH_INFO_SIZE);
    if (!NT_SUCCESS(st))
        return st;

    struct ntasi_isp_ch_info_result info;
    if (!ntasi_isp_cmd_ch_info_decode(blk, NTASI_ISP_CMD_SIZE_CH_INFO, &info))
        return STATUS_DEVICE_PROTOCOL_ERROR;

    Device->Telemetry.SensorVersion = info.version;
    Device->Telemetry.PresetCount = info.num_presets;

    Device->Direct.MlvnrInputW = 0u;
    Device->Direct.MlvnrInputH = 0u;
    if (info.num_presets > NTASI_ISP_T6050_MLVNR_CONFIG_INDEX) {
        len = ntasi_isp_cmd_ch_camera_config_get_h17(
            blk, spc, 0u, NTASI_ISP_T6050_MLVNR_CONFIG_INDEX);
        if (len != 0u &&
            NT_SUCCESS(AppleIspDirectCommandSend(Device, (ULONG)len, (ULONG)len))) {
            struct ntasi_isp_camera_config_result mlCfg;
            if (ntasi_isp_cmd_ch_camera_config_decode_h17(
                    blk, len, 0u, NTASI_ISP_T6050_MLVNR_CONFIG_INDEX, &mlCfg)) {
                Device->Direct.MlvnrInputW = mlCfg.out_width;
                Device->Direct.MlvnrInputH = mlCfg.out_height;
            }
        }
    }

    NTASI_ISP_INFO("T6050 sensor version=0x%04lx presets=%lu sn='%s'",
                   info.version, info.num_presets, info.module_sn);

    AppleIspAdvancePhase(Device, NtasiIspPhaseSensorIdentified);
    return STATUS_SUCCESS;
}

static NTSTATUS AppleIspT6050Bring(_Inout_ PNTASI_ISP_DEVICE Device)
{
    NTSTATUS st;

    st = AppleIspDirectLoadAdtAndSnapshot(Device);
    if (!NT_SUCCESS(st))
        goto fail;

    if (ntasi_isp_iova_init(&Device->Iova,
                            NTASI_ISP_T6050_IOVA_BASE + NTASI_ISP_T6050_HEAP_TOP,
                            NTASI_ISP_T6050_DART_VM_LIMIT) != NTASI_ISP_IOVA_OK) {
        st = STATUS_INVALID_PARAMETER;
        goto fail;
    }

    st = T6050ResetAndStage1(Device);
    if (!NT_SUCCESS(st))
        goto fail;

    st = T6050Stage2(Device);
    if (!NT_SUCCESS(st))
        goto fail;

    st = T6050Stage3(Device);
    if (!NT_SUCCESS(st))
        goto fail;

    st = T6050StartAndIdentify(Device);
    if (!NT_SUCCESS(st))
        goto fail;

    return STATUS_SUCCESS;

fail:
    AppleIspRecordFailure(Device, st);
    return st;
}

/* ----------------------------------------------------- H17 Capture Config */

static NTSTATUS AppleIspT6050ConfigureCapture(_Inout_ PNTASI_ISP_DEVICE Device,
                                              _In_ ULONG ModeIndex)
{
    const struct ntasi_isp_mode *mode = &ntasi_isp_j414s_modes[ModeIndex];
    struct ntasi_isp_frame_geometry geo;
    PUCHAR blk;
    size_t spc;
    NTSTATUS st;
    size_t len;

    if (!ntasi_isp_mode_geometry(ModeIndex, &geo))
        return STATUS_INVALID_PARAMETER;

    if (Device->Direct.NeedColdRestart ||
        Device->SharedSurfaceCount > 180u ||
        Device->Telemetry.CommandTimeouts > 0u) {
        st = AppleIspDirectColdRestart(Device);
        if (!NT_SUCCESS(st))
            return st;
    } else if (!Device->Direct.AneSet && !Device->Direct.AneFailed &&
               !Device->Direct.MlvnrDisabled && !Device->Direct.ChannelConfigured &&
               Device->Telemetry.Phase >= (ULONG)NtasiIspPhaseCommandChannelLive) {
        AppleIspAneAttach(Device);
    }

    blk = Device->CommandBlock;
    spc = (size_t)Device->Layout.cmd_space;

    ULONG cropX, cropY, cropW, cropH;
    ULONG cfgIndex = NTASI_ISP_T6050_CONFIG_INDEX;
    BOOLEAN useMlvnr = AppleIspAneMlvnrUsable(Device);
    if ((ULONGLONG)mode->output_width * 9ULL == (ULONGLONG)mode->output_height * 16ULL) {
        cropX = 0u;  cropY = 292u; cropW = 1520u; cropH = 856u;
    } else {
        cropX = 40u; cropY = 180u; cropW = 1440u; cropH = 1080u;
    }
    {
        uint32_t fx = cropX, fy = cropY, fw = cropW, fh = cropH;
        if (ntasi_isp_crop_fit_circle(NTASI_ISP_T6050_BASE_INPUT_W,
                                      NTASI_ISP_T6050_BASE_INPUT_H,
                                      NTASI_ISP_T6050_LENS_CIRCLE,
                                      &fx, &fy, &fw, &fh)) {
            cropX = fx; cropY = fy; cropW = fw; cropH = fh;
        }
    }
    if (useMlvnr) {
        uint32_t mlX = 0u, mlY = 0u, mlW = 0u, mlH = 0u;
        if (ntasi_isp_mlvnr_scale_crop(NTASI_ISP_T6050_BASE_INPUT_W,
                                       NTASI_ISP_T6050_BASE_INPUT_H,
                                       Device->Direct.MlvnrInputW,
                                       Device->Direct.MlvnrInputH,
                                       cropX, cropY, cropW, cropH,
                                       &mlX, &mlY, &mlW, &mlH)) {
            cfgIndex = NTASI_ISP_T6050_MLVNR_CONFIG_INDEX;
            cropX = mlX; cropY = mlY; cropW = mlW; cropH = mlH;
        } else {
            useMlvnr = FALSE;
        }
    }

    len = ntasi_isp_cmd_flicker_sensor_set(blk, spc, 0u);
    (VOID)AppleIspDirectCommandSend(Device, (ULONG)len, (ULONG)len);

    if (Device->Telemetry.SensorVersion == NTASI_ISP_T6050_SENSOR_IMX958 &&
        Device->DataSurface.Virtual &&
        Device->DataSurface.Size >= NTASI_ISP_SETFILE_MIN_SIZE) {
        ULONG setfileSize = 0u;
        st = AppleIspDirectReadSetfileFromDisk(Device, g_T6050SetfilePaths,
                                               RTL_NUMBER_OF(g_T6050SetfilePaths),
                                               T6050SetfileValidate, T6050SetfileFixup,
                                               &setfileSize);
        if (NT_SUCCESS(st) && setfileSize >= NTASI_ISP_SETFILE_MIN_SIZE) {
            uint32_t chainEnd = ntasi_isp_setfile_chain_end(
                (const uint8_t *)Device->DataSurface.Virtual, setfileSize);
            if (chainEnd >= NTASI_ISP_SETFILE_MIN_SIZE && chainEnd < setfileSize)
                setfileSize = chainEnd;
            __dsb(_ARM64_BARRIER_SY);
            RtlZeroMemory(blk, 0x18u);
            AppleIspPut64(blk + 0x00u, ntasi_isp_cisp_opcode(NTASI_ISP_CMD_CH_SET_FILE_LOAD));
            AppleIspPut32(blk + 0x08u, 0u);
            AppleIspPut64(blk + 0x0cu, Device->DataSurface.Iova);
            AppleIspPut32(blk + 0x14u, setfileSize);
            st = AppleIspDirectCommandSend(Device, 0x18u, 0x18u);
            if (NT_SUCCESS(st))
                Device->Telemetry.CalibrationLoaded = 1u;
            else
                NTASI_ISP_ERR("T6050 setfile load failed 0x%08lx (continuing)", st);
        }
    }

    len = ntasi_isp_cmd_ch_lpdp_hs_receiver_tuning_set(blk, spc, 0u, 1u, 15u);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    RtlZeroMemory(blk, 0x10u);
    AppleIspPut64(blk + 0x00u, ntasi_isp_cisp_opcode(H17_CMD_AE_FLICKER_FREQ));
    AppleIspPut32(blk + 0x08u, 0u);
    AppleIspPut32(blk + 0x0cu, 60u << 16);
    st = AppleIspDirectCommandSend(Device, 0x10u, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_sbs_enable(blk, spc, 0u, 1u);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    RtlZeroMemory(blk, 0x10u);
    AppleIspPut64(blk + 0x00u, ntasi_isp_cisp_opcode(NTASI_ISP_CMD_CH_CAMERA_CONFIG_SELECT));
    AppleIspPut32(blk + 0x08u, 0u);
    AppleIspPut32(blk + 0x0cu, cfgIndex);
    st = AppleIspDirectCommandSend(Device, 0x10u, 0u);
    if (!NT_SUCCESS(st))
        return st;
    AppleIspAdvancePhase(Device, NtasiIspPhaseConfigSelected);

    len = ntasi_isp_cmd_ch_buffer_recycle_mode_set(blk, spc, 0u,
                                                   NTASI_ISP_BUFFER_RECYCLE_MODE_EMPTY_ONLY);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_buffer_recycle_start(blk, spc, 0u);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_crop_set(blk, spc, true, 0u, cropX, cropY, cropW, cropH);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    uint32_t strides[3] = { geo.stride[0], geo.stride[1], 0u };
    len = ntasi_isp_cmd_ch_output_config_set(blk, spc, true, 0u,
                                             mode->output_width, mode->output_height,
                                             strides,
                                             NTASI_ISP_COLORSPACE_REC709,
                                             NTASI_ISP_OUTPUT_FORMAT_YUV_2PLANE);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_ae_frame_rate_max_set(blk, spc, 0u, NTASI_ISP_FRAME_RATE_DEN_MAX);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_ae_frame_rate_min_set(blk, spc, 0u, NTASI_ISP_FRAME_RATE_DEN_MIN);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_buffer_pool_config_set(blk, spc, 0u, H17_POOL_META,
                                                  (USHORT)NTASI_ISP_META_BUFFERS,
                                                  NTASI_ISP_T6050_META_SIZE);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, (ULONG)len);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_buffer_pool_config_set(blk, spc, 0u, H17_POOL_META_CAPTURE,
                                                  (USHORT)NTASI_ISP_META_BUFFERS,
                                                  NTASI_ISP_T6050_CAPMETA_SIZE);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, (ULONG)len);
    if (!NT_SUCCESS(st))
        return st;

    RtlZeroMemory(blk, 0x9cu);
    AppleIspPut64(blk + 0x00u, ntasi_isp_cisp_opcode(NTASI_ISP_CMD_CH_BUFFER_POOL_CONFIG_SET));
    AppleIspPut32(blk + 0x08u, 0u);
    AppleIspPut16(blk + 0x0cu, H17_POOL_RENDERED_SCL1);
    AppleIspPut16(blk + 0x0eu, (USHORT)NTASI_ISP_FRAME_BUFFERS);
    AppleIspPut32(blk + 0x10u, geo.plane_size[0]);
    AppleIspPut32(blk + 0x14u, geo.stride[0]);
    AppleIspPut32(blk + 0x30u, geo.plane_size[1]);
    AppleIspPut32(blk + 0x34u, geo.stride[1]);
    AppleIspPut32(blk + 0x94u, 2u);
    AppleIspPut32(blk + 0x98u, 0u);
    st = AppleIspDirectCommandSend(Device, 0x9cu, 0x9cu);
    if (!NT_SUCCESS(st))
        return st;

    RtlZeroMemory(blk, 0x10u);
    AppleIspPut64(blk + 0x00u, ntasi_isp_cisp_opcode(H17_CMD_LOCAL_RAW_ENABLE));
    AppleIspPut32(blk + 0x08u, 0u);
    AppleIspPut16(blk + 0x0cu, 1u);
    st = AppleIspDirectCommandSend(Device, 0x10u, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_preview_stream_set(blk, spc, 0u, 1u);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_cnr_start(blk, spc, 0u);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_mbnr_enable(blk, spc, 0u, 0u, NTASI_ISP_MBNR_MODE_ENABLE, 1u);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_apple_ch_ae_metering_mode_set(blk, spc, 0u, NTASI_ISP_AE_METERING_MODE);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_ae_stability_set(blk, spc, 0u, NTASI_ISP_AE_STABILITY);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_ae_stability_to_stable_set(blk, spc, 0u,
                                                      NTASI_ISP_AE_STABILITY_TO_STABLE);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_ch_sif_pixel_format_set(blk, spc, 0u);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    RtlZeroMemory(blk, 0x18u);
    AppleIspPut64(blk + 0x00u, ntasi_isp_cisp_opcode(NTASI_ISP_CMD_APPLE_CH_TEMPORAL_FILTER_START));
    AppleIspPut32(blk + 0x08u, 0u);
    AppleIspPut32(blk + 0x0cu, 1u);
    st = AppleIspDirectCommandSend(Device, 0x18u, 0u);
    if (!NT_SUCCESS(st))
        return st;

    RtlZeroMemory(blk, 0x10u);
    AppleIspPut64(blk + 0x00u, ntasi_isp_cisp_opcode(H17_CMD_TNR_HIGH_STRENGTH));
    AppleIspPut32(blk + 0x08u, 0u);
    AppleIspPut32(blk + 0x0cu, 0u);
    st = AppleIspDirectCommandSend(Device, 0x10u, 0u);
    if (!NT_SUCCESS(st))
        return st;

    RtlZeroMemory(blk, 0x10u);
    AppleIspPut64(blk + 0x00u, ntasi_isp_cisp_opcode(H17_CMD_TNR_BAND0_MOD));
    AppleIspPut32(blk + 0x08u, 0u);
    AppleIspPut32(blk + 0x0cu, 0u);
    st = AppleIspDirectCommandSend(Device, 0x10u, 0u);
    if (!NT_SUCCESS(st))
        return st;

    RtlZeroMemory(blk, 0x14u);
    AppleIspPut64(blk + 0x00u, ntasi_isp_cisp_opcode(H17_CMD_TNR_BAND0_THRESH));
    AppleIspPut32(blk + 0x08u, 0u);
    AppleIspPut32(blk + 0x0cu, 120u << 8);
    AppleIspPut32(blk + 0x10u, 100u << 8);
    st = AppleIspDirectCommandSend(Device, 0x14u, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_apple_ch_motion_history_start(blk, spc, 0u);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    len = ntasi_isp_cmd_apple_ch_temporal_filter_enable(blk, spc, 0u);
    st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    if (!NT_SUCCESS(st))
        return st;

    RtlZeroMemory(blk, 0x10u);
    AppleIspPut64(blk + 0x00u, ntasi_isp_cisp_opcode(H17_CMD_MASTER_SLAVE_SYNC));
    AppleIspPut32(blk + 0x08u, 0u);
    AppleIspPut32(blk + 0x0cu, 0u);
    st = AppleIspDirectCommandSend(Device, 0x10u, 0u);
    if (!NT_SUCCESS(st))
        return st;

    if (useMlvnr) {
        len = ntasi_isp_cmd_apple_ch_mlvnr_mode_config_set(
            blk, spc, 0u, 2u, 0u, 0u, NTASI_ISP_FRAME_RATE_FPS_MAX, 0u);
        st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
        if (!NT_SUCCESS(st))
            return st;
        len = ntasi_isp_cmd_ch_sharpness_set(blk, spc, 0u, NTASI_ISP_MLVNR_SHARPNESS);
        st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
        if (!NT_SUCCESS(st))
            return st;
    } else if (AppleIspAneMlvnrUsable(Device)) {
        len = ntasi_isp_cmd_apple_ch_mlvnr_mode_config_set(
            blk, spc, 0u, 0u, 0u, 0u, 0u, 0u);
        st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
        if (!NT_SUCCESS(st))
            return st;
        len = ntasi_isp_cmd_ch_sharpness_set(blk, spc, 0u, NTASI_ISP_DEFAULT_SHARPNESS);
        st = AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
        if (!NT_SUCCESS(st))
            return st;
    } else if (Device->Direct.AneFailed) {
        len = ntasi_isp_cmd_ch_sharpness_set(blk, spc, 0u, NTASI_ISP_DEFAULT_SHARPNESS);
        (VOID)AppleIspDirectCommandSend(Device, (ULONG)len, 0u);
    }

    Device->ActiveModeIndex = ModeIndex;
    AppleIspAdvancePhase(Device, NtasiIspPhaseCaptureConfigured);
    return STATUS_SUCCESS;
}

/* ----------------------------------------------------- Teardown */

static VOID AppleIspT6050Teardown(_Inout_ PNTASI_ISP_DEVICE Device)
{
    APPLE_ISP_DIRECT_STATE *s = &Device->Direct;

    if (Device->Telemetry.CommandTimeouts > 0u)
        AppleIspAneFirmwareFailed(Device);

    if (Device->Telemetry.Phase >= (ULONG)NtasiIspPhaseCommandChannelLive &&
        Device->Telemetry.CommandTimeouts == 0u &&
        Device->CommandBlock && s->Gpio && s->PmgrSubUp) {
        AppleIspAneUnset(Device);

        size_t len = ntasi_isp_cmd_stop(Device->CommandBlock, (size_t)Device->Layout.cmd_space, 0u);
        if (len)
            (VOID)AppleIspDirectCommandSend(Device, (ULONG)len, 0u);

        AppleIspWr32(s->Gpio, 0u, NTASI_ISP_FW_MAGIC_REQUEST);
        len = ntasi_isp_cmd_power_down(Device->CommandBlock, (size_t)Device->Layout.cmd_space);
        if (len && ntasi_isp_channel_for_role(&Device->Channels, NTASI_ISP_CHAN_IO)) {
            struct ntasi_isp_channel *mut =
                &Device->Channels.channels[Device->Channels.role_index[NTASI_ISP_CHAN_IO]];
            struct ntasi_isp_message req;
            ntasi_isp_cisp_request(&req, Device->CommandIova, (ULONG)len, (ULONG)len);
            AppleIspDirectWriteMsg(Device, mut, mut->cursor, &req);
            AppleIspDirectRingDoorbell(Device, mut);
        }
        (VOID)AppleIspDirectPollGpio("T6050", s->Gpio, 0u, NTASI_ISP_FW_MAGIC_ALIVE, 500u);
    }

    if (s->PmgrSubUp) {
        AppleIspWr32(s->Mbox, T6050_MBOX_IRQ_ENABLE,  0u);
        AppleIspWr32(s->Mbox, T6050_MBOX_IRQ_ENABLE1, 0u);
        AppleIspWr32(s->Mbox, T6050_MBOX_IRQ_ENABLE2, 0u);
        AppleIspWr32(s->Gpio, 4u, NTASI_ISP_FW_MARKER_IRQ_TEARDOWN);
    }

    if (s->CoprocStarted && s->PmgrSubUp) {
        for (ULONG i = 0; i < 200u; ++i) {
            if ((AppleIspRd32(s->Coproc, T6050_COPROC_STATUS) & T6050_COPROC_IN_WFI) != 0u)
                break;
            AppleIspDelayMs(1);
        }
        AppleIspWr32(s->Coproc, T6050_COPROC_QUIESCE, T6050_COPROC_QUIESCED);
        for (ULONG i = 0; i < 50u; ++i) {
            if ((AppleIspRd32(s->Coproc, T6050_COPROC_QUIESCE) & T6050_COPROC_QUIESCED) != 0u)
                break;
            AppleIspDelayMs(1);
        }
    }
    s->CoprocStarted = FALSE;

    AppleIspAneDetach(Device);

    AppleIspDirectSubDomainsDown(Device, "T6050", s->Pmgr, g_T6050SubDomains,
                                 RTL_NUMBER_OF(g_T6050SubDomains));

    AppleIspDirectStreamRelease(Device);
    for (ULONG i = 0; i < Device->SharedSurfaceCount; ++i) {
        AppleIspDirectSurfaceDestroy(Device, &Device->SharedSurface[i]);
        AppleIspDirectFreeChunkList(&s->SharedChunks[i]);
    }
    Device->SharedSurfaceCount = 0;
    AppleIspDirectSurfaceDestroy(Device, &Device->ExtraSurface);
    AppleIspDirectFreeChunkList(&s->ExtraChunks);
    AppleIspDirectSurfaceDestroy(Device, &Device->DataSurface);
    AppleIspDirectSurfaceDestroy(Device, &Device->IpcSurface);
    Device->CommandBlock = NULL;
    Device->CommandIova = 0;

    T6050DartDeactivateAndFree(s);

    if (s->PmgrSysUp && s->Pmgr) {
        (VOID)AppleIspDirectPmgrSet("T6050", s->Pmgr, T6050_PS_ISP_SYS, NTASI_ISP_PMGR_PS_PWRGATE);
        s->PmgrSysUp = FALSE;
    }
    if (s->PmgrSensUp && s->Pmgr) {
        (VOID)AppleIspDirectPmgrSet("T6050", s->Pmgr, T6050_PS_ISPSENS0, NTASI_ISP_PMGR_PS_PWRGATE);
        s->PmgrSensUp = FALSE;
    }

    if (s->FwDataMap && s->PristineData) {
        RtlCopyMemory(s->FwDataMap, s->PristineData, s->PristineDataSize);
        __dsb(_ARM64_BARRIER_SY);
    }
}

/* ----------------------------------------------------- Backend Descriptor */

const NTASI_ISP_DIRECT_BACKEND g_AppleIspBackendT6050 = {
    .Name                    = "T6050",
    .ChipId                  = 0x6050u,
    .DefaultPlatformId       = NTASI_ISP_T6050_PLATFORM_ID,
    .FwIovaMask              = NTASI_ISP_T6050_FW_IOVA_MASK,
    .CoprocStatusOff         = T6050_COPROC_STATUS,
    .MboxIrqIntOff           = T6050_MBOX_IRQ_INT,
    .Mbox2DoorbellOff        = T6050_MBOX2_DOORBELL,
    .Mbox2AckOff             = T6050_MBOX2_ACK,
    .MetaPoolType            = H17_POOL_META,
    .CapMetaPoolType         = H17_BUFLIST_POOL_CAPMETA,
    .RenderedPoolType        = H17_POOL_RENDERED_SCL1,
    .MetaStride              = NTASI_ISP_T6050_META_STRIDE,
    .CapMetaBuffers          = NTASI_ISP_T6050_CAPMETA_BUFFERS,
    .CapMetaStride           = NTASI_ISP_T6050_CAPMETA_STRIDE,
    .HasCapMeta              = TRUE,
    .DeferFramesUntilStart   = TRUE,
    .PeerDoorbell            = T6050_PEER_DOORBELL_PA,
    .PeerDoorbellValue       = T6050_PEER_DOORBELL_VAL,
    .Detect                  = AppleIspT6050Detect,
    .MapResources            = AppleIspT6050MapResources,
    .UnmapResources          = AppleIspT6050UnmapResources,
    .IsrAck                  = AppleIspT6050IsrAck,
    .WdtKick                 = AppleIspT6050WdtKick,
    .DartMapRange            = T6050DartMapRange,
    .DartUnmapRange          = T6050DartUnmapRange,
    .DartFlushSid0           = T6050DartFlushSid0,
    .DartCaptureErrors       = T6050DartCaptureErrors,
    .Bring                   = AppleIspT6050Bring,
    .Teardown                = AppleIspT6050Teardown,
    .ConfigureCapture        = AppleIspT6050ConfigureCapture,
};
