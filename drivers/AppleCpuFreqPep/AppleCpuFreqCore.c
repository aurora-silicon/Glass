/* SPDX-License-Identifier: MIT */
/* Portable multi-SoC Apple Silicon CPU DVFS & thermal throttling core. */

#include "AppleCpuFreqCore.h"
#include "AppleMemoryFloorCore.h"
#include "AppleAdtCore.h"
#include "../../common/smc/AppleSmcDiagProtocol.h"
#include "../../include/AppleSocSleepGate.h"

/* ---- SoC OPP & SMC Sensor Tables ----------------------------------------- */

/* T8103 (Apple M1 / J313, J293, J274, J456) cluster OPP ladders.
 * Matches Linux t8103.dtsi (ecluster_opp 1..5, pcluster_opp 1..12 non-turbo;
 * opp13..15 3096..3204 MHz are turbo-mode states unlocked only when active
 * SMC thermal monitoring protects the package). */
static const uint32_t kT8103EcpuMhz[6] = {
    0u, 600u, 972u, 1332u, 1704u, 2064u
};
static const uint32_t kT8103PcpuMhz[16] = {
    0u,    600u,  828u,  1056u, 1284u, 1500u, 1728u, 1956u,
    2184u, 2388u, 2592u, 2772u, 2988u, 3096u, 3144u, 3204u
};
static const char kT8103DieKeys[5][4] = {
    { 'T', 'p', '0', '1' },
    { 'T', 'p', '0', '5' },
    { 'T', 'p', '0', '9' },
    { 'T', 'g', '0', '5' },
    { 'T', 'g', '0', 'f' },
};
static const char kT8103SkinKeys[2][4] = {
    { 'T', 's', '0', 'P' },
    { 'T', 's', '0', 'S' },
};

/* T8152 (Apple M6 / J804, J873g) cluster OPP ladders. Index 0 unused; state 1 = 300 MHz;
 * states 2..8 (ECPU0) and 2..21 (PCPU0) match ADT voltage-states1/5-sram. */
static const uint32_t kT8152EcpuMhz[9] = {
    0u, 300u, 972u, 1152u, 1584u, 1980u, 2304u, 2640u, 2940u
};
static const uint32_t kT8152PcpuMhz[22] = {
    0u,    300u,  1440u, 1728u, 2040u, 2340u, 2640u, 2940u,
    3216u, 3468u, 3696u, 3924u, 4092u, 4272u, 4416u, 4476u,
    4512u, 4536u, 4584u, 4644u, 4692u, 4788u
};
/* Verified on J804/J873g (AppleCpuFreqPep + Aura boot_j873.py TCMb/Tg0a/Tg0b). */
static const char kT8152DieKeys[8][4] = {
    { 'T', 'C', 'M', 'b' },
    { 'T', 'V', 'D', '0' },
    { 'T', 'p', '0', '0' },
    { 'T', 'e', '0', '4' },
    { 'T', 'g', '0', '4' },
    { 'T', 'g', '0', 'a' },
    { 'T', 'g', '0', 'b' },
    { 'T', 'a', '0', '0' },
};
static const char kT8152SkinKeys[2][4] = {
    { 'T', 's', '0', 'P' },
    { 'T', 's', '1', 'P' },
};

/* T8142 (Apple M5 / J704, J813, J815) cluster OPP ladders. Index 0 unused; state 1 = 300 MHz.
 * E8 (2964 MHz) and E9 (3048 MHz) match ADT pmgr J813_CPU_OPP_KHZ[0]. */
static const uint32_t kT8142EcpuMhz[10] = {
    0u, 300u, 972u, 1152u, 1584u, 1992u, 2352u, 2700u, 2964u, 3048u
};
static const uint32_t kT8142PcpuMhz[21] = {
    0u, 300u, 1308u, 1608u, 1932u, 2220u, 2508u, 2820u, 3072u, 3300u, 3516u,
    3720u, 3876u, 4020u, 4176u, 4248u, 4272u, 4332u, 4428u, 4416u, 4464u
};
/* Verified on J704/J813/J815 (Linux t8142-j704-hwmon.dtsi, t8142-j815.dts, AppleSmcSensors). */
static const char kT8142DieKeys[9][4] = {
    { 'T', 'V', 'D', '0' },
    { 'T', 'p', '0', '0' },
    { 'T', 'e', '0', '4' },
    { 'T', 'p', '0', '4' },
    { 'T', 'p', '0', 'C' },
    { 'T', 'g', '0', '4' },
    { 'T', 'g', '0', 'U' },
    { 'T', 'g', '0', 'X' },
    { 'T', 'a', '0', '0' },
};
static const char kT8142SkinKeys[2][4] = {
    { 'T', 's', '0', 'P' },
    { 'T', 's', '1', 'P' },
};

/* T6030 (Apple M3 Pro / J514s) cluster OPP ladders from live pmgr ADT
 * voltage-states1-sram (8 ECPU states) and voltage-states5-sram (20 PCPU states). */
static const uint32_t kT6030EcpuMhz[9] = {
    0u, 744u, 1044u, 1476u, 2004u, 2268u, 2448u, 2640u, 2748u
};
static const uint32_t kT6030PcpuMhz[21] = {
    0u,    696u,  1092u, 1356u, 1596u, 1884u, 2172u, 2424u,
    2616u, 2808u, 2988u, 3144u, 3288u, 3420u, 3576u, 3624u,
    3708u, 3780u, 3864u, 3960u, 4056u
};

/* T6031 (Apple M3 Max) cluster OPP ladders. */
static const uint32_t kT6031EcpuMhz[7] = {
    0u, 1020u, 1320u, 1704u, 2088u, 2484u, 2568u
};
static const uint32_t kT6031PcpuMhz[22] = {
    0u,    1092u, 1092u, 1356u, 1596u, 1884u, 2172u, 2424u,
    2616u, 2808u, 2988u, 3144u, 3288u, 3420u, 3516u, 3576u,
    3624u, 3708u, 3780u, 3864u, 3960u, 4056u
};
/* Verified live M3 Pro/Max die & fabric sensors (Linux t6030/t6031.dtsi + AppleSmcGpio;
 * excludes boot-latched peak-hold Tf*6 and burst-spiky Tp3P). */
static const char kT6031DieKeys[13][4] = {
    { 'T', 'V', 'D', '0' }, { 'T', 'p', '0', 'b' },
    { 'T', 'p', '2', 'A' }, { 'T', 'f', '0', '4' },
    { 'T', 'f', '1', '4' }, { 'T', 'f', '2', '4' },
    { 'T', 'f', '3', '4' }, { 'T', 'f', '4', '4' },
    { 'T', 'g', '0', '4' }, { 'T', 'g', '0', 'C' },
    { 'T', 'g', '1', '6' }, { 'T', 'g', '2', '1' },
    { 'T', 'g', '3', '3' },
};

/* T6000 / T6001 / T6002 (Apple M1 Pro / Max / Ultra) SMC die keys verified in
 * Linux t600x-j314-j316.dtsi (Te01 E-cluster, Tp01..Tp0H P0, Tp0L..Tp0b P1,
 * Tg04/Tg0C GPU reading 0 C when GPU off) + AppleSmcGpio TCMb/TVD0. */
static const char kT6000DieKeys[15][4] = {
    { 'T', 'C', 'M', 'b' }, { 'T', 'V', 'D', '0' },
    { 'T', 'e', '0', '1' },
    { 'T', 'p', '0', '1' }, { 'T', 'p', '0', '5' },
    { 'T', 'p', '0', '9' }, { 'T', 'p', '0', 'D' },
    { 'T', 'p', '0', 'H' }, { 'T', 'p', '0', 'L' },
    { 'T', 'p', '0', 'P' }, { 'T', 'p', '0', 'T' },
    { 'T', 'p', '0', 'X' }, { 'T', 'p', '0', 'b' },
    { 'T', 'g', '0', '4' }, { 'T', 'g', '0', 'C' },
};

/* T6020 / T6021 / T6022 (Apple M2 Pro / Max / Ultra) SMC die keys verified across
 * Linux t8112.dtsi/t8112-j413.dts, AppleSmcGpio, and M2 Pro/Max/Ultra SMC sweeps. */
static const char kT6020DieKeys[17][4] = {
    { 'T', 'C', 'M', 'b' }, { 'T', 'V', 'D', '0' },
    { 'T', 'e', '0', '5' },
    { 'T', 'p', '0', '1' }, { 'T', 'p', '0', '5' },
    { 'T', 'p', '0', '9' }, { 'T', 'p', '0', 'D' },
    { 'T', 'p', '0', 'X' }, { 'T', 'p', '0', 'b' },
    { 'T', 'p', '0', 'f' }, { 'T', 'p', '0', 'j' },
    { 'T', 'p', '1', 'h' }, { 'T', 'p', '1', 'l' },
    { 'T', 'p', '1', 'p' }, { 'T', 'p', '1', 't' },
    { 'T', 'g', '0', 'f' }, { 'T', 'g', '0', 'j' },
};

/* T8132 (Apple M4 / J604, J713, J715, J623, J624, J773g) SMC die & skin keys
 * verified in Linux t8132-j604-hwmon-rails.dtsi live macOS 26B123 SMC sweep
 * (excludes burst-spiky Tp3P). */
static const char kT8132DieKeys[14][4] = {
    { 'T', 'C', 'M', 'b' }, { 'T', 'V', 'D', '0' },
    { 'T', 'e', '0', '5' }, { 'T', 'e', '0', '9' },
    { 'T', 'e', '0', 'H' }, { 'T', 'e', '0', 'S' },
    { 'T', 'p', '0', '1' }, { 'T', 'p', '0', '5' },
    { 'T', 'p', '0', '9' }, { 'T', 'p', '0', 'D' },
    { 'T', 'p', '0', 'V' }, { 'T', 'p', '0', 'Y' },
    { 'T', 'p', '0', 'b' }, { 'T', 'p', '0', 'e' },
};
static const char kT8132SkinKeys[3][4] = {
    { 'T', 's', '0', 'P' },
    { 'T', 's', '0', 'S' },
    { 'T', 's', '1', 'P' },
};

/* T6040 / T6041 (Apple M4 Pro / M4 Max) SMC die keys verified in Linux
 * t6040-gpu-thermal.dtsi, t6041-j614c-j616c.dtsi, and t604x-j614-j616.dtsi
 * (Tex* E-cluster, Tpx* P0/P1 clusters, Tg* hottest GPU sensors, TCMb/TVD0). */
static const char kT6040DieKeys[14][4] = {
    { 'T', 'C', 'M', 'b' }, { 'T', 'V', 'D', '0' },
    { 'T', 'e', 'x', '0' }, { 'T', 'e', 'x', '2' },
    { 'T', 'p', 'x', '0' }, { 'T', 'p', 'x', '2' },
    { 'T', 'p', 'x', '4' }, { 'T', 'p', 'x', '8' },
    { 'T', 'p', 'x', 'A' }, { 'T', 'p', 'x', 'C' },
    { 'T', 'g', '0', '5' }, { 'T', 'g', '0', 'S' },
    { 'T', 'g', '0', 'k' }, { 'T', 'g', '1', 'V' },
};

/* T6050 / T6051 (Apple M5 Pro / M5 Max) SMC die keys verified in Linux
 * t6050-die0.dtsi (TCMb SMC hotspot) and drivers/gpu/drm/asahi/g17/thermal.rs
 * (J714_HOTSPOT_ZONE TCMb + J714_GPU_DIE_ZONES Tg08..Tg43) + M5 CPU keys. */
static const char kT6050DieKeys[13][4] = {
    { 'T', 'C', 'M', 'b' }, { 'T', 'V', 'D', '0' },
    { 'T', 'p', '0', '0' }, { 'T', 'p', '0', '4' },
    { 'T', 'e', '0', '4' },
    { 'T', 'g', '0', '8' }, { 'T', 'g', '1', '2' },
    { 'T', 'g', '0', 'O' }, { 'T', 'g', '0', 'X' },
    { 'T', 'g', '2', '9' }, { 'T', 'g', '2', 'P' },
    { 'T', 'g', '1', 'U' }, { 'T', 'g', '4', '3' },
};

/* Curated universal live die-key fallback set used ONLY if zero SoC-specific
 * keys respond on an unforeseen sibling SKU (excludes peak-hold Tf*6 and
 * burst-spiky TCMz/Tp3P). */
static const char kUniversalFallbackDieKeys[11][4] = {
    { 'T', 'C', 'M', 'b' }, { 'T', 'V', 'D', '0' },
    { 'T', 'p', '0', '0' }, { 'T', 'p', '0', '1' },
    { 'T', 'p', '0', '5' }, { 'T', 'p', '0', 'b' },
    { 'T', 'e', '0', '4' }, { 'T', 'e', '0', '5' },
    { 'T', 'f', '0', '4' }, { 'T', 'p', 'x', '0' },
    { 'T', 'e', 'x', '0' },
};

/* ---- Declarative SoC Profiles -------------------------------------------- */

static const APPLE_CPUFREQ_SOC_PROFILE kProfileT8142 = {
    .ChipId = 0x8142u,
    .Name = "Apple M5 (T8142)",
    .DomainCount = 2u,
    .MaxCpus = 10u,
    .EnergyPjPerTick = 25u,
    .AneFloor = { .Mhz = 4176u, .Domain = 1u },
    .TransitionTimeoutUs = APPLE_CPUFREQ_PSTATE_TIMEOUT_T8142_US,
    .HasStatusCurPs = false,
    .StepUpOnly = true,
    .AcpiPathKind = AppleCpuFreqAcpiPathFlexible,
    .Domains = {
        {
            .Name = "ECPU0",
            .AdtOppPropName = "voltage-states1-sram",
            .AdtState0Default = 2u,
            .BasePa = UINT64_C(0x210E20000),
            .FirstCpuUid = 0u,
            .Members = 6u,
            /* State 1 is the 300 MHz floor; never request below state 2 on T8142. */
            .MinState = 2u,
            .LowestNonlinearState = 2u,
            .MaxState = 9u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 525u,
            .StateTableLen = 10u,
            .StateMhz = kT8142EcpuMhz,
            .ThermalMaxState = { 9u, 7u, 6u, 5u },
        },
        {
            .Name = "PCPU0",
            .AdtOppPropName = "voltage-states5-sram",
            .AdtState0Default = 2u,
            .BasePa = UINT64_C(0x211E20000),
            .FirstCpuUid = 6u,
            .Members = 4u,
            /* State 1 is the 300 MHz floor; never request below state 2 on T8142. */
            .MinState = 2u,
            .LowestNonlinearState = 2u,
            .MaxState = 20u,
            /* P19 (4416 MHz @ 1125 mV) is dominated by P18 (4428 MHz @ 1090 mV). */
            .SkipStateMask = (1u << 19),
            .IpcWeightPermille = 1000u,
            .StateTableLen = 21u,
            .StateMhz = kT8142PcpuMhz,
            .ThermalMaxState = { 20u, 12u, 10u, 9u },
        },
    },
    .Thermal = {
        /* T8142 (M5) hardware emergency clock-stretching engages at 100.4 C and
         * cuts P-core effective rate by ~35% while still burning P18 voltage.
         * Step voltage/OPP down early at 85/91/95.5 C to stay below the HW
         * clamp and sustain unstretched 3.30-3.88 GHz on sustained all-core
         * loads while preserving full 4.46 GHz P20 turbo for single-core and
         * short bursts. */
        .DieWarmUpDc = 850,  .DieWarmDnDc = 810,
        .DieHotUpDc  = 910,  .DieHotDnDc  = 870,
        .DieCritUpDc = 955,  .DieCritDnDc = 920,
        .UseSkinTemp = true,
        .SkinWarmUpDc = 480, .SkinWarmDnDc = 450,
        .SkinHotUpDc  = 520, .SkinHotDnDc  = 490,
        .SkinCritUpDc = 560, .SkinCritDnDc = 530,
        .DieSmcKeyCount = 9u,
        .DieSmcKeys = kT8142DieKeys,
        .SkinSmcKeyCount = 2u,
        .SkinSmcKeys = kT8142SkinKeys,
    },
};

static const APPLE_CPUFREQ_SOC_PROFILE kProfileT6031 = {
    .ChipId = 0x6031u,
    .Name = "Apple M3 Max (T6031)",
    .DomainCount = 3u,
    .MaxCpus = 16u,
    .TransitionTimeoutUs = APPLE_CPUFREQ_PSTATE_TIMEOUT_DEFAULT_US,
    .HasStatusCurPs = true,
    .StepUpOnly = false,
    .AcpiPathKind = AppleCpuFreqAcpiPathFlexible,
    .Domains = {
        {
            .Name = "ECPU0",
            .AdtOppPropName = "voltage-states1-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x210E20000),
            .FirstCpuUid = 0u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 1u,
            .MaxState = 6u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 550u,
            .StateTableLen = 7u,
            .StateMhz = kT6031EcpuMhz,
            .ThermalMaxState = { 6u, 5u, 4u, 2u },
        },
        {
            .Name = "PCPU0",
            .AdtOppPropName = "voltage-states5-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x211E20000),
            .FirstCpuUid = 4u,
            .Members = 6u,
            .MinState = 2u,
            .LowestNonlinearState = 2u,
            .MaxState = 21u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 1000u,
            .StateTableLen = 22u,
            .StateMhz = kT6031PcpuMhz,
            .ThermalMaxState = { 21u, 18u, 13u, 8u },
        },
        {
            .Name = "PCPU1",
            .AdtOppPropName = "voltage-states13-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x212E20000),
            .FirstCpuUid = 10u,
            .Members = 6u,
            .MinState = 2u,
            .LowestNonlinearState = 2u,
            .MaxState = 21u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 1000u,
            .StateTableLen = 22u,
            .StateMhz = kT6031PcpuMhz,
            .ThermalMaxState = { 21u, 18u, 13u, 8u },
        },
    },
    .Thermal = {
        .DieWarmUpDc = 920,  .DieWarmDnDc = 880,
        .DieHotUpDc  = 980,  .DieHotDnDc  = 940,
        .DieCritUpDc = 1040, .DieCritDnDc = 1000,
        .UseSkinTemp = false,
        .DieSmcKeyCount = 13u,
        .DieSmcKeys = kT6031DieKeys,
        .SkinSmcKeyCount = 2u,
        .SkinSmcKeys = kT8103SkinKeys,
    },
};

/* T6032 (Apple M3 Ultra / J575D): dual-die T6031 topology verified against
 * Aura src/cpufreq.c (t6032_clusters: die0 0x210e/211e/212e00000 + die1
 * 0x2210e/2211e/2212e00000) and Mu T6032FamilyPkg (32 cores: 4+6+6 + 4+6+6,
 * t6032.dtsi + t6031-base.dtsi Sawtooth/Everest OPP ladders). */
static const APPLE_CPUFREQ_SOC_PROFILE kProfileT6032 = {
    .ChipId = 0x6032u,
    .Name = "Apple M3 Ultra (T6032)",
    .DomainCount = 6u,
    .MaxCpus = 32u,
    .TransitionTimeoutUs = APPLE_CPUFREQ_PSTATE_TIMEOUT_DEFAULT_US,
    .HasStatusCurPs = true,
    .HasDesired2 = false,
    .StepUpOnly = false,
    .AcpiPathKind = AppleCpuFreqAcpiPathFlexible,
    .Domains = {
        {
            .Name = "ECPU0",
            .AdtOppPropName = "voltage-states1-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x210E20000),
            .FirstCpuUid = 0u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 1u,
            .MaxState = 6u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 550u,
            .StateTableLen = 7u,
            .StateMhz = kT6031EcpuMhz,
            .ThermalMaxState = { 6u, 5u, 4u, 2u },
        },
        {
            .Name = "PCPU0",
            .AdtOppPropName = "voltage-states5-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x211E20000),
            .FirstCpuUid = 4u,
            .Members = 6u,
            .MinState = 2u,
            .LowestNonlinearState = 2u,
            .MaxState = 21u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 1000u,
            .StateTableLen = 22u,
            .StateMhz = kT6031PcpuMhz,
            .ThermalMaxState = { 21u, 18u, 13u, 8u },
        },
        {
            .Name = "PCPU1",
            .AdtOppPropName = "voltage-states13-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x212E20000),
            .FirstCpuUid = 10u,
            .Members = 6u,
            .MinState = 2u,
            .LowestNonlinearState = 2u,
            .MaxState = 21u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 1000u,
            .StateTableLen = 22u,
            .StateMhz = kT6031PcpuMhz,
            .ThermalMaxState = { 21u, 18u, 13u, 8u },
        },
        {
            .Name = "ECPU1",
            .AdtOppPropName = "voltage-states1-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x2210E20000),
            .FirstCpuUid = 16u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 1u,
            .MaxState = 6u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 550u,
            .StateTableLen = 7u,
            .StateMhz = kT6031EcpuMhz,
            .ThermalMaxState = { 6u, 5u, 4u, 2u },
        },
        {
            .Name = "PCPU2",
            .AdtOppPropName = "voltage-states5-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x2211E20000),
            .FirstCpuUid = 20u,
            .Members = 6u,
            .MinState = 2u,
            .LowestNonlinearState = 2u,
            .MaxState = 21u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 1000u,
            .StateTableLen = 22u,
            .StateMhz = kT6031PcpuMhz,
            .ThermalMaxState = { 21u, 18u, 13u, 8u },
        },
        {
            .Name = "PCPU3",
            .AdtOppPropName = "voltage-states13-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x2212E20000),
            .FirstCpuUid = 26u,
            .Members = 6u,
            .MinState = 2u,
            .LowestNonlinearState = 2u,
            .MaxState = 21u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 1000u,
            .StateTableLen = 22u,
            .StateMhz = kT6031PcpuMhz,
            .ThermalMaxState = { 21u, 18u, 13u, 8u },
        },
    },
    .Thermal = {
        .DieWarmUpDc = 920,  .DieWarmDnDc = 880,
        .DieHotUpDc  = 980,  .DieHotDnDc  = 940,
        .DieCritUpDc = 1040, .DieCritDnDc = 1000,
        .UseSkinTemp = false,
        .DieSmcKeyCount = 13u,
        .DieSmcKeys = kT6031DieKeys,
        .SkinSmcKeyCount = 0u,
        .SkinSmcKeys = NULL,
    },
};

/*
 * T8152 (Apple M6 / J804, J873g) hardware DVFS layout verified against Aura
 * src/cpufreq.c (t8152_clusters) and Mu T8152FamilyPkg/AcpiTables/{PPTT,MADT_Static}.aslc:
 *   - Hardware exposes ONLY 2 DVFS clock/voltage domains:
 *       ECPU0 (0x210e20000, voltage-states1-sram, ADT cluster-id 0, 6 E-cores)
 *       PCPU0 (0x211e20000, voltage-states5-sram, ADT cluster-id 1, 20 MiB shared L2)
 *   - CLU1 (2 P-cores, UIDs 6..7) and CLU2 (4 M-cores, UIDs 8..11) share the
 *     single hardware CLUSTER_PSTATE register at 0x211e20020 and voltage-states5-sram
 *     OPP table (unlike T6050/T6051 which have separate MCPU0/MCPU1/PCPU0 blocks
 *     and voltage-states22/23/5-sram). Splitting PCPU0 into two domains would
 *     double-map 0x211e20000 under separate spinlocks and break SW_ANY coordination;
 *     heterogeneous E/M/P scheduling hints are already published via MADT GICC
 *     EfficiencyClass (E=0, M=1, P=2) and PPTT CLU0/CLU1/CLU2 containers.
 */
static const APPLE_CPUFREQ_SOC_PROFILE kProfileT8152 = {
    .ChipId = 0x8152u,
    .Name = "Apple M6 (T8152)",
    .DomainCount = 2u,
    .MaxCpus = 12u,
    .TransitionTimeoutUs = APPLE_CPUFREQ_PSTATE_TIMEOUT_T8142_US,
    .HasStatusCurPs = false,
    .StepUpOnly = true,
    .AcpiPathKind = AppleCpuFreqAcpiPathT8152,
    .Domains = {
        {
            .Name = "ECPU0",
            .AdtOppPropName = "voltage-states1-sram",
            .AdtState0Default = 2u,
            .BasePa = UINT64_C(0x210E20000),
            .FirstCpuUid = 0u,
            .Members = 6u,
            .MinState = 2u,
            .LowestNonlinearState = 2u,
            .MaxState = 8u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 525u,
            .StateTableLen = 9u,
            .StateMhz = kT8152EcpuMhz,
            .ThermalMaxState = { 8u, 7u, 6u, 5u },
        },
        {
            .Name = "PCPU0",
            .AdtOppPropName = "voltage-states5-sram",
            .AdtState0Default = 2u,
            .BasePa = UINT64_C(0x211E20000),
            .FirstCpuUid = 6u,
            .Members = 6u,
            .MinState = 2u,
            .LowestNonlinearState = 2u,
            .MaxState = 21u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 1000u,
            .StateTableLen = 22u,
            .StateMhz = kT8152PcpuMhz,
            .ThermalMaxState = { 21u, 14u, 11u, 9u },
        },
    },
    .Thermal = {
        .DieWarmUpDc = 850,  .DieWarmDnDc = 810,
        .DieHotUpDc  = 910,  .DieHotDnDc  = 870,
        .DieCritUpDc = 955,  .DieCritDnDc = 920,
        .UseSkinTemp = true,
        .SkinWarmUpDc = 480, .SkinWarmDnDc = 450,
        .SkinHotUpDc  = 520, .SkinHotDnDc  = 490,
        .SkinCritUpDc = 560, .SkinCritDnDc = 530,
        .DieSmcKeyCount = 8u,
        .DieSmcKeys = kT8152DieKeys,
        .SkinSmcKeyCount = 2u,
        .SkinSmcKeys = kT8152SkinKeys,
    },
};

static const APPLE_CPUFREQ_SOC_PROFILE kProfileT6030 = {
    .ChipId = 0x6030u,
    .Name = "Apple M3 Pro (T6030)",
    .DomainCount = 2u,
    .MaxCpus = 12u,
    .TransitionTimeoutUs = APPLE_CPUFREQ_PSTATE_TIMEOUT_DEFAULT_US,
    .HasStatusCurPs = true,
    .StepUpOnly = false,
    .AcpiPathKind = AppleCpuFreqAcpiPathFlexible,
    .Domains = {
        {
            .Name = "ECPU0",
            .AdtOppPropName = "voltage-states1-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x210E20000),
            .FirstCpuUid = 0u,
            .Members = 6u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 8u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 550u,
            .StateTableLen = 9u,
            .StateMhz = kT6030EcpuMhz,
            .ThermalMaxState = { 8u, 6u, 5u, 3u },
        },
        {
            .Name = "PCPU0",
            .AdtOppPropName = "voltage-states5-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x211E20000),
            .FirstCpuUid = 6u,
            .Members = 6u,
            .MinState = 2u,
            .LowestNonlinearState = 2u,
            .MaxState = 20u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 1000u,
            .StateTableLen = 21u,
            .StateMhz = kT6030PcpuMhz,
            .ThermalMaxState = { 20u, 17u, 13u, 8u },
        },
    },
    .Thermal = {
        .DieWarmUpDc = 920,  .DieWarmDnDc = 880,
        .DieHotUpDc  = 980,  .DieHotDnDc  = 940,
        .DieCritUpDc = 1040, .DieCritDnDc = 1000,
        .UseSkinTemp = false,
        .DieSmcKeyCount = 13u,
        .DieSmcKeys = kT6031DieKeys,
        .SkinSmcKeyCount = 2u,
        .SkinSmcKeys = kT8103SkinKeys,
    },
};

static const APPLE_CPUFREQ_SOC_PROFILE kProfileT8103 = {
    .ChipId = 0x8103u,
    .Name = "Apple M1 (T8103)",
    .DomainCount = 2u,
    .MaxCpus = 8u,
    .TransitionTimeoutUs = APPLE_CPUFREQ_PSTATE_TIMEOUT_DEFAULT_US,
    .HasStatusCurPs = false,
    .HasDesired2 = true,
    .StepUpOnly = false,
    .AcpiPathKind = AppleCpuFreqAcpiPathFlexible,
    .Domains = {
        {
            .Name = "ECPU0",
            .AdtOppPropName = "voltage-states1-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x210E20000),
            .FirstCpuUid = 0u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 5u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 550u,
            .StateTableLen = 6u,
            .StateMhz = kT8103EcpuMhz,
            .ThermalMaxState = { 5u, 4u, 3u, 2u },
        },
        {
            .Name = "PCPU0",
            .AdtOppPropName = "voltage-states5-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x211E20000),
            .FirstCpuUid = 4u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 12u,
            .TurboMaxState = 15u,
            .UnmanagedMaxState = 12u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 1000u,
            .StateTableLen = 16u,
            .StateMhz = kT8103PcpuMhz,
            .ThermalMaxState = { 12u, 10u, 8u, 6u },
        },
    },
    .Thermal = {
        .DieWarmUpDc = 880,  .DieWarmDnDc = 840,
        .DieHotUpDc  = 930,  .DieHotDnDc  = 890,
        .DieCritUpDc = 970,  .DieCritDnDc = 930,
        .UseSkinTemp = true,
        .SkinWarmUpDc = 480, .SkinWarmDnDc = 450,
        .SkinHotUpDc  = 520, .SkinHotDnDc  = 490,
        .SkinCritUpDc = 560, .SkinCritDnDc = 530,
        .DieSmcKeyCount = 5u,
        .DieSmcKeys = kT8103DieKeys,
        .SkinSmcKeyCount = 2u,
        .SkinSmcKeys = kT8103SkinKeys,
    },
};

static const uint32_t kT6000EcpuMhz[6] = {
    0u, 600u, 972u, 1332u, 1704u, 2064u
};
static const uint32_t kT6000PcpuMhz[16] = {
    0u, 600u, 828u, 1056u, 1296u, 1524u, 1752u, 1980u,
    2208u, 2448u, 2676u, 2904u, 3036u, 3132u, 3168u, 3228u
};

static const APPLE_CPUFREQ_SOC_PROFILE kProfileT6000 = {
    .ChipId = 0x6000u,
    .Name = "Apple M1 Pro (T6000)",
    .DomainCount = 3u,
    .MaxCpus = 10u,
    .TransitionTimeoutUs = APPLE_CPUFREQ_PSTATE_TIMEOUT_DEFAULT_US,
    .HasStatusCurPs = false,
    .HasDesired2 = true,
    .StepUpOnly = false,
    .AcpiPathKind = AppleCpuFreqAcpiPathFlexible,
    .Domains = {
        {
            .Name = "ECPU0",
            .AdtOppPropName = "voltage-states1-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x210E20000),
            .FirstCpuUid = 0u,
            .Members = 2u,
            .MinState = 1u,
            .LowestNonlinearState = 1u,
            .MaxState = 5u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 550u,
            .StateTableLen = 6u,
            .StateMhz = kT6000EcpuMhz,
            .ThermalMaxState = { 5u, 4u, 3u, 2u },
        },
        {
            .Name = "PCPU0",
            .AdtOppPropName = "voltage-states5-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x211E20000),
            .FirstCpuUid = 2u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 15u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 1000u,
            .StateTableLen = 16u,
            .StateMhz = kT6000PcpuMhz,
            .ThermalMaxState = { 15u, 12u, 9u, 6u },
        },
        {
            .Name = "PCPU1",
            .AdtOppPropName = "voltage-states13-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x212E20000),
            .FirstCpuUid = 6u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 15u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 1000u,
            .StateTableLen = 16u,
            .StateMhz = kT6000PcpuMhz,
            .ThermalMaxState = { 15u, 12u, 9u, 6u },
        },
    },
    .Thermal = {
        .DieWarmUpDc = 920,  .DieWarmDnDc = 880,
        .DieHotUpDc  = 980,  .DieHotDnDc  = 940,
        .DieCritUpDc = 1040, .DieCritDnDc = 1000,
        .UseSkinTemp = false,
        .DieSmcKeyCount = 15u,
        .DieSmcKeys = kT6000DieKeys,
        .SkinSmcKeyCount = 2u,
        .SkinSmcKeys = kT8103SkinKeys,
    },
};

static const APPLE_CPUFREQ_SOC_PROFILE kProfileT6001 = {
    .ChipId = 0x6001u,
    .Name = "Apple M1 Max (T6001)",
    .DomainCount = 3u,
    .MaxCpus = 10u,
    .TransitionTimeoutUs = APPLE_CPUFREQ_PSTATE_TIMEOUT_DEFAULT_US,
    .HasStatusCurPs = false,
    .HasDesired2 = true,
    .StepUpOnly = false,
    .AcpiPathKind = AppleCpuFreqAcpiPathFlexible,
    .Domains = {
        {
            .Name = "ECPU0",
            .AdtOppPropName = "voltage-states1-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x210E20000),
            .FirstCpuUid = 0u,
            .Members = 2u,
            .MinState = 1u,
            .LowestNonlinearState = 1u,
            .MaxState = 5u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 550u,
            .StateTableLen = 6u,
            .StateMhz = kT6000EcpuMhz,
            .ThermalMaxState = { 5u, 4u, 3u, 2u },
        },
        {
            .Name = "PCPU0",
            .AdtOppPropName = "voltage-states5-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x211E20000),
            .FirstCpuUid = 2u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 15u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 1000u,
            .StateTableLen = 16u,
            .StateMhz = kT6000PcpuMhz,
            .ThermalMaxState = { 15u, 12u, 9u, 6u },
        },
        {
            .Name = "PCPU1",
            .AdtOppPropName = "voltage-states13-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x212E20000),
            .FirstCpuUid = 6u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 15u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 1000u,
            .StateTableLen = 16u,
            .StateMhz = kT6000PcpuMhz,
            .ThermalMaxState = { 15u, 12u, 9u, 6u },
        },
    },
    .Thermal = {
        .DieWarmUpDc = 920,  .DieWarmDnDc = 880,
        .DieHotUpDc  = 980,  .DieHotDnDc  = 940,
        .DieCritUpDc = 1040, .DieCritDnDc = 1000,
        .UseSkinTemp = false,
        .DieSmcKeyCount = 15u,
        .DieSmcKeys = kT6000DieKeys,
        .SkinSmcKeyCount = 2u,
        .SkinSmcKeys = kT8103SkinKeys,
    },
};

static const APPLE_CPUFREQ_SOC_PROFILE kProfileT6002 = {
    .ChipId = 0x6002u,
    .Name = "Apple M1 Ultra (T6002)",
    .DomainCount = 6u,
    .MaxCpus = 20u,
    .TransitionTimeoutUs = APPLE_CPUFREQ_PSTATE_TIMEOUT_DEFAULT_US,
    .HasStatusCurPs = false,
    .HasDesired2 = true,
    .StepUpOnly = false,
    .AcpiPathKind = AppleCpuFreqAcpiPathFlexible,
    .Domains = {
        {
            .Name = "ECPU0",
            .AdtOppPropName = "voltage-states1-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x210E20000),
            .FirstCpuUid = 0u,
            .Members = 2u,
            .MinState = 1u,
            .LowestNonlinearState = 1u,
            .MaxState = 5u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 550u,
            .StateTableLen = 6u,
            .StateMhz = kT6000EcpuMhz,
            .ThermalMaxState = { 5u, 4u, 3u, 2u },
        },
        {
            .Name = "PCPU0",
            .AdtOppPropName = "voltage-states5-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x211E20000),
            .FirstCpuUid = 2u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 15u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 1000u,
            .StateTableLen = 16u,
            .StateMhz = kT6000PcpuMhz,
            .ThermalMaxState = { 15u, 12u, 9u, 6u },
        },
        {
            .Name = "PCPU1",
            .AdtOppPropName = "voltage-states13-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x212E20000),
            .FirstCpuUid = 6u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 15u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 1000u,
            .StateTableLen = 16u,
            .StateMhz = kT6000PcpuMhz,
            .ThermalMaxState = { 15u, 12u, 9u, 6u },
        },
        {
            .Name = "ECPU1",
            .AdtOppPropName = "voltage-states1-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x2210E20000),
            .FirstCpuUid = 10u,
            .Members = 2u,
            .MinState = 1u,
            .LowestNonlinearState = 1u,
            .MaxState = 5u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 550u,
            .StateTableLen = 6u,
            .StateMhz = kT6000EcpuMhz,
            .ThermalMaxState = { 5u, 4u, 3u, 2u },
        },
        {
            .Name = "PCPU2",
            .AdtOppPropName = "voltage-states5-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x2211E20000),
            .FirstCpuUid = 12u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 15u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 1000u,
            .StateTableLen = 16u,
            .StateMhz = kT6000PcpuMhz,
            .ThermalMaxState = { 15u, 12u, 9u, 6u },
        },
        {
            .Name = "PCPU3",
            .AdtOppPropName = "voltage-states13-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x2212E20000),
            .FirstCpuUid = 16u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 15u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 1000u,
            .StateTableLen = 16u,
            .StateMhz = kT6000PcpuMhz,
            .ThermalMaxState = { 15u, 12u, 9u, 6u },
        },
    },
    .Thermal = {
        .DieWarmUpDc = 920,  .DieWarmDnDc = 880,
        .DieHotUpDc  = 980,  .DieHotDnDc  = 940,
        .DieCritUpDc = 1040, .DieCritDnDc = 1000,
        .UseSkinTemp = false,
        .DieSmcKeyCount = 15u,
        .DieSmcKeys = kT6000DieKeys,
        .SkinSmcKeyCount = 0u,
        .SkinSmcKeys = NULL,
    },
};

/* T8112 (Apple M2 / J413, J415, J473, J493) cluster OPP ladders from Linux t8112.dtsi. */
static const uint32_t kT8112EcpuMhz[8] = {
    0u, 600u, 912u, 1284u, 1752u, 2004u, 2256u, 2424u
};
static const uint32_t kT8112PcpuMhz[18] = {
    0u,    660u,  924u,  1188u, 1452u, 1704u, 1968u, 2208u, 2400u,
    2568u, 2724u, 2868u, 2988u, 3096u, 3204u, 3324u, 3408u, 3504u
};
static const char kT8112DieKeys[6][4] = {
    { 'T', 'e', '0', '5' },
    { 'T', 'p', '0', '1' },
    { 'T', 'p', '0', '5' },
    { 'T', 'p', '0', '9' },
    { 'T', 'p', '0', 'D' },
    { 'T', 'g', '0', 'f' },
};

static const APPLE_CPUFREQ_SOC_PROFILE kProfileT8112 = {
    .ChipId = 0x8112u,
    .Name = "Apple M2 (T8112)",
    .DomainCount = 2u,
    .MaxCpus = 8u,
    .TransitionTimeoutUs = APPLE_CPUFREQ_PSTATE_TIMEOUT_DEFAULT_US,
    .HasStatusCurPs = true,
    .HasDesired2 = false,
    .StepUpOnly = false,
    .AcpiPathKind = AppleCpuFreqAcpiPathFlexible,
    .Domains = {
        {
            .Name = "ECPU0",
            .AdtOppPropName = "voltage-states1-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x210E20000),
            .FirstCpuUid = 0u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 7u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 550u,
            .StateTableLen = 8u,
            .StateMhz = kT8112EcpuMhz,
            .ThermalMaxState = { 7u, 6u, 5u, 3u },
        },
        {
            .Name = "PCPU0",
            .AdtOppPropName = "voltage-states5-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x211E20000),
            .FirstCpuUid = 4u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 17u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 1000u,
            .StateTableLen = 18u,
            .StateMhz = kT8112PcpuMhz,
            .ThermalMaxState = { 17u, 14u, 11u, 8u },
        },
    },
    .Thermal = {
        .DieWarmUpDc = 880,  .DieWarmDnDc = 840,
        .DieHotUpDc  = 930,  .DieHotDnDc  = 890,
        .DieCritUpDc = 970,  .DieCritDnDc = 930,
        .UseSkinTemp = true,
        .SkinWarmUpDc = 480, .SkinWarmDnDc = 450,
        .SkinHotUpDc  = 520, .SkinHotDnDc  = 490,
        .SkinCritUpDc = 560, .SkinCritDnDc = 530,
        .DieSmcKeyCount = 6u,
        .DieSmcKeys = kT8112DieKeys,
        .SkinSmcKeyCount = 2u,
        .SkinSmcKeys = kT8103SkinKeys,
    },
};

/* T6020 / T6021 (Apple M2 Pro / M2 Max) OPP ladders from Linux t602x-common.dtsi. */
static const uint32_t kT6020EcpuMhz[8] = {
    0u, 600u, 912u, 1284u, 1752u, 2004u, 2256u, 2424u
};
static const uint32_t kT6020PcpuMhz[18] = {
    0u,    702u,  948u,  1188u, 1452u, 1704u, 1968u, 2208u, 2400u,
    2568u, 2724u, 2868u, 3000u, 3132u, 3264u, 3360u, 3408u, 3504u
};

static const APPLE_CPUFREQ_SOC_PROFILE kProfileT6020 = {
    .ChipId = 0x6020u,
    .Name = "Apple M2 Pro (T6020)",
    .DomainCount = 3u,
    .MaxCpus = 12u,
    .TransitionTimeoutUs = APPLE_CPUFREQ_PSTATE_TIMEOUT_DEFAULT_US,
    .HasStatusCurPs = true,
    .HasDesired2 = false,
    .StepUpOnly = false,
    .AcpiPathKind = AppleCpuFreqAcpiPathFlexible,
    .Domains = {
        {
            .Name = "ECPU0",
            .AdtOppPropName = "voltage-states1-sram",
            .AdtState0Default = 2u,
            .BasePa = UINT64_C(0x210E20000),
            .FirstCpuUid = 0u,
            .Members = 4u,
            .MinState = 2u,
            .LowestNonlinearState = 2u,
            .MaxState = 7u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 550u,
            .StateTableLen = 8u,
            .StateMhz = kT6020EcpuMhz,
            .ThermalMaxState = { 7u, 6u, 5u, 3u },
        },
        {
            .Name = "PCPU0",
            .AdtOppPropName = "voltage-states5-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x211E20000),
            .FirstCpuUid = 4u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 17u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 1000u,
            .StateTableLen = 18u,
            .StateMhz = kT6020PcpuMhz,
            .ThermalMaxState = { 17u, 14u, 11u, 8u },
        },
        {
            .Name = "PCPU1",
            .AdtOppPropName = "voltage-states13-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x212E20000),
            .FirstCpuUid = 8u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 17u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 1000u,
            .StateTableLen = 18u,
            .StateMhz = kT6020PcpuMhz,
            .ThermalMaxState = { 17u, 14u, 11u, 8u },
        },
    },
    .Thermal = {
        .DieWarmUpDc = 920,  .DieWarmDnDc = 880,
        .DieHotUpDc  = 980,  .DieHotDnDc  = 940,
        .DieCritUpDc = 1040, .DieCritDnDc = 1000,
        .UseSkinTemp = false,
        .DieSmcKeyCount = 17u,
        .DieSmcKeys = kT6020DieKeys,
        .SkinSmcKeyCount = 2u,
        .SkinSmcKeys = kT8103SkinKeys,
    },
};

static const APPLE_CPUFREQ_SOC_PROFILE kProfileT6021 = {
    .ChipId = 0x6021u,
    .Name = "Apple M2 Max (T6021)",
    .DomainCount = 3u,
    .MaxCpus = 12u,
    .TransitionTimeoutUs = APPLE_CPUFREQ_PSTATE_TIMEOUT_DEFAULT_US,
    .HasStatusCurPs = true,
    .HasDesired2 = false,
    .StepUpOnly = false,
    .AcpiPathKind = AppleCpuFreqAcpiPathFlexible,
    .Domains = {
        {
            .Name = "ECPU0",
            .AdtOppPropName = "voltage-states1-sram",
            .AdtState0Default = 2u,
            .BasePa = UINT64_C(0x210E20000),
            .FirstCpuUid = 0u,
            .Members = 4u,
            .MinState = 2u,
            .LowestNonlinearState = 2u,
            .MaxState = 7u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 550u,
            .StateTableLen = 8u,
            .StateMhz = kT6020EcpuMhz,
            .ThermalMaxState = { 7u, 6u, 5u, 3u },
        },
        {
            .Name = "PCPU0",
            .AdtOppPropName = "voltage-states5-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x211E20000),
            .FirstCpuUid = 4u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 17u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 1000u,
            .StateTableLen = 18u,
            .StateMhz = kT6020PcpuMhz,
            .ThermalMaxState = { 17u, 14u, 11u, 8u },
        },
        {
            .Name = "PCPU1",
            .AdtOppPropName = "voltage-states13-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x212E20000),
            .FirstCpuUid = 8u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 17u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 1000u,
            .StateTableLen = 18u,
            .StateMhz = kT6020PcpuMhz,
            .ThermalMaxState = { 17u, 14u, 11u, 8u },
        },
    },
    .Thermal = {
        .DieWarmUpDc = 920,  .DieWarmDnDc = 880,
        .DieHotUpDc  = 980,  .DieHotDnDc  = 940,
        .DieCritUpDc = 1040, .DieCritDnDc = 1000,
        .UseSkinTemp = false,
        .DieSmcKeyCount = 17u,
        .DieSmcKeys = kT6020DieKeys,
        .SkinSmcKeyCount = 2u,
        .SkinSmcKeys = kT8103SkinKeys,
    },
};

static const APPLE_CPUFREQ_SOC_PROFILE kProfileT6022 = {
    .ChipId = 0x6022u,
    .Name = "Apple M2 Ultra (T6022)",
    .DomainCount = 6u,
    .MaxCpus = 24u,
    .TransitionTimeoutUs = APPLE_CPUFREQ_PSTATE_TIMEOUT_DEFAULT_US,
    .HasStatusCurPs = true,
    .HasDesired2 = false,
    .StepUpOnly = false,
    .AcpiPathKind = AppleCpuFreqAcpiPathFlexible,
    .Domains = {
        {
            .Name = "ECPU0",
            .AdtOppPropName = "voltage-states1-sram",
            .AdtState0Default = 2u,
            .BasePa = UINT64_C(0x210E20000),
            .FirstCpuUid = 0u,
            .Members = 4u,
            .MinState = 2u,
            .LowestNonlinearState = 2u,
            .MaxState = 7u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 550u,
            .StateTableLen = 8u,
            .StateMhz = kT6020EcpuMhz,
            .ThermalMaxState = { 7u, 6u, 5u, 3u },
        },
        {
            .Name = "PCPU0",
            .AdtOppPropName = "voltage-states5-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x211E20000),
            .FirstCpuUid = 4u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 17u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 1000u,
            .StateTableLen = 18u,
            .StateMhz = kT6020PcpuMhz,
            .ThermalMaxState = { 17u, 14u, 11u, 8u },
        },
        {
            .Name = "PCPU1",
            .AdtOppPropName = "voltage-states13-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x212E20000),
            .FirstCpuUid = 8u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 17u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 1000u,
            .StateTableLen = 18u,
            .StateMhz = kT6020PcpuMhz,
            .ThermalMaxState = { 17u, 14u, 11u, 8u },
        },
        {
            .Name = "ECPU1",
            .AdtOppPropName = "voltage-states1-sram",
            .AdtState0Default = 2u,
            .BasePa = UINT64_C(0x2210E20000),
            .FirstCpuUid = 12u,
            .Members = 4u,
            .MinState = 2u,
            .LowestNonlinearState = 2u,
            .MaxState = 7u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 550u,
            .StateTableLen = 8u,
            .StateMhz = kT6020EcpuMhz,
            .ThermalMaxState = { 7u, 6u, 5u, 3u },
        },
        {
            .Name = "PCPU2",
            .AdtOppPropName = "voltage-states5-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x2211E20000),
            .FirstCpuUid = 16u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 17u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 1000u,
            .StateTableLen = 18u,
            .StateMhz = kT6020PcpuMhz,
            .ThermalMaxState = { 17u, 14u, 11u, 8u },
        },
        {
            .Name = "PCPU3",
            .AdtOppPropName = "voltage-states13-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x2212E20000),
            .FirstCpuUid = 20u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 17u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 1000u,
            .StateTableLen = 18u,
            .StateMhz = kT6020PcpuMhz,
            .ThermalMaxState = { 17u, 14u, 11u, 8u },
        },
    },
    .Thermal = {
        .DieWarmUpDc = 920,  .DieWarmDnDc = 880,
        .DieHotUpDc  = 980,  .DieHotDnDc  = 940,
        .DieCritUpDc = 1040, .DieCritDnDc = 1000,
        .UseSkinTemp = false,
        .DieSmcKeyCount = 17u,
        .DieSmcKeys = kT6020DieKeys,
        .SkinSmcKeyCount = 0u,
        .SkinSmcKeys = NULL,
    },
};

/* T8122 (Apple M3 / J504, J613, J615) OPP ladders from Linux t8122.dtsi. */
static const uint32_t kT8122EcpuMhz[8] = {
    0u, 744u, 1044u, 1476u, 2004u, 2268u, 2556u, 2748u
};
static const uint32_t kT8122PcpuMhz[21] = {
    0u,    696u,  1092u, 1356u, 1596u, 1884u, 2172u, 2424u,
    2616u, 2808u, 2988u, 3144u, 3288u, 3420u, 3540u, 3636u,
    3720u, 3780u, 3864u, 3960u, 4056u
};
static const char kT8122DieKeys[6][4] = {
    { 'T', 'e', '0', '5' },
    { 'T', 'e', '0', 'P' },
    { 'T', 'p', '0', '5' },
    { 'T', 'p', '0', 'L' },
    { 'T', 'p', '0', 'b' },
    { 'T', 'p', '0', 'r' },
};

static const APPLE_CPUFREQ_SOC_PROFILE kProfileT8122 = {
    .ChipId = 0x8122u,
    .Name = "Apple M3 (T8122)",
    .DomainCount = 2u,
    .MaxCpus = 8u,
    .TransitionTimeoutUs = APPLE_CPUFREQ_PSTATE_TIMEOUT_DEFAULT_US,
    .HasStatusCurPs = true,
    .HasDesired2 = false,
    .StepUpOnly = false,
    .AcpiPathKind = AppleCpuFreqAcpiPathFlexible,
    .Domains = {
        {
            .Name = "ECPU0",
            .AdtOppPropName = "voltage-states1-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x210E20000),
            .FirstCpuUid = 0u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 7u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 550u,
            .StateTableLen = 8u,
            .StateMhz = kT8122EcpuMhz,
            .ThermalMaxState = { 7u, 6u, 5u, 3u },
        },
        {
            .Name = "PCPU0",
            .AdtOppPropName = "voltage-states5-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x211E20000),
            .FirstCpuUid = 4u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 20u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 1000u,
            .StateTableLen = 21u,
            .StateMhz = kT8122PcpuMhz,
            .ThermalMaxState = { 20u, 16u, 12u, 8u },
        },
    },
    .Thermal = {
        .DieWarmUpDc = 880,  .DieWarmDnDc = 840,
        .DieHotUpDc  = 930,  .DieHotDnDc  = 890,
        .DieCritUpDc = 970,  .DieCritDnDc = 930,
        .UseSkinTemp = true,
        .SkinWarmUpDc = 480, .SkinWarmDnDc = 450,
        .SkinHotUpDc  = 520, .SkinHotDnDc  = 490,
        .SkinCritUpDc = 560, .SkinCritDnDc = 530,
        .DieSmcKeyCount = 6u,
        .DieSmcKeys = kT8122DieKeys,
        .SkinSmcKeyCount = 2u,
        .SkinSmcKeys = kT8103SkinKeys,
    },
};

/* T8132 (Apple M4 / J604, J713, J715, J773g) OPP ladders from Linux t8132.dtsi. */
static const uint32_t kT8132EcpuMhz[9] = {
    0u, 900u, 1080u, 1476u, 1860u, 2172u, 2496u, 2808u, 2892u
};
static const uint32_t kT8132PcpuMhz[21] = {
    0u,    912u,  1260u, 1512u, 1800u, 2088u, 2352u, 2616u,
    2868u, 3096u, 3300u, 3468u, 3624u, 3756u, 3876u, 3936u,
    3984u, 4044u, 4104u, 4416u, 4464u
};

static const APPLE_CPUFREQ_SOC_PROFILE kProfileT8132 = {
    .ChipId = 0x8132u,
    .Name = "Apple M4 (T8132)",
    .DomainCount = 2u,
    .MaxCpus = 10u,
    .TransitionTimeoutUs = APPLE_CPUFREQ_PSTATE_TIMEOUT_T8142_US,
    .HasStatusCurPs = false,
    .HasDesired2 = false,
    .StepUpOnly = true,
    .AcpiPathKind = AppleCpuFreqAcpiPathFlexible,
    .Domains = {
        {
            .Name = "ECPU0",
            .AdtOppPropName = "voltage-states1-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x210E20000),
            .FirstCpuUid = 0u,
            .Members = 6u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 8u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 525u,
            .StateTableLen = 9u,
            .StateMhz = kT8132EcpuMhz,
            .ThermalMaxState = { 8u, 6u, 5u, 4u },
        },
        {
            .Name = "PCPU0",
            .AdtOppPropName = "voltage-states5-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x211E20000),
            .FirstCpuUid = 6u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 20u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 1000u,
            .StateTableLen = 21u,
            .StateMhz = kT8132PcpuMhz,
            .ThermalMaxState = { 20u, 14u, 11u, 8u },
        },
    },
    .Thermal = {
        .DieWarmUpDc = 880,  .DieWarmDnDc = 840,
        .DieHotUpDc  = 930,  .DieHotDnDc  = 890,
        .DieCritUpDc = 970,  .DieCritDnDc = 930,
        .UseSkinTemp = true,
        .SkinWarmUpDc = 480, .SkinWarmDnDc = 450,
        .SkinHotUpDc  = 520, .SkinHotDnDc  = 490,
        .SkinCritUpDc = 560, .SkinCritDnDc = 530,
        .DieSmcKeyCount = 14u,
        .DieSmcKeys = kT8132DieKeys,
        .SkinSmcKeyCount = 3u,
        .SkinSmcKeys = kT8132SkinKeys,
    },
};

/* T6040 / T6041 (Apple M4 Pro / M4 Max) OPP ladders from Linux t604x/t6040/t6041.dtsi. */
static const uint32_t kT604xEcpuMhz[8] = {
    0u, 1020u, 1404u, 1788u, 2112u, 2352u, 2532u, 2592u
};
static const uint32_t kT6040PcpuMhz[20] = {
    0u,    1260u, 1512u, 1800u, 2088u, 2352u, 2616u, 2868u,
    3096u, 3300u, 3468u, 3624u, 3756u, 3852u, 3924u, 3996u,
    4044u, 4104u, 4416u, 4512u
};
static const uint32_t kT6041PcpuMhz[21] = {
    0u,    1260u, 1512u, 1800u, 2088u, 2352u, 2616u, 2868u,
    3096u, 3300u, 3468u, 3624u, 3756u, 3828u, 3888u, 3948u,
    3996u, 4044u, 4104u, 4416u, 4512u
};

/* T6040 (M4 Pro) shares Mu's 16-slot die table (4+6+6, UIDs 0..15) with T6041
 * and trims binned 14-core SKUs (e.g. J616s) without renumbering UIDs (leaving
 * C014 at uid=14). Keep MaxCpus=16 and die-ceiling Members={4,6,6} so sparse
 * UIDs are accepted while LiveDomainMembers counts exact live ADT /cpus per cluster. */
static const APPLE_CPUFREQ_SOC_PROFILE kProfileT6040 = {
    .ChipId = 0x6040u,
    .Name = "Apple M4 Pro (T6040)",
    .DomainCount = 3u,
    .MaxCpus = 16u,
    .AneFloor = { .Mhz = 3756u, .Domain = 2u },
    .TransitionTimeoutUs = APPLE_CPUFREQ_PSTATE_TIMEOUT_T8142_US,
    .HasStatusCurPs = true,
    .HasDesired2 = false,
    .StepUpOnly = false,
    .AcpiPathKind = AppleCpuFreqAcpiPathFlexible,
    .Domains = {
        {
            .Name = "ECPU0",
            .AdtOppPropName = "voltage-states1-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x210E20000),
            .FirstCpuUid = 0u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 7u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 525u,
            .StateTableLen = 8u,
            .StateMhz = kT604xEcpuMhz,
            .ThermalMaxState = { 7u, 6u, 5u, 3u },
        },
        {
            .Name = "PCPU0",
            .AdtOppPropName = "voltage-states5-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x211E20000),
            .FirstCpuUid = 4u,
            .Members = 6u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 19u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 1000u,
            .StateTableLen = 20u,
            .StateMhz = kT6040PcpuMhz,
            .ThermalMaxState = { 19u, 15u, 11u, 8u },
        },
        {
            .Name = "PCPU1",
            .AdtOppPropName = "voltage-states13-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x212E20000),
            .FirstCpuUid = 10u,
            .Members = 6u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 19u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 1000u,
            .StateTableLen = 20u,
            .StateMhz = kT6040PcpuMhz,
            .ThermalMaxState = { 19u, 15u, 11u, 8u },
        },
    },
    .Thermal = {
        .DieWarmUpDc = 920,  .DieWarmDnDc = 880,
        .DieHotUpDc  = 980,  .DieHotDnDc  = 940,
        .DieCritUpDc = 1040, .DieCritDnDc = 1000,
        .UseSkinTemp = false,
        .DieSmcKeyCount = 14u,
        .DieSmcKeys = kT6040DieKeys,
        .SkinSmcKeyCount = 2u,
        .SkinSmcKeys = kT8142SkinKeys,
    },
};

static const APPLE_CPUFREQ_SOC_PROFILE kProfileT6041 = {
    .ChipId = 0x6041u,
    .Name = "Apple M4 Max (T6041)",
    .DomainCount = 3u,
    .MaxCpus = 16u,
    .TransitionTimeoutUs = APPLE_CPUFREQ_PSTATE_TIMEOUT_T8142_US,
    .HasStatusCurPs = true,
    .HasDesired2 = false,
    .StepUpOnly = false,
    .AcpiPathKind = AppleCpuFreqAcpiPathFlexible,
    .Domains = {
        {
            .Name = "ECPU0",
            .AdtOppPropName = "voltage-states1-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x210E20000),
            .FirstCpuUid = 0u,
            .Members = 4u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 7u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 525u,
            .StateTableLen = 8u,
            .StateMhz = kT604xEcpuMhz,
            .ThermalMaxState = { 7u, 6u, 5u, 3u },
        },
        {
            .Name = "PCPU0",
            .AdtOppPropName = "voltage-states5-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x211E20000),
            .FirstCpuUid = 4u,
            .Members = 6u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 20u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 1000u,
            .StateTableLen = 21u,
            .StateMhz = kT6041PcpuMhz,
            .ThermalMaxState = { 20u, 16u, 12u, 8u },
        },
        {
            .Name = "PCPU1",
            .AdtOppPropName = "voltage-states13-sram",
            .AdtState0Default = 1u,
            .BasePa = UINT64_C(0x212E20000),
            .FirstCpuUid = 10u,
            .Members = 6u,
            .MinState = 1u,
            .LowestNonlinearState = 2u,
            .MaxState = 20u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 1000u,
            .StateTableLen = 21u,
            .StateMhz = kT6041PcpuMhz,
            .ThermalMaxState = { 20u, 16u, 12u, 8u },
        },
    },
    .Thermal = {
        .DieWarmUpDc = 920,  .DieWarmDnDc = 880,
        .DieHotUpDc  = 980,  .DieHotDnDc  = 940,
        .DieCritUpDc = 1040, .DieCritDnDc = 1000,
        .UseSkinTemp = false,
        .DieSmcKeyCount = 14u,
        .DieSmcKeys = kT6040DieKeys,
        .SkinSmcKeyCount = 2u,
        .SkinSmcKeys = kT8142SkinKeys,
    },
};

/* T6050 (Apple M5 Pro / J714s) OPP ladders from live ADT voltage-states22/23/5-sram.
 * Index 0 unused; state 1 = 300 MHz floor (verified live on J714s); states 2..16
 * (MCPU0/1) and 2..21 (PCPU0) match ADT voltage-states22/23/5-sram. */
static const uint32_t kT6050McpuMhz[17] = {
    0u,    300u,  1344u, 1644u, 1992u, 2304u, 2652u, 2964u,
    3240u, 3504u, 3696u, 3876u, 4044u, 4176u, 4284u, 4308u,
    4380u
};
static const uint32_t kT6050PcpuMhz[22] = {
    0u,    300u,  1308u, 1620u, 1980u, 2292u, 2580u, 2880u,
    3180u, 3432u, 3648u, 3828u, 3984u, 4104u, 4188u, 4236u,
    4284u, 4308u, 4332u, 4428u, 4512u, 4608u
};

static const APPLE_CPUFREQ_SOC_PROFILE kProfileT6050 = {
    .ChipId = 0x6050u,
    .Name = "Apple M5 Pro (T6050)",
    .DomainCount = 3u,
    .MaxCpus = 18u,
    .TransitionTimeoutUs = APPLE_CPUFREQ_PSTATE_TIMEOUT_T8142_US,
    .HasStatusCurPs = true,
    .HasDesired2 = false,
    .StepUpOnly = false,
    .AcpiPathKind = AppleCpuFreqAcpiPathFlexible,
    .Domains = {
        {
            .Name = "MCPU0",
            .AdtOppPropName = "voltage-states22-sram",
            .AdtState0Default = 2u,
            .BasePa = UINT64_C(0x210E20000),
            .FirstCpuUid = 0u,
            .Members = 6u,
            /* State 1 is the 300 MHz floor; never request below state 2 on T6050. */
            .MinState = 2u,
            .LowestNonlinearState = 2u,
            .MaxState = 16u,
            .SkipStateMask = 0u,
            /* Measured 794/1024 = 0.775 IPC/MHz vs P-core in Linux t6050-base.dtsi. */
            .IpcWeightPermille = 775u,
            .StateTableLen = 17u,
            .StateMhz = kT6050McpuMhz,
            .ThermalMaxState = { 16u, 13u, 10u, 7u },
        },
        {
            .Name = "MCPU1",
            .AdtOppPropName = "voltage-states23-sram",
            .AdtState0Default = 2u,
            .BasePa = UINT64_C(0x211E20000),
            .FirstCpuUid = 6u,
            .Members = 6u,
            .MinState = 2u,
            .LowestNonlinearState = 2u,
            .MaxState = 16u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 775u,
            .StateTableLen = 17u,
            .StateMhz = kT6050McpuMhz,
            .ThermalMaxState = { 16u, 13u, 10u, 7u },
        },
        {
            .Name = "PCPU0",
            .AdtOppPropName = "voltage-states5-sram",
            .AdtState0Default = 2u,
            .BasePa = UINT64_C(0x212E20000),
            .FirstCpuUid = 12u,
            .Members = 6u,
            .MinState = 2u,
            .LowestNonlinearState = 2u,
            .MaxState = 21u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 1000u,
            .StateTableLen = 22u,
            .StateMhz = kT6050PcpuMhz,
            .ThermalMaxState = { 21u, 17u, 13u, 9u },
        },
    },
    .Thermal = {
        .DieWarmUpDc = 920,  .DieWarmDnDc = 880,
        .DieHotUpDc  = 980,  .DieHotDnDc  = 940,
        .DieCritUpDc = 1040, .DieCritDnDc = 1000,
        .UseSkinTemp = false,
        .DieSmcKeyCount = 13u,
        .DieSmcKeys = kT6050DieKeys,
        .SkinSmcKeyCount = 2u,
        .SkinSmcKeys = kT8142SkinKeys,
    },
};

static const APPLE_CPUFREQ_SOC_PROFILE kProfileT6051 = {
    .ChipId = 0x6051u,
    .Name = "Apple M5 Max (T6051)",
    .DomainCount = 3u,
    .MaxCpus = 18u,
    .TransitionTimeoutUs = APPLE_CPUFREQ_PSTATE_TIMEOUT_T8142_US,
    .HasStatusCurPs = true,
    .HasDesired2 = false,
    .StepUpOnly = false,
    .AcpiPathKind = AppleCpuFreqAcpiPathFlexible,
    .Domains = {
        {
            .Name = "MCPU0",
            .AdtOppPropName = "voltage-states22-sram",
            .AdtState0Default = 2u,
            .BasePa = UINT64_C(0x210E20000),
            .FirstCpuUid = 0u,
            .Members = 6u,
            .MinState = 2u,
            .LowestNonlinearState = 2u,
            .MaxState = 16u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 775u,
            .StateTableLen = 17u,
            .StateMhz = kT6050McpuMhz,
            .ThermalMaxState = { 16u, 13u, 10u, 7u },
        },
        {
            .Name = "MCPU1",
            .AdtOppPropName = "voltage-states23-sram",
            .AdtState0Default = 2u,
            .BasePa = UINT64_C(0x211E20000),
            .FirstCpuUid = 6u,
            .Members = 6u,
            .MinState = 2u,
            .LowestNonlinearState = 2u,
            .MaxState = 16u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 775u,
            .StateTableLen = 17u,
            .StateMhz = kT6050McpuMhz,
            .ThermalMaxState = { 16u, 13u, 10u, 7u },
        },
        {
            .Name = "PCPU0",
            .AdtOppPropName = "voltage-states5-sram",
            .AdtState0Default = 2u,
            .BasePa = UINT64_C(0x212E20000),
            .FirstCpuUid = 12u,
            .Members = 6u,
            .MinState = 2u,
            .LowestNonlinearState = 2u,
            .MaxState = 21u,
            .SkipStateMask = 0u,
            .IpcWeightPermille = 1000u,
            .StateTableLen = 22u,
            .StateMhz = kT6050PcpuMhz,
            .ThermalMaxState = { 21u, 17u, 13u, 9u },
        },
    },
    .Thermal = {
        .DieWarmUpDc = 920,  .DieWarmDnDc = 880,
        .DieHotUpDc  = 980,  .DieHotDnDc  = 940,
        .DieCritUpDc = 1040, .DieCritDnDc = 1000,
        .UseSkinTemp = false,
        .DieSmcKeyCount = 13u,
        .DieSmcKeys = kT6050DieKeys,
        .SkinSmcKeyCount = 2u,
        .SkinSmcKeys = kT8142SkinKeys,
    },
};

const APPLE_CPUFREQ_SOC_PROFILE *
AppleCpuFreqProfileForChipId(uint32_t ChipId)
{
    switch (ChipId) {
    case 0x6000u:
        return &kProfileT6000;
    case 0x6001u:
        return &kProfileT6001;
    case 0x6002u:
        return &kProfileT6002;
    case 0x8103u:
        return &kProfileT8103;
    case 0x8112u:
        return &kProfileT8112;
    case 0x6020u:
        return &kProfileT6020;
    case 0x6021u:
        return &kProfileT6021;
    case 0x6022u:
        return &kProfileT6022;
    case 0x8122u:
        return &kProfileT8122;
    case 0x6030u:
        return &kProfileT6030;
    case 0x6031u:
    case 0x6034u:
        return &kProfileT6031;
    case 0x6032u:
        return &kProfileT6032;
    case 0x8132u:
        return &kProfileT8132;
    case 0x6040u:
        return &kProfileT6040;
    case 0x6041u:
        return &kProfileT6041;
    case 0x6050u:
        return &kProfileT6050;
    case 0x6051u:
        return &kProfileT6051;
    case 0x8142u:
        return &kProfileT8142;
    case 0x8152u:
        return &kProfileT8152;
    default:
        return NULL;
    }
}

/* Matches /arm-io, /arm-io0, /arm-io1, ... without matching unrelated /arm-io-* nodes. */
static bool
CpuFreqArmIoDieIndex(const char *NodeName, uint32_t NodeLen, uint32_t *OutDie)
{
    uint32_t idx = 0u;

    if (AppleAdtStrEq(NodeName, NodeLen, "arm-io")) {
        if (OutDie != NULL)
            *OutDie = 0u;
        return true;
    }
    if (AppleAdtMatchIndexedNode(NodeName, NodeLen, "arm-io", 8u, &idx) != 0) {
        if (OutDie != NULL)
            *OutDie = idx;
        return true;
    }
    return false;
}

static bool
CpuFreqIsArmIoNode(const char *NodeName, uint32_t NodeLen)
{
    return CpuFreqArmIoDieIndex(NodeName, NodeLen, NULL);
}

static uint32_t
CpuFreqDie1FirstDomain(const APPLE_CPUFREQ_SOC_PROFILE *Profile)
{
    uint32_t idx;

    for (idx = 0u; idx < Profile->DomainCount && idx < APPLE_CPUFREQ_CORE_MAX_DOMAINS; idx++) {
        if (Profile->Domains[idx].BasePa >= UINT64_C(0x2000000000))
            return idx;
    }
    return Profile->DomainCount;
}

typedef struct _APPLE_CPUFREQ_PMGR_SLOT {
    bool HasState0;
    bool State0Invalid;
    uint32_t State0;
    const uint8_t *OppVal[APPLE_CPUFREQ_CORE_MAX_DOMAINS];
    uint32_t OppSize[APPLE_CPUFREQ_CORE_MAX_DOMAINS];
    const uint8_t *VoltVal[APPLE_CPUFREQ_CORE_MAX_DOMAINS];
    uint32_t VoltSize[APPLE_CPUFREQ_CORE_MAX_DOMAINS];
} APPLE_CPUFREQ_PMGR_SLOT;

/* ADT record layouts of the PMP's fast die-temperature effort (/arm-io/pmp/iop-pmp-nub). */
#define PTD_RANGE_RECORD_SIZE       32u     /* name at +16, 16 bytes */
#define FAST_DIE_CE_RECORD_SIZE     44u     /* name at +28, 16 bytes */
#define FAST_DIE_CE_NAME_OFFSET     28u

typedef struct _APPLE_CPUFREQ_ADT_CPU_NODE {
    const char *NodePtr;
    bool HasCpuId;
    bool HasClusterId;
    bool HasDieId;
    bool HasDieClusterId;
    bool HasReg;
    uint32_t CpuId;
    uint32_t ClusterId;
    uint32_t DieId;
    uint32_t DieClusterId;
    uint32_t Reg;
} APPLE_CPUFREQ_ADT_CPU_NODE;

typedef struct _APPLE_CPUFREQ_PMGR_SCAN {
    const APPLE_CPUFREQ_SOC_PROFILE *Profile;
    uint32_t Die1FirstDomain;
    /* [die 0..1][0: /arm-io* /pmgr, 1: /arm-io* /pmgr-child] */
    APPLE_CPUFREQ_PMGR_SLOT Slots[2][2];
    APPLE_CPUFREQ_ADT_CPU_NODE CurCpu;
    uint64_t LiveCpuMask[APPLE_CPUFREQ_CORE_MAX_DOMAINS];
    const char *CurArmIoNode;
    APPLE_ADT_ARMIO_RANGE CurArmIoRanges[APPLE_ADT_MAX_ARMIO_RANGES];
    uint32_t CurArmIoRangeCount;
    uint64_t EnergyPa[APPLE_CPUFREQ_ENERGY_WINDOWS];
    uint32_t EnergyCount;
    bool HasFastDieEffort;          /* ptd-range lists FAST-DIE-CE */
    const uint8_t *CeMap;           /* fast-die-ctrl-ce-map */
    uint32_t CeMapSize;
} APPLE_CPUFREQ_PMGR_SCAN;

static void
CpuFreqAddEnergyPa(APPLE_CPUFREQ_PMGR_SCAN *Scan, uint64_t Pa)
{
    uint32_t i;

    if (Pa == 0ULL || Scan->EnergyCount >= APPLE_CPUFREQ_ENERGY_WINDOWS)
        return;
    for (i = 0u; i < Scan->EnergyCount; i++) {
        if (Scan->EnergyPa[i] == Pa)
            return;
    }
    Scan->EnergyPa[Scan->EnergyCount++] = Pa;
}

static bool
CpuFreqIsClusterEnergyBase(const APPLE_CPUFREQ_SOC_PROFILE *Profile, uint64_t Pa)
{
    uint32_t d;

    if (Pa == 0ULL || (Pa & 0xFF0000ULL) != 0xE40000ULL || (Pa & 0xFFFFULL) != 0ULL)
        return false;
    for (d = 0u; d < Profile->DomainCount && d < APPLE_CPUFREQ_CORE_MAX_DOMAINS; d++) {
        if (Profile->Domains[d].BasePa != 0ULL &&
            Pa == Profile->Domains[d].BasePa + 0x20000ULL) {
            return true;
        }
    }
    return false;
}

static void
CpuFreqScanPmpNub(
    APPLE_CPUFREQ_PMGR_SCAN *Scan,
    const char *PropName,
    const uint8_t *PropVal,
    uint32_t PropSize)
{
    uint32_t off;

    if (AppleAdtStrEq(PropName, 32u, "fast-die-ctrl-ce-map")) {
        if (Scan->CeMap == NULL) {
            Scan->CeMap = PropVal;
            Scan->CeMapSize = PropSize;
        }
    } else if (AppleAdtStrEq(PropName, 32u, "ptd-range")) {
        for (off = 0u; off + PTD_RANGE_RECORD_SIZE <= PropSize; off += PTD_RANGE_RECORD_SIZE) {
            if (AppleAdtStrEq((const char *)PropVal + off + 16u, 16u, "FAST-DIE-CE"))
                Scan->HasFastDieEffort = true;
        }
    }
}

/* True when Name is Want without its "-sram" ending: the cluster's own supply. */
static bool
IsCoreSupplyOf(const char *Name, const char *Want)
{
    static const char kEnd[] = "-sram";
    uint32_t len = 0u;
    uint32_t i;

    while (len < 32u && Want[len] != '\0')
        len++;
    if (len <= sizeof(kEnd) - 1u || len >= 32u)
        return false;
    len -= (uint32_t)sizeof(kEnd) - 1u;
    for (i = 0u; i < sizeof(kEnd); i++) {
        if (Want[len + i] != kEnd[i])
            return false;
    }
    for (i = 0u; i < len; i++) {
        if (Name[i] != Want[i])
            return false;
    }
    return Name[len] == '\0';
}

static void
CpuFreqCommitAdtCpuNode(APPLE_CPUFREQ_PMGR_SCAN *Scan)
{
    const APPLE_CPUFREQ_ADT_CPU_NODE *cpu = &Scan->CurCpu;
    uint32_t domCount = Scan->Profile->DomainCount;
    uint32_t die1First = Scan->Die1FirstDomain;
    uint32_t die = 0u;
    uint32_t localCluster = 0u;
    uint32_t domIdx = APPLE_CPUFREQ_CORE_MAX_DOMAINS;
    bool haveCluster = false;

    if (cpu->NodePtr == NULL || !cpu->HasCpuId || cpu->CpuId >= 64u) {
        Scan->CurCpu = (APPLE_CPUFREQ_ADT_CPU_NODE){ 0 };
        return;
    }

    /*
     * On live Apple Pro/Max/Ultra ADTs (T6000/T6020/T6031/T6032/T6040/T6041/T6050),
     * iBoot frequently leaves `die-id` and `die-cluster-id` zeroed on every CPU node
     * while populating the real global cluster index in `cluster-id` (0..2 on die 0,
     * 8..10 on die 1) and MPIDR in `reg`. Prefer `cluster-id` first so zeroed
     * placeholder `die-id`/`die-cluster-id` properties never collapse all CPUs into
     * domain 0.
     */
    if (cpu->HasClusterId) {
        if (cpu->ClusterId >= 8u) {
            die = cpu->ClusterId / 8u;
            localCluster = cpu->ClusterId % 8u;
        } else if (cpu->HasDieId && cpu->DieId > 0u) {
            die = cpu->DieId;
            localCluster = cpu->ClusterId;
        } else if (cpu->ClusterId == 0u &&
                   ((cpu->HasDieId && cpu->DieId > 0u) ||
                    (cpu->HasDieClusterId && cpu->DieClusterId > 0u))) {
            die = cpu->HasDieId ? cpu->DieId : 0u;
            localCluster = cpu->HasDieClusterId ? cpu->DieClusterId : 0u;
        } else {
            die = 0u;
            localCluster = cpu->ClusterId;
        }
        haveCluster = true;
    } else if (cpu->HasDieId && cpu->HasDieClusterId &&
               (cpu->DieId > 0u || cpu->DieClusterId > 0u || !cpu->HasReg)) {
        die = cpu->DieId;
        localCluster = cpu->DieClusterId;
        haveCluster = true;
    } else if (cpu->HasReg) {
        die = (cpu->HasDieId && cpu->DieId > 0u) ? cpu->DieId : ((cpu->Reg >> 11) & 0xFu);
        localCluster = (cpu->Reg >> 8) & 0x7u;
        haveCluster = true;
    } else if (cpu->HasDieClusterId) {
        die = cpu->HasDieId ? cpu->DieId : 0u;
        localCluster = cpu->DieClusterId;
        haveCluster = true;
    }

    if (haveCluster) {
        if (die == 0u) {
            if (localCluster < die1First && localCluster < domCount)
                domIdx = localCluster;
        } else if (die == 1u) {
            if (die1First < domCount && die1First + localCluster < domCount)
                domIdx = die1First + localCluster;
        }
    } else {
        /* Fallback only for minimal synthetic ADTs carrying cpu-id without cluster/reg. */
        uint32_t i;
        for (i = 0u; i < domCount && i < APPLE_CPUFREQ_CORE_MAX_DOMAINS; i++) {
            const APPLE_CPUFREQ_DOMAIN_DESC *d = &Scan->Profile->Domains[i];
            if (cpu->CpuId >= d->FirstCpuUid && cpu->CpuId < d->FirstCpuUid + d->Members) {
                domIdx = i;
                break;
            }
        }
    }

    if (domIdx < domCount && domIdx < APPLE_CPUFREQ_CORE_MAX_DOMAINS)
        Scan->LiveCpuMask[domIdx] |= (UINT64_C(1) << cpu->CpuId);

    Scan->CurCpu = (APPLE_CPUFREQ_ADT_CPU_NODE){ 0 };
}

static int
CpuFreqPmgrScanCallback(
    const char *const *path,
    const uint32_t *pathLen,
    uint32_t depth,
    const char *propName,
    const uint8_t *propVal,
    uint32_t propSize,
    uint32_t propRawSize,
    void *userCtx)
{
    APPLE_CPUFREQ_PMGR_SCAN *scan = (APPLE_CPUFREQ_PMGR_SCAN *)userCtx;
    uint32_t slotIdx;
    APPLE_CPUFREQ_PMGR_SLOT *slot;
    uint32_t i;
    (void)propRawSize;

    if (depth == 2u && AppleAdtStrEq(path[1], pathLen[1], "cpus")) {
        if (scan->CurCpu.NodePtr != path[2]) {
            CpuFreqCommitAdtCpuNode(scan);
            scan->CurCpu.NodePtr = path[2];
        }
        if (propSize == 4u) {
            if (AppleAdtStrEq(propName, 32u, "cpu-id")) {
                scan->CurCpu.HasCpuId = true;
                scan->CurCpu.CpuId = AppleAdtRd32(propVal);
            } else if (AppleAdtStrEq(propName, 32u, "cluster-id")) {
                scan->CurCpu.HasClusterId = true;
                scan->CurCpu.ClusterId = AppleAdtRd32(propVal);
            } else if (AppleAdtStrEq(propName, 32u, "die-id")) {
                scan->CurCpu.HasDieId = true;
                scan->CurCpu.DieId = AppleAdtRd32(propVal);
            } else if (AppleAdtStrEq(propName, 32u, "die-cluster-id")) {
                scan->CurCpu.HasDieClusterId = true;
                scan->CurCpu.DieClusterId = AppleAdtRd32(propVal);
            } else if (AppleAdtStrEq(propName, 32u, "reg")) {
                scan->CurCpu.HasReg = true;
                scan->CurCpu.Reg = AppleAdtRd32(propVal);
            }
        } else if (propSize == 8u && AppleAdtStrEq(propName, 32u, "reg")) {
            scan->CurCpu.HasReg = true;
            scan->CurCpu.Reg = AppleAdtRd32(propVal);
        } else if (AppleAdtStrEq(propName, 32u, "cpu-impl-reg")) {
            if (propSize >= 16u) {
                uint64_t base = AppleAdtRd64(propVal);
                uint64_t sz = AppleAdtRd64(propVal + 8u);
                if (base != 0ULL && (base & 0xFFFULL) == 0ULL && sz >= 0x9010ULL)
                    CpuFreqAddEnergyPa(scan, base + 0x9000ULL);
            } else if (propSize == 8u) {
                uint64_t base = AppleAdtRd64(propVal);
                if (base != 0ULL && (base & 0xFFFULL) == 0ULL)
                    CpuFreqAddEnergyPa(scan, base + 0x9000ULL);
            }
        }
        return 1;
    }

    if (scan->CurCpu.NodePtr != NULL)
        CpuFreqCommitAdtCpuNode(scan);

    if (depth == 1u && CpuFreqIsArmIoNode(path[1], pathLen[1])) {
        if (scan->CurArmIoNode != path[1]) {
            scan->CurArmIoNode = path[1];
            scan->CurArmIoRangeCount = 0u;
        }
        if (AppleAdtStrEq(propName, 32u, "ranges") && propSize >= 24u) {
            scan->CurArmIoRangeCount = AppleAdtParseArmIoRanges(
                propVal, propSize, scan->CurArmIoRanges, APPLE_ADT_MAX_ARMIO_RANGES);
        }
        return 1;
    }

    if (depth == 3u && CpuFreqIsArmIoNode(path[1], pathLen[1]) &&
        AppleAdtHasPrefix(path[2], pathLen[2], "pmp") &&
        AppleAdtHasPrefix(path[3], pathLen[3], "iop-pmp")) {
        CpuFreqScanPmpNub(scan, propName, propVal, propSize);
        return 1;
    }
    {
        uint32_t dieIdx = 0u;
        if (depth != 2u || !CpuFreqArmIoDieIndex(path[1], pathLen[1], &dieIdx) || dieIdx >= 2u)
            return 1;
        if (AppleAdtStrEq(path[2], pathLen[2], "pmgr")) {
            slotIdx = 0u;
        } else if (AppleAdtStrEq(path[2], pathLen[2], "pmgr-child")) {
            slotIdx = 1u;
        } else {
            return 1;
        }
        slot = &scan->Slots[dieIdx][slotIdx];
    }

    if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 16u && (propSize % 16u) == 0u &&
        scan->CurArmIoNode == path[1] && scan->CurArmIoRangeCount > 0u) {
        uint32_t off;
        for (off = 0u; off + 16u <= propSize; off += 16u) {
            uint64_t bus = AppleAdtRd64(propVal + off);
            uint64_t sz = AppleAdtRd64(propVal + off + 8u);
            uint64_t pa;
            if (sz < 0x8010ULL)
                continue;
            pa = AppleAdtTranslateArmIoAddr(
                scan->CurArmIoRanges, scan->CurArmIoRangeCount, bus, sz);
            if (CpuFreqIsClusterEnergyBase(scan->Profile, pa))
                CpuFreqAddEnergyPa(scan, pa + 0x8000ULL);
        }
        return 1;
    }

    if (AppleAdtStrEq(propName, 32u, "cpu-perf-state0-index")) {
        if (!slot->HasState0) {
            if (propSize != 4u) {
                slot->State0Invalid = true;
            } else {
                uint32_t v = AppleAdtRd32(propVal);
                if (v == 0u || v >= 16u) {
                    slot->State0Invalid = true;
                } else {
                    slot->HasState0 = true;
                    slot->State0 = v;
                }
            }
        }
        return 1;
    }

    for (i = 0u; i < scan->Profile->DomainCount && i < APPLE_CPUFREQ_CORE_MAX_DOMAINS; i++) {
        const char *want = scan->Profile->Domains[i].AdtOppPropName;
        if (want != NULL && slot->OppVal[i] == NULL && AppleAdtStrEq(propName, 32u, want)) {
            slot->OppVal[i] = propVal;
            slot->OppSize[i] = propSize;
        } else if (want != NULL && slot->VoltVal[i] == NULL && IsCoreSupplyOf(propName, want)) {
            slot->VoltVal[i] = propVal;
            slot->VoltSize[i] = propSize;
        }
    }
    return 1;
}

static bool
ApplyAdtOppToDomain(
    APPLE_CPUFREQ_DOMAIN_DESC *Desc,
    uint32_t StateMhzOut[APPLE_CPUFREQ_CORE_MAX_STATES],
    const APPLE_CPUFREQ_PMGR_SLOT *Slot,
    uint32_t DomainIdx)
{
    const uint8_t *val = Slot->OppVal[DomainIdx];
    uint32_t size = Slot->OppSize[DomainIdx];
    uint32_t count;
    uint32_t state0;
    uint32_t firstRaw;
    bool isHz;
    uint32_t decoded[APPLE_CPUFREQ_CORE_MAX_STATES];
    uint32_t peakMhz = 0u;
    uint32_t adtMaxState;
    uint32_t effMin;
    uint32_t effMax;
    uint32_t effTurboMax;
    uint32_t loadMax;
    uint32_t skipMask = 0u;
    uint32_t i;

    if (val == NULL || size < 16u || (size % 8u) != 0u)
        return false;
    if (Slot->State0Invalid)
        return false;

    count = size / 8u;
    if (count < 2u || count >= APPLE_CPUFREQ_CORE_MAX_STATES)
        return false;

    state0 = Slot->HasState0 ? Slot->State0 : Desc->AdtState0Default;
    if (state0 == 0u || state0 >= APPLE_CPUFREQ_CORE_MAX_STATES)
        return false;

    firstRaw = AppleAdtRd32(val);
    if (firstRaw == 0u)
        return false;
    /* A CPU runs between 100 MHz and 10 GHz: kHz values are <= 10^7, Hz values > 10^7. */
    isHz = (firstRaw > 10000000u);

    for (i = 0u; i < count; i++) {
        uint32_t raw = AppleAdtRd32(val + i * 8u);
        uint32_t mhz;

        if (isHz) {
            if (raw < 100000000u)
                return false;
            mhz = (raw + 500000u) / 1000000u;
        } else {
            if (raw < 100000u || raw > 10000000u)
                return false;
            mhz = (raw + 500u) / 1000u;
        }
        if (mhz < 100u || mhz > 10000u)
            return false;
        /* Allow small real dominated dips (e.g. T8142 P19 4416 <= P18 4428),
         * but reject wildly corrupt drops. */
        if (i > 0u && mhz < (peakMhz / 2u))
            return false;
        if (mhz > peakMhz)
            peakMhz = mhz;
        decoded[i] = mhz;
    }

    adtMaxState = state0 + count - 1u;
    if (adtMaxState >= APPLE_CPUFREQ_CORE_MAX_STATES)
        adtMaxState = APPLE_CPUFREQ_CORE_MAX_STATES - 1u;

    effMin = Desc->MinState;
    if (effMin < state0)
        effMin = state0;
    effMax = (adtMaxState < Desc->MaxState) ? adtMaxState : Desc->MaxState;
    if (effMax < effMin)
        return false;

    effTurboMax = 0u;
    if (Desc->TurboMaxState > Desc->MaxState) {
        effTurboMax = (adtMaxState < Desc->TurboMaxState) ? adtMaxState : Desc->TurboMaxState;
        if (effTurboMax <= effMax)
            effTurboMax = 0u;
    }
    loadMax = (effTurboMax > effMax) ? effTurboMax : effMax;

    for (i = 0u; i < count && (state0 + i) <= loadMax; i++)
        StateMhzOut[state0 + i] = decoded[i];

    peakMhz = 0u;
    for (i = effMin; i <= loadMax; i++) {
        uint32_t mhz = StateMhzOut[i];
        if (mhz <= peakMhz) {
            skipMask |= (1u << i);
        } else {
            peakMhz = mhz;
        }
    }
    while (effTurboMax > effMax && (skipMask & (1u << effTurboMax)) != 0u) {
        skipMask &= ~(1u << effTurboMax);
        effTurboMax--;
    }
    if (effTurboMax <= effMax)
        effTurboMax = 0u;
    while (effMax > effMin && (skipMask & (1u << effMax)) != 0u) {
        skipMask &= ~(1u << effMax);
        effMax--;
    }
    loadMax = (effTurboMax > effMax) ? effTurboMax : effMax;

    Desc->MinState = effMin;
    Desc->MaxState = effMax;
    Desc->TurboMaxState = effTurboMax;
    if (Desc->UnmanagedMaxState > effMax)
        Desc->UnmanagedMaxState = effMax;
    Desc->StateTableLen = loadMax + 1u;
    Desc->SkipStateMask = skipMask;

    if (Desc->LowestNonlinearState < effMin)
        Desc->LowestNonlinearState = effMin;
    if (Desc->LowestNonlinearState > effMax)
        Desc->LowestNonlinearState = effMax;
    while (Desc->LowestNonlinearState < effMax &&
           (skipMask & (1u << Desc->LowestNonlinearState)) != 0u) {
        Desc->LowestNonlinearState++;
    }

    for (i = 0u; i < 4u; i++) {
        uint32_t t = Desc->ThermalMaxState[i];
        if (t > effMax)
            t = effMax;
        if (t < effMin)
            t = effMin;
        while (t > effMin && (skipMask & (1u << t)) != 0u)
            t--;
        Desc->ThermalMaxState[i] = t;
    }
    return true;
}

/*
 * Match an ADT fast-die-ctrl-ce-map cluster name (e.g. "EACC", "PACC0", "PACC1",
 * "PACC_ANE", "MACC0", "MACC1") against a profile domain name ("ECPU0", "PCPU0",
 * "PCPU1", "MCPU0", "MCPU1"). Prevents lane/cluster inversion (FD-3).
 */
static bool
FastDieCeMatchesDomain(const uint8_t Name[16], const APPLE_CPUFREQ_DOMAIN_DESC *Dom)
{
    char kind;
    char domDigit = '\0';
    size_t k;

    if (Dom == NULL || Dom->Name == NULL || Dom->Name[0] == '\0')
        return false;
    kind = Dom->Name[0];
    if (kind != 'E' && kind != 'P' && kind != 'M')
        return false;
    if (Name[0] != (uint8_t)kind || Name[1] != 'A' || Name[2] != 'C' || Name[3] != 'C')
        return false;
    for (k = 0u; Dom->Name[k] != '\0'; k++) {
        if (Dom->Name[k] >= '0' && Dom->Name[k] <= '9')
            domDigit = Dom->Name[k];
    }
    if (Name[4] >= '0' && Name[4] <= '9')
        return domDigit != '\0' && (char)Name[4] == domDigit;
    if (Name[4] == '\0' || Name[4] == '_')
        return domDigit == '\0' || domDigit == '0';
    return false;
}

/* Fill Out->FastDie, or leave it absent (FD-3, FD-4). Runs after the OPP ladders are resolved. */
static void
ResolveFastDie(
    APPLE_CPUFREQ_RESOLVED_PROFILE *Out,
    const APPLE_CPUFREQ_PMGR_SCAN *Scan,
    const APPLE_CPUFREQ_PMGR_SLOT *const ChosenSlots[APPLE_CPUFREQ_CORE_MAX_DOMAINS])
{
    const APPLE_CPUFREQ_SOC_PROFILE *prof = &Out->Profile;
    APPLE_CPUFREQ_FAST_DIE *fd = &Out->FastDie;
    uint32_t i;
    uint32_t s;

    _Static_assert(APPLE_CPUFREQ_FAST_DIE_MAX_LANES == APPLE_CPUFREQ_CORE_MAX_DOMAINS,
                   "FastDie lane table must match domain table size");

    if (!Scan->HasFastDieEffort || prof->DomainCount == 0u ||
        prof->DomainCount > APPLE_CPUFREQ_FAST_DIE_MAX_LANES ||
        Out->AdtOppDomainMask != (1u << prof->DomainCount) - 1u)
        return;

    /* One lane per domain, in the same order (EACC/PACC0/PACC1/PACC_ANE/MACC0/MACC1). */
    if (Scan->CeMap == NULL ||
        Scan->CeMapSize != prof->DomainCount * FAST_DIE_CE_RECORD_SIZE)
        return;
    for (i = 0u; i < prof->DomainCount; i++) {
        const uint8_t *name = Scan->CeMap + i * FAST_DIE_CE_RECORD_SIZE + FAST_DIE_CE_NAME_OFFSET;
        if (!FastDieCeMatchesDomain(name, &prof->Domains[i]))
            return;
    }

    for (i = 0u; i < prof->DomainCount; i++) {
        const APPLE_CPUFREQ_DOMAIN_DESC *d = &prof->Domains[i];
        const APPLE_CPUFREQ_PMGR_SLOT *slot = ChosenSlots[i];
        uint32_t state0;

        if (slot == NULL)
            return;
        state0 = slot->HasState0 ? slot->State0 : d->AdtState0Default;

        if (slot->VoltVal[i] != NULL) {
            /* Same rows as the OPP table; the second word is the supply in mV. */
            if (slot->VoltSize[i] != slot->OppSize[i])
                return;
            for (s = d->MinState; s <= d->MaxState; s++) {
                uint32_t mv = AppleAdtRd32(slot->VoltVal[i] + (s - state0) * 8u + 4u);

                if (mv < 300u || mv > 2000u || Out->StateMhzStorage[i][s] == 0u)
                    return;
                fd->StatePower[i][s] = (uint64_t)Out->StateMhzStorage[i][s] * mv * mv;
            }
        } else {
            /* When core supply table is absent (e.g. T6050 voltage-states22/23),
             * use frequency as monotonic power proxy (matching Linux apple-soc-cpufreq.c). */
            for (s = d->MinState; s <= d->MaxState; s++) {
                uint32_t mhz = Out->StateMhzStorage[i][s];

                if (mhz == 0u)
                    return;
                fd->StatePower[i][s] = (uint64_t)mhz;
            }
        }
    }

    fd->Present = true;
}

bool
AppleCpuFreqResolveProfileFromAdt(
    uint32_t ChipId,
    const uint8_t *AdtBuf,
    uint32_t AdtSize,
    APPLE_CPUFREQ_RESOLVED_PROFILE *Out)
{
    const APPLE_CPUFREQ_SOC_PROFILE *base;
    uint8_t *rawOut;
    size_t k;
    uint32_t i;

    if (Out == NULL)
        return false;

    rawOut = (uint8_t *)Out;
    for (k = 0u; k < sizeof(*Out); k++)
        rawOut[k] = 0u;

    base = AppleCpuFreqProfileForChipId(ChipId);
    if (base == NULL || base->DomainCount == 0u ||
        base->DomainCount > APPLE_CPUFREQ_CORE_MAX_DOMAINS) {
        return false;
    }

    Out->Profile = *base;
    for (i = 0u; i < Out->Profile.DomainCount; i++) {
        APPLE_CPUFREQ_DOMAIN_DESC *d = &Out->Profile.Domains[i];
        uint32_t copyLen = d->StateTableLen;
        uint32_t s;

        if (copyLen > APPLE_CPUFREQ_CORE_MAX_STATES)
            copyLen = APPLE_CPUFREQ_CORE_MAX_STATES;
        for (s = 0u; s < copyLen; s++)
            Out->StateMhzStorage[i][s] = (d->StateMhz != NULL) ? d->StateMhz[s] : 0u;
        d->StateMhz = Out->StateMhzStorage[i];
        d->StateTableLen = copyLen;
        Out->LiveDomainMembers[i] = d->Members;
    }

    if (AdtBuf != NULL && AdtSize >= 64u) {
        APPLE_CPUFREQ_PMGR_SCAN scan;
        uint8_t *rawScan = (uint8_t *)&scan;
        for (k = 0u; k < sizeof(scan); k++)
            rawScan[k] = 0u;
        scan.Profile = &Out->Profile;
        scan.Die1FirstDomain = CpuFreqDie1FirstDomain(&Out->Profile);

        if (AppleAdtWalkProps(AdtBuf, AdtSize, CpuFreqPmgrScanCallback, &scan)) {
            const APPLE_CPUFREQ_PMGR_SLOT *chosenSlots[APPLE_CPUFREQ_CORE_MAX_DOMAINS] = { NULL };
            CpuFreqCommitAdtCpuNode(&scan);
            for (i = 0u; i < Out->Profile.DomainCount; i++) {
                const APPLE_CPUFREQ_PMGR_SLOT *candidates[4];
                uint32_t candCount = 0u;
                uint32_t c;
                uint64_t liveMask = scan.LiveCpuMask[i];
                uint32_t liveCount = 0u;
                while (liveMask != 0u) {
                    liveCount += (uint32_t)(liveMask & 1u);
                    liveMask >>= 1u;
                }
                if (liveCount > 0u && liveCount <= Out->Profile.Domains[i].Members)
                    Out->LiveDomainMembers[i] = liveCount;
                /* Die 1 prefers /arm-io1/pmgr* when valid and falls back to /arm-io0/pmgr*. */
                if (i >= scan.Die1FirstDomain) {
                    if (scan.Slots[1][0].OppVal[i] != NULL)
                        candidates[candCount++] = &scan.Slots[1][0];
                    if (scan.Slots[1][1].OppVal[i] != NULL)
                        candidates[candCount++] = &scan.Slots[1][1];
                }
                if (scan.Slots[0][0].OppVal[i] != NULL)
                    candidates[candCount++] = &scan.Slots[0][0];
                if (scan.Slots[0][1].OppVal[i] != NULL)
                    candidates[candCount++] = &scan.Slots[0][1];
                for (c = 0u; c < candCount; c++) {
                    if (ApplyAdtOppToDomain(&Out->Profile.Domains[i],
                                            Out->StateMhzStorage[i],
                                            candidates[c], i)) {
                        chosenSlots[i] = candidates[c];
                        Out->AdtOppDomainMask |= (1u << i);
                        break;
                    }
                }
            }
            ResolveFastDie(Out, &scan, chosenSlots);
            if (scan.EnergyCount > 0u) {
                Out->Energy.PjPerTick = Out->Profile.EnergyPjPerTick;
                for (i = 0u; i < scan.EnergyCount && i < APPLE_CPUFREQ_ENERGY_WINDOWS; i++)
                    Out->Energy.Pa[i] = scan.EnergyPa[i];
                Out->EnergyPresent = true;
                Out->Profile.Energy = &Out->Energy;
            }
        }
        Out->MemoryFloorPresent = AppleCpuFreqResolvePmcFromAdt(
            ChipId, AdtBuf, AdtSize, &Out->MemoryFloor);
        if (Out->MemoryFloorPresent)
            Out->Profile.MemoryFloor = &Out->MemoryFloor;
    }

    return true;
}

typedef struct _APPLE_CPUFREQ_PMC_SCAN {
    APPLE_ADT_ARMIO_RANGE Ranges[APPLE_ADT_MAX_ARMIO_RANGES];
    uint32_t RangeCount;
    const uint8_t *Disp0Reg;
    uint32_t Disp0RegSize;
    const uint8_t *DispExt0Reg;
    uint32_t DispExt0RegSize;
    bool HasClpcIdx;
    bool HasPmpIdx;
    bool HasApIdx;
    bool Invalid;
    uint32_t ClpcIdx;
    uint32_t PmpIdx;
    uint32_t ApIdx;
    uint32_t Agents;
    uint32_t Rails;
} APPLE_CPUFREQ_PMC_SCAN;

static int
PmcAdtCallback(
    const char *const *path,
    const uint32_t *pathLen,
    uint32_t depth,
    const char *propName,
    const uint8_t *propVal,
    uint32_t propSize,
    uint32_t propRawSize,
    void *userCtx)
{
    APPLE_CPUFREQ_PMC_SCAN *s = (APPLE_CPUFREQ_PMC_SCAN *)userCtx;
    (void)propRawSize;

    if (depth == 1u && CpuFreqIsArmIoNode(path[1], pathLen[1])) {
        if (s->RangeCount == 0u && AppleAdtStrEq(propName, 32u, "ranges") && propSize >= 24u) {
            s->RangeCount = AppleAdtParseArmIoRanges(
                propVal, propSize, s->Ranges, APPLE_ADT_MAX_ARMIO_RANGES);
        }
        return 1;
    }

    if (depth != 2u || !CpuFreqIsArmIoNode(path[1], pathLen[1]))
        return 1;

    if (AppleAdtStrEq(path[2], pathLen[2], "disp0")) {
        if (s->Disp0Reg == NULL && AppleAdtStrEq(propName, 32u, "reg")) {
            s->Disp0Reg = propVal;
            s->Disp0RegSize = propSize;
        }
        return 1;
    }
    if (AppleAdtStrEq(path[2], pathLen[2], "dispext0")) {
        if (s->DispExt0Reg == NULL && AppleAdtStrEq(propName, 32u, "reg")) {
            s->DispExt0Reg = propVal;
            s->DispExt0RegSize = propSize;
        }
        return 1;
    }
    if (AppleAdtStrEq(path[2], pathLen[2], "pmgr") ||
        AppleAdtStrEq(path[2], pathLen[2], "pmgr-child")) {
        if (AppleAdtStrEq(propName, 32u, "clpc-voter-agent-idx")) {
            if (propSize != 4u)
                s->Invalid = true;
            else if (!s->HasClpcIdx) {
                s->ClpcIdx = AppleAdtRd32(propVal);
                s->HasClpcIdx = true;
            }
        } else if (AppleAdtStrEq(propName, 32u, "pmp-voter-agent-idx")) {
            if (propSize != 4u)
                s->Invalid = true;
            else if (!s->HasPmpIdx) {
                s->PmpIdx = AppleAdtRd32(propVal);
                s->HasPmpIdx = true;
            }
        } else if (AppleAdtStrEq(propName, 32u, "ap-voter-agent-idx")) {
            if (propSize != 4u)
                s->Invalid = true;
            else if (!s->HasApIdx) {
                s->ApIdx = AppleAdtRd32(propVal);
                s->HasApIdx = true;
            }
        } else if (AppleAdtStrEq(propName, 32u, "voter-agent")) {
            if (propSize == 0u || (propSize % 24u) != 0u)
                s->Invalid = true;
            else if (s->Agents == 0u)
                s->Agents = propSize / 24u;
        } else if (AppleAdtStrEq(propName, 32u, "voter-rail-data")) {
            if (propSize == 0u || (propSize % 24u) != 0u)
                s->Invalid = true;
            else if (s->Rails == 0u)
                s->Rails = propSize / 24u;
        }
    }
    return 1;
}

bool
AppleCpuFreqResolvePmcFromAdt(
    uint32_t ChipId,
    const uint8_t *AdtBuf,
    uint32_t AdtSize,
    APPLE_MEMORY_FLOOR_DESC *Out)
{
    APPLE_MEMORY_FLOOR_DESC desc;
    APPLE_CPUFREQ_PMC_SCAN scan;
    const uint8_t *dispReg;
    uint32_t dispRegSize;
    uint64_t busAddr;
    uint64_t winSize;
    uint64_t votersPa;
    uint64_t railsOff;
    uint32_t votersBytes;
    uint32_t staticAgents;
    uint8_t *raw;
    size_t k;
    uint32_t i;

    if (Out == NULL)
        return false;
    raw = (uint8_t *)Out;
    for (k = 0u; k < sizeof(*Out); k++)
        raw[k] = 0u;
    if (AdtBuf == NULL || AdtSize < 64u)
        return false;
    if (!AppleMemoryFloorPolicyForChipId(ChipId, &desc))
        return false;

    raw = (uint8_t *)&scan;
    for (k = 0u; k < sizeof(scan); k++)
        raw[k] = 0u;
    if (!AppleAdtWalkProps(AdtBuf, AdtSize, PmcAdtCallback, &scan))
        return false;
    if (scan.Invalid || !scan.HasClpcIdx ||
        scan.Agents == 0u || scan.Agents > APPLE_MEMORY_FLOOR_MAX_AGENTS ||
        scan.Rails < (uint32_t)AppleMemoryFloorRails ||
        scan.Rails > APPLE_MEMORY_FLOOR_MAX_RAILS) {
        return false;
    }
    if (scan.ClpcIdx >= scan.Agents ||
        (scan.HasPmpIdx && scan.PmpIdx >= scan.Agents) ||
        (scan.HasApIdx && scan.ApIdx >= scan.Agents)) {
        return false;
    }

    dispReg = (scan.Disp0Reg != NULL && scan.Disp0RegSize >= 16u) ? scan.Disp0Reg : scan.DispExt0Reg;
    dispRegSize = (scan.Disp0Reg != NULL && scan.Disp0RegSize >= 16u) ? scan.Disp0RegSize : scan.DispExt0RegSize;
    if (dispReg == NULL || dispRegSize < 16u || (dispRegSize % 16u) != 0u)
        return false;

    busAddr = AppleAdtRd64(dispReg + dispRegSize - 16u);
    winSize = AppleAdtRd64(dispReg + dispRegSize - 8u);
    if (winSize < 0x10000ULL || (winSize & 0xFFFULL) != 0ULL)
        return false;

    votersPa = AppleAdtTranslateArmIoAddr(scan.Ranges, scan.RangeCount, busAddr, winSize);
    if (votersPa == 0ULL || (votersPa & 0x3FFFULL) != 0ULL)
        return false;

    railsOff = (winSize == 0xBC000ULL) ? 0xAA000ULL : (winSize - 0xE000ULL);
    votersBytes = scan.Agents * desc.AgentStride;
    if (votersBytes == 0u || railsOff < (uint64_t)votersBytes ||
        railsOff + (uint64_t)desc.RailsBytes > winSize) {
        return false;
    }

    staticAgents = (1u << scan.ClpcIdx);
    if (scan.HasPmpIdx)
        staticAgents |= (1u << scan.PmpIdx);
    if (scan.HasApIdx)
        staticAgents |= (1u << scan.ApIdx);

    desc.VotersPa = votersPa;
    desc.VotersBytes = votersBytes;
    desc.RailsPa = votersPa + railsOff;
    desc.Agents = scan.Agents;
    desc.Rails = scan.Rails;
    desc.StaticAgents = staticAgents;
    desc.OwnAgent = scan.ClpcIdx;
    desc.PmpAgent = scan.HasPmpIdx ? scan.PmpIdx : 0u;
    desc.ApAgent = scan.HasApIdx ? scan.ApIdx : 0u;

    /* Clamp DCS demand entries to the SoC's DcsMax ceiling. */
    if (desc.DcsMax > 0u) {
        for (i = 0u; i < APPLE_MEMORY_FLOOR_LEVELS; i++) {
            if (desc.Cpu[AppleMemoryFloorDcs][i] > desc.DcsMax)
                desc.Cpu[AppleMemoryFloorDcs][i] = desc.DcsMax;
            if (desc.SlowCpu[AppleMemoryFloorDcs][i] > desc.DcsMax)
                desc.SlowCpu[AppleMemoryFloorDcs][i] = desc.DcsMax;
            if (desc.Gpu[AppleMemoryFloorDcs][i] > desc.DcsMax)
                desc.Gpu[AppleMemoryFloorDcs][i] = desc.DcsMax;
        }
        if (desc.Ane[AppleMemoryFloorDcs] > desc.DcsMax)
            desc.Ane[AppleMemoryFloorDcs] = desc.DcsMax;
    }

    *Out = desc;
    return true;
}

static int
SocGateRolesAdtCallback(
    const char *const *path,
    const uint32_t *pathLen,
    uint32_t depth,
    const char *propName,
    const uint8_t *propVal,
    uint32_t propSize,
    uint32_t propRawSize,
    void *userCtx)
{
    static const char *const kRoleNames[] = APPLE_SOC_ROLE_ADT_NAMES;
    uint64_t *present = (uint64_t *)userCtx;
    uint32_t r;

    _Static_assert(sizeof(kRoleNames) / sizeof(kRoleNames[0]) == APPLE_SOC_ROLE_COUNT,
                   "APPLE_SOC_ROLE_ADT_NAMES must match APPLE_SOC_ROLE_COUNT");

    (void)propName;
    (void)propVal;
    (void)propSize;
    (void)propRawSize;
    if (depth != 2u || !CpuFreqIsArmIoNode(path[1], pathLen[1]))
        return 1;
    for (r = 0u; r < APPLE_SOC_ROLE_COUNT; r++) {
        if (AppleAdtStrEq(path[2], pathLen[2], kRoleNames[r]))
            *present |= APPLE_SOC_ROLE_BIT(r);
    }
    return 1;
}

uint64_t
AppleCpuFreqScanSocGateRolesFromAdt(const uint8_t *AdtBuf, uint32_t AdtSize)
{
    uint64_t present = 0ull;

    if (AdtBuf == NULL || AdtSize < 64u)
        return 0ull;
    (void)AppleAdtWalkProps(AdtBuf, AdtSize, SocGateRolesAdtCallback, &present);
    return present;
}

uint32_t
AppleCpuFreqDecodeLpmPowerTargetMw(uint32_t Raw)
{
    const uint32_t mw = (uint32_t)(((uint64_t)Raw * 1000u) >> 24);

    return (mw >= 1000u && mw <= 100000u) ? mw : 0u;
}

typedef struct _APPLE_CPUFREQ_CLPC_QUERY {
    uint32_t Mhz;
    uint32_t TargetMw;
    bool FoundMhz;
    bool FoundTarget;
} APPLE_CPUFREQ_CLPC_QUERY;

static int
ClpcLpmAdtCallback(
    const char *const *path,
    const uint32_t *pathLen,
    uint32_t depth,
    const char *propName,
    const uint8_t *propVal,
    uint32_t propSize,
    uint32_t propRawSize,
    void *userCtx)
{
    APPLE_CPUFREQ_CLPC_QUERY *q = (APPLE_CPUFREQ_CLPC_QUERY *)userCtx;
    (void)propRawSize;

    if (depth == 3u && propSize >= 4u &&
        CpuFreqIsArmIoNode(path[1], pathLen[1]) &&
        AppleAdtHasPrefix(path[2], pathLen[2], "pmgr") &&
        AppleAdtStrEq(path[3], pathLen[3], "clpc")) {
        if (!q->FoundMhz && AppleAdtStrEq(propName, 32u, "cpu-low-power-frequency-max")) {
            uint32_t mhz = AppleAdtRd32(propVal);
            if (mhz >= 300u && mhz < 100000u) {
                q->Mhz = mhz;
                q->FoundMhz = true;
            }
        } else if (!q->FoundTarget && AppleAdtStrEq(propName, 32u, "pkg-lpm-power-target")) {
            uint32_t mw = AppleCpuFreqDecodeLpmPowerTargetMw(AppleAdtRd32(propVal));
            if (mw != 0u) {
                q->TargetMw = mw;
                q->FoundTarget = true;
            }
        }
        if (q->FoundMhz && q->FoundTarget)
            return 0;
    }
    return 1;
}

void
AppleCpuFreqReadClpcLpmFromAdt(
    const uint8_t *AdtBuf,
    uint32_t AdtSize,
    uint32_t *OutMhz,
    uint32_t *OutTargetMw)
{
    APPLE_CPUFREQ_CLPC_QUERY q = { 0u, 0u, false, false };

    if (OutMhz != NULL)
        *OutMhz = 0u;
    if (OutTargetMw != NULL)
        *OutTargetMw = 0u;
    if (AdtBuf == NULL || AdtSize < 64u)
        return;

    (void)AppleAdtWalkProps(AdtBuf, AdtSize, ClpcLpmAdtCallback, &q);
    if (OutMhz != NULL && q.FoundMhz)
        *OutMhz = q.Mhz;
    if (OutTargetMw != NULL && q.FoundTarget)
        *OutTargetMw = q.TargetMw;
}

void
AppleCpuFreqComputeLpmMaxStates(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    uint32_t CeilingMhz,
    uint32_t OutLpmMaxState[APPLE_CPUFREQ_CORE_MAX_DOMAINS])
{
    uint32_t i;

    if (OutLpmMaxState == NULL)
        return;
    for (i = 0u; i < APPLE_CPUFREQ_CORE_MAX_DOMAINS; i++)
        OutLpmMaxState[i] = 0u;
    if (Profile == NULL)
        return;

    for (i = 0u; i < Profile->DomainCount && i < APPLE_CPUFREQ_CORE_MAX_DOMAINS; i++) {
        const APPLE_CPUFREQ_DOMAIN_DESC *d = &Profile->Domains[i];
        uint32_t top = AppleCpuFreqStateMhz(Profile, i, d->MaxState);
        uint32_t s;

        OutLpmMaxState[i] = d->MaxState;
        if (CeilingMhz == 0u || top == 0u || CeilingMhz >= top)
            continue;
        for (s = d->MaxState; s > d->MinState; s--) {
            if (s < 32u && (d->SkipStateMask & (1u << s)) != 0u)
                continue;
            if (AppleCpuFreqStateMhz(Profile, i, s) <= CeilingMhz)
                break;
        }
        OutLpmMaxState[i] = s;
    }
}

APPLE_CPUFREQ_HIBER_STATE
AppleCpuFreqDecodeAuroraHibernation(
    bool Found,
    const uint8_t *Data,
    uint32_t Size)
{
    uint32_t val;

    if (!Found || Data == NULL || Size != 4u)
        return AppleCpuFreqHiberUnknown;
    val = AppleAdtRd32(Data);
    if (val == 1u)
        return AppleCpuFreqHiberReady;
    if (val == 0u)
        return AppleCpuFreqHiberUnsupported;
    return AppleCpuFreqHiberUnknown;
}

bool
AppleCpuFreqEnableTurboStates(APPLE_CPUFREQ_RESOLVED_PROFILE *Resolved)
{
    uint32_t i;
    bool unlocked = false;

    if (Resolved == NULL)
        return false;
    if (Resolved->Profile.Thermal.DieSmcKeyCount == 0u ||
        Resolved->Profile.Thermal.DieSmcKeys == NULL) {
        return false;
    }

    for (i = 0u; i < Resolved->Profile.DomainCount && i < APPLE_CPUFREQ_CORE_MAX_DOMAINS; i++) {
        APPLE_CPUFREQ_DOMAIN_DESC *d = &Resolved->Profile.Domains[i];
        uint32_t target = d->TurboMaxState;

        if (target <= d->MaxState || target >= d->StateTableLen ||
            target >= APPLE_CPUFREQ_CORE_MAX_STATES) {
            continue;
        }
        /* M1-gen DESIRED2[15:12] is 4 bits wide (max state 15). */
        if (Resolved->Profile.HasDesired2 && target > 15u)
            target = 15u;
        while (target > d->MaxState && target < 32u &&
               (d->SkipStateMask & (1u << target)) != 0u) {
            target--;
        }
        if (target <= d->MaxState || d->StateMhz == NULL || d->StateMhz[target] == 0u)
            continue;

        if (d->UnmanagedMaxState == 0u || d->UnmanagedMaxState > d->MaxState)
            d->UnmanagedMaxState = d->MaxState;
        d->MaxState = target;
        d->ThermalMaxState[AppleCpuFreqThermalNormal] = target;
        unlocked = true;
    }
    return unlocked;
}

uint32_t
AppleCpuFreqDomainUnmanagedCap(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    uint32_t Domain)
{
    const APPLE_CPUFREQ_DOMAIN_DESC *d;

    if (Profile == NULL || Domain >= Profile->DomainCount)
        return 0u;
    d = &Profile->Domains[Domain];
    if (d->UnmanagedMaxState >= d->MinState && d->UnmanagedMaxState <= d->MaxState)
        return d->UnmanagedMaxState;
    return d->MaxState;
}

uint32_t
AppleCpuFreqDomainCooldownCap(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    uint32_t Domain)
{
    const APPLE_CPUFREQ_DOMAIN_DESC *d;
    uint32_t state;

    if (Profile == NULL || Domain >= Profile->DomainCount)
        return 0u;
    d = &Profile->Domains[Domain];
    for (state = d->MinState > 2u ? d->MinState : 2u; state < d->MaxState; state++) {
        if (state >= 32u || (d->SkipStateMask & (1u << state)) == 0u)
            return state;
    }
    return d->MaxState;
}

uint32_t
AppleCpuFreqDomainIpcWeightPermille(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    uint32_t Domain)
{
    uint32_t w;

    if (Profile == NULL || Domain >= Profile->DomainCount)
        return APPLE_CPUFREQ_IPC_WEIGHT_BASE;
    w = Profile->Domains[Domain].IpcWeightPermille;
    if (w == 0u || w > APPLE_CPUFREQ_IPC_WEIGHT_BASE)
        return APPLE_CPUFREQ_IPC_WEIGHT_BASE;
    return w;
}

uint32_t
AppleCpuFreqStatePerf(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    uint32_t Domain,
    uint32_t State)
{
    uint32_t mhz = AppleCpuFreqStateMhz(Profile, Domain, State);
    uint32_t weight;
    uint64_t scaled;

    if (mhz == 0u)
        return 0u;
    weight = AppleCpuFreqDomainIpcWeightPermille(Profile, Domain);
    if (weight == APPLE_CPUFREQ_IPC_WEIGHT_BASE)
        return mhz;
    scaled = ((uint64_t)mhz * (uint64_t)weight + (APPLE_CPUFREQ_IPC_WEIGHT_BASE / 2u)) /
             APPLE_CPUFREQ_IPC_WEIGHT_BASE;
    return (scaled == 0u) ? 1u : (uint32_t)scaled;
}

bool
AppleCpuFreqQueryPerfCaps(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    uint32_t Domain,
    APPLE_CPUFREQ_PERF_CAPS *OutCaps)
{
    const APPLE_CPUFREQ_DOMAIN_DESC *d;
    uint32_t lo, lnl, hi;

    if (Profile == NULL || OutCaps == NULL || Domain >= Profile->DomainCount)
        return false;
    d = &Profile->Domains[Domain];
    lo = AppleCpuFreqStatePerf(Profile, Domain, d->MinState);
    lnl = AppleCpuFreqStatePerf(Profile, Domain, d->LowestNonlinearState);
    hi = AppleCpuFreqStatePerf(Profile, Domain, d->MaxState);
    if (lo == 0u || hi == 0u)
        return false;
    if (hi < lo)
        hi = lo;
    if (lnl < lo)
        lnl = lo;
    if (lnl > hi)
        lnl = hi;

    OutCaps->LowestPerformance = lo;
    OutCaps->LowestNonlinearPerformance = lnl;
    OutCaps->NominalPerformance = hi;
    OutCaps->HighestPerformance = hi;
    return true;
}

uint32_t
AppleCpuFreqPerfToNearestState(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    uint32_t Domain,
    uint32_t Perf)
{
    const APPLE_CPUFREQ_DOMAIN_DESC *d;
    uint32_t lo, hi, bestState, bestDist, bestPerf, s;

    if (Profile == NULL || Domain >= Profile->DomainCount)
        return 0u;
    d = &Profile->Domains[Domain];
    lo = d->MinState;
    hi = d->MaxState;
    if (lo == 0u || hi < lo)
        return 0u;
    if (Perf <= AppleCpuFreqStatePerf(Profile, Domain, lo))
        return lo;
    if (Perf >= AppleCpuFreqStatePerf(Profile, Domain, hi))
        return hi;

    bestState = lo;
    bestDist = UINT32_MAX;
    bestPerf = 0u;
    for (s = lo; s <= hi; s++) {
        uint32_t curPerf;
        uint32_t dist;

        if (s < 32u && (d->SkipStateMask & (1u << s)) != 0u)
            continue;
        curPerf = AppleCpuFreqStatePerf(Profile, Domain, s);
        dist = (curPerf >= Perf) ? (curPerf - Perf) : (Perf - curPerf);
        if (dist < bestDist || (dist == bestDist && curPerf > bestPerf)) {
            bestDist = dist;
            bestPerf = curPerf;
            bestState = s;
        }
    }
    return bestState;
}

uint32_t
AppleCpuFreqTransitionTimeoutUs(const APPLE_CPUFREQ_SOC_PROFILE *Profile)
{
    if (Profile != NULL && Profile->TransitionTimeoutUs != 0u)
        return Profile->TransitionTimeoutUs;
    return APPLE_CPUFREQ_PSTATE_TIMEOUT_DEFAULT_US;
}

bool
AppleCpuFreqPlanNextStep(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    uint32_t Domain,
    uint32_t CurrentState,
    uint32_t TargetState,
    uint32_t *OutNextState)
{
    const APPLE_CPUFREQ_DOMAIN_DESC *d;

    if (Profile == NULL || OutNextState == NULL || Domain >= Profile->DomainCount)
        return false;
    d = &Profile->Domains[Domain];
    if (d->MinState == 0u || TargetState < d->MinState || TargetState > d->MaxState)
        return false;
    if (CurrentState == 0u || CurrentState >= APPLE_CPUFREQ_CORE_MAX_STATES)
        return false;

    if (CurrentState == TargetState) {
        *OutNextState = TargetState;
        return true;
    }
    if (Profile->StepUpOnly && TargetState > CurrentState) {
        uint32_t next = CurrentState + 1u;
        if (next < d->MinState)
            next = d->MinState;
        while (next < TargetState && next < d->MaxState && next < 32u &&
               (d->SkipStateMask & (1u << next)) != 0u) {
            next++;
        }
        *OutNextState = next;
        return true;
    }
    *OutNextState = TargetState;
    return true;
}

bool
AppleCpuFreqVerifyPStateReadback(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    uint64_t BeforeReg,
    uint64_t AfterReg,
    uint32_t ExpectedState)
{
    uint32_t actual = 0u;
    uint64_t allowed;

    if (Profile == NULL)
        return false;
    if ((AfterReg & APPLE_CPUFREQ_PSTATE_BUSY_BIT) != 0ULL)
        return false;
    if (!AppleCpuFreqDecodePState(AfterReg, &actual) || actual != ExpectedState)
        return false;

    allowed = APPLE_CPUFREQ_PSTATE_STATE_MASK |
              APPLE_CPUFREQ_PSTATE_SET_BIT |
              APPLE_CPUFREQ_PSTATE_BUSY_BIT |
              APPLE_CPUFREQ_PSTATE_APSC_BUSY_BIT;
    if (Profile->HasDesired2)
        allowed |= APPLE_CPUFREQ_PSTATE_DESIRED2_MASK;

    if (((AfterReg ^ BeforeReg) & ~allowed) != 0ULL)
        return false;
    return true;
}

uint32_t
AppleCpuFreqStateMhz(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    uint32_t Domain,
    uint32_t State)
{
    const APPLE_CPUFREQ_DOMAIN_DESC *d;

    if (Profile == NULL || Domain >= Profile->DomainCount)
        return 0u;
    d = &Profile->Domains[Domain];
    if (d->StateMhz == NULL || State < 1u || State > d->MaxState ||
        State >= d->StateTableLen) {
        return 0u;
    }
    return d->StateMhz[State];
}

uint32_t
AppleCpuFreqMhzToNearestState(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    uint32_t Domain,
    uint32_t Mhz)
{
    const APPLE_CPUFREQ_DOMAIN_DESC *d;
    uint32_t lo, hi, bestState, bestDist, bestMhz, s;

    if (Profile == NULL || Domain >= Profile->DomainCount)
        return 0u;
    d = &Profile->Domains[Domain];
    lo = d->MinState;
    hi = d->MaxState;
    if (lo == 0u || hi < lo)
        return 0u;
    if (Mhz <= AppleCpuFreqStateMhz(Profile, Domain, lo))
        return lo;
    if (Mhz >= AppleCpuFreqStateMhz(Profile, Domain, hi))
        return hi;

    bestState = lo;
    bestDist = UINT32_MAX;
    bestMhz = 0u;
    for (s = lo; s <= hi; s++) {
        uint32_t curMhz;
        uint32_t dist;

        if (s < 32u && (d->SkipStateMask & (1u << s)) != 0u)
            continue;
        curMhz = AppleCpuFreqStateMhz(Profile, Domain, s);
        dist = (curMhz >= Mhz) ? (curMhz - Mhz) : (Mhz - curMhz);
        if (dist < bestDist || (dist == bestDist && curMhz > bestMhz)) {
            bestDist = dist;
            bestMhz = curMhz;
            bestState = s;
        }
    }
    return bestState;
}

bool
AppleCpuFreqDecodePState(uint64_t RegValue, uint32_t *OutState)
{
    if (OutState == NULL)
        return false;
    *OutState = (uint32_t)(RegValue & APPLE_CPUFREQ_PSTATE_STATE_MASK);
    return true;
}

bool
AppleCpuFreqDecodeStatusCurPs(uint64_t StatusReg, uint32_t *OutState)
{
    if (OutState == NULL)
        return false;
    *OutState = (uint32_t)((StatusReg >> APPLE_CPUFREQ_STATUS_CUR_SHIFT) &
                           APPLE_CPUFREQ_STATUS_CUR_MASK);
    return true;
}

bool
AppleCpuFreqEncodePState(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    uint32_t Domain,
    uint64_t CurrentReg,
    uint32_t DesiredState,
    uint64_t *OutReg)
{
    const APPLE_CPUFREQ_DOMAIN_DESC *d;

    if (Profile == NULL || OutReg == NULL || Domain >= Profile->DomainCount)
        return false;
    d = &Profile->Domains[Domain];
    if (d->MinState == 0u || DesiredState < d->MinState || DesiredState > d->MaxState)
        return false;
    if ((CurrentReg & APPLE_CPUFREQ_PSTATE_BUSY_BIT) != 0u)
        return false;

    uint64_t next = (CurrentReg & ~APPLE_CPUFREQ_PSTATE_STATE_MASK) |
                    APPLE_CPUFREQ_PSTATE_SET_BIT | (uint64_t)DesiredState;
    if (Profile->HasDesired2) {
        next = (next & ~APPLE_CPUFREQ_PSTATE_DESIRED2_MASK) |
               (((uint64_t)DesiredState & UINT64_C(0xF)) << APPLE_CPUFREQ_PSTATE_DESIRED2_SHIFT);
    }
    *OutReg = next;
    return true;
}

static uint16_t
AsciiUpper16(uint16_t Ch)
{
    if (Ch >= (uint16_t)'a' && Ch <= (uint16_t)'z')
        return (uint16_t)(Ch - (uint16_t)('a' - 'A'));
    return Ch;
}

static bool
MatchAscii(const uint16_t *Buf, size_t Len, const char *Lit)
{
    size_t i = 0u;

    while (Lit[i] != '\0') {
        if (i >= Len || AsciiUpper16(Buf[i]) != (uint16_t)(uint8_t)Lit[i])
            return false;
        i++;
    }
    return i == Len;
}

bool
AppleCpuFreqIdentifyAcpiProcessor(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    const uint16_t *Name,
    size_t CharCount,
    uint32_t *OutUid,
    uint32_t *OutDomain)
{
    size_t pos;
    uint32_t domain = 0u;
    uint32_t uid = 0u;

    if (Profile == NULL || Name == NULL || OutUid == NULL || OutDomain == NULL)
        return false;

    while (CharCount > 0u && Name[CharCount - 1u] == 0u)
        CharCount--;
    if (CharCount < 13u)
        return false;

    /* Common prefix: \_SB. or \_SB_. */
    if (Name[0] != (uint16_t)'\\' || Name[1] != (uint16_t)'_' ||
        AsciiUpper16(Name[2]) != (uint16_t)'S' ||
        AsciiUpper16(Name[3]) != (uint16_t)'B') {
        return false;
    }
    pos = 4u;
    if (pos < CharCount && Name[pos] == (uint16_t)'_')
        pos++;
    if (pos >= CharCount || Name[pos] != (uint16_t)'.')
        return false;
    pos++;

    if (Profile->AcpiPathKind == AppleCpuFreqAcpiPathCluCpu) {
        /* Optional SOC. / SOC_. container */
        if (pos + 4u <= CharCount && MatchAscii(Name + pos, 3u, "SOC")) {
            pos += 3u;
            if (pos < CharCount && Name[pos] == (uint16_t)'_')
                pos++;
            if (pos >= CharCount || Name[pos] != (uint16_t)'.')
                return false;
            pos++;
        }
        /* CLU<d>. */
        if (pos + 5u > CharCount || !MatchAscii(Name + pos, 3u, "CLU") ||
            Name[pos + 3u] < (uint16_t)'0' || Name[pos + 3u] > (uint16_t)'9' ||
            Name[pos + 4u] != (uint16_t)'.') {
            return false;
        }
        domain = (uint32_t)(Name[pos + 3u] - (uint16_t)'0');
        pos += 5u;

        /* CPU<u> */
        if (pos + 4u != CharCount || !MatchAscii(Name + pos, 3u, "CPU") ||
            Name[pos + 3u] < (uint16_t)'0' || Name[pos + 3u] > (uint16_t)'9') {
            return false;
        }
        uid = (uint32_t)(Name[pos + 3u] - (uint16_t)'0');
    } else if (Profile->AcpiPathKind == AppleCpuFreqAcpiPathDieCl0C0) {
        /* DIE0. */
        if (pos + 5u > CharCount || !MatchAscii(Name + pos, 4u, "DIE0") ||
            Name[pos + 4u] != (uint16_t)'.') {
            return false;
        }
        pos += 5u;

        /* CL0<d>. */
        if (pos + 5u > CharCount || !MatchAscii(Name + pos, 3u, "CL0") ||
            Name[pos + 3u] < (uint16_t)'0' || Name[pos + 3u] > (uint16_t)'9' ||
            Name[pos + 4u] != (uint16_t)'.') {
            return false;
        }
        domain = (uint32_t)(Name[pos + 3u] - (uint16_t)'0');
        pos += 5u;

        /* C0<uu> */
        if (pos + 4u != CharCount || AsciiUpper16(Name[pos]) != (uint16_t)'C' ||
            Name[pos + 1u] != (uint16_t)'0' ||
            Name[pos + 2u] < (uint16_t)'0' || Name[pos + 2u] > (uint16_t)'9' ||
            Name[pos + 3u] < (uint16_t)'0' || Name[pos + 3u] > (uint16_t)'9') {
            return false;
        }
        uid = (uint32_t)(Name[pos + 2u] - (uint16_t)'0') * 10u +
              (uint32_t)(Name[pos + 3u] - (uint16_t)'0');
    } else if (Profile->AcpiPathKind == AppleCpuFreqAcpiPathT8152) {
        /* Optional SOC. / SOC_. container */
        if (pos + 4u <= CharCount && MatchAscii(Name + pos, 3u, "SOC")) {
            pos += 3u;
            if (pos < CharCount && Name[pos] == (uint16_t)'_')
                pos++;
            if (pos >= CharCount || Name[pos] != (uint16_t)'.')
                return false;
            pos++;
        }
        /* CLU<0|1|2>. where CLU1 (P) and CLU2 (M) share DVFS domain 1 (PCPU0) */
        if (pos + 5u > CharCount || !MatchAscii(Name + pos, 3u, "CLU") ||
            Name[pos + 3u] < (uint16_t)'0' || Name[pos + 3u] > (uint16_t)'2' ||
            Name[pos + 4u] != (uint16_t)'.') {
            return false;
        }
        domain = (Name[pos + 3u] == (uint16_t)'0') ? 0u : 1u;
        pos += 5u;

        /* CPU<u> (0..9) or CP<uu> (10..11) */
        if (pos + 4u != CharCount)
            return false;
        if (MatchAscii(Name + pos, 3u, "CPU") &&
            Name[pos + 3u] >= (uint16_t)'0' && Name[pos + 3u] <= (uint16_t)'9') {
            uid = (uint32_t)(Name[pos + 3u] - (uint16_t)'0');
        } else if (MatchAscii(Name + pos, 2u, "CP") &&
                   Name[pos + 2u] >= (uint16_t)'0' && Name[pos + 2u] <= (uint16_t)'9' &&
                   Name[pos + 3u] >= (uint16_t)'0' && Name[pos + 3u] <= (uint16_t)'9') {
            uid = (uint32_t)(Name[pos + 2u] - (uint16_t)'0') * 10u +
                  (uint32_t)(Name[pos + 3u] - (uint16_t)'0');
        } else {
            return false;
        }
    } else if (Profile->AcpiPathKind == AppleCpuFreqAcpiPathFlexible) {
        bool isDie1 = false;

        /* Accept optional SOC. / SOC_. / DIE0. / DIE1. container */
        if (pos + 4u <= CharCount && MatchAscii(Name + pos, 3u, "SOC")) {
            pos += 3u;
            if (pos < CharCount && Name[pos] == (uint16_t)'_')
                pos++;
            if (pos >= CharCount || Name[pos] != (uint16_t)'.')
                return false;
            pos++;
        } else if (pos + 5u <= CharCount && MatchAscii(Name + pos, 4u, "DIE0") &&
                   Name[pos + 4u] == (uint16_t)'.') {
            pos += 5u;
        } else if (pos + 5u <= CharCount && MatchAscii(Name + pos, 4u, "DIE1") &&
                   Name[pos + 4u] == (uint16_t)'.') {
            isDie1 = true;
            pos += 5u;
        }

        if (isDie1) {
            uint32_t die1FirstDomain = Profile->DomainCount;
            uint32_t idx;
            uint16_t clD0, clD1;

            for (idx = 0u; idx < Profile->DomainCount; idx++) {
                if (Profile->Domains[idx].BasePa >= UINT64_C(0x2000000000)) {
                    die1FirstDomain = idx;
                    break;
                }
            }
            if (die1FirstDomain >= Profile->DomainCount)
                return false;

            /* CL<d0><d1>. followed by C1<uu> (CL1<d>.C1<uu>) or C0<uu> (Mu CL08..10.C0<uu>). */
            if (pos + 5u > CharCount || !MatchAscii(Name + pos, 2u, "CL") ||
                Name[pos + 2u] < (uint16_t)'0' || Name[pos + 2u] > (uint16_t)'9' ||
                Name[pos + 3u] < (uint16_t)'0' || Name[pos + 3u] > (uint16_t)'9' ||
                Name[pos + 4u] != (uint16_t)'.') {
                return false;
            }
            clD0 = Name[pos + 2u];
            clD1 = Name[pos + 3u];
            pos += 5u;

            if (pos + 4u != CharCount || AsciiUpper16(Name[pos]) != (uint16_t)'C' ||
                Name[pos + 2u] < (uint16_t)'0' || Name[pos + 2u] > (uint16_t)'9' ||
                Name[pos + 3u] < (uint16_t)'0' || Name[pos + 3u] > (uint16_t)'9') {
                return false;
            }
            if (Name[pos + 1u] == (uint16_t)'1') {
                if (clD0 != (uint16_t)'1')
                    return false;
                domain = die1FirstDomain + (uint32_t)(clD1 - (uint16_t)'0');
            } else if (Name[pos + 1u] == (uint16_t)'0') {
                uint32_t cl = (uint32_t)(clD0 - (uint16_t)'0') * 10u +
                              (uint32_t)(clD1 - (uint16_t)'0');
                if (cl < 8u)
                    return false;
                domain = die1FirstDomain + (cl - 8u);
            } else {
                return false;
            }
            uid = (uint32_t)(Name[pos + 2u] - (uint16_t)'0') * 10u +
                  (uint32_t)(Name[pos + 3u] - (uint16_t)'0');
        } else if (pos + 5u <= CharCount && MatchAscii(Name + pos, 3u, "CLU") &&
            Name[pos + 3u] >= (uint16_t)'0' && Name[pos + 3u] <= (uint16_t)'9' &&
            Name[pos + 4u] == (uint16_t)'.') {
            domain = (uint32_t)(Name[pos + 3u] - (uint16_t)'0');
            pos += 5u;
            if (pos + 4u != CharCount)
                return false;
            if (MatchAscii(Name + pos, 3u, "CPU")) {
                uint16_t ch = AsciiUpper16(Name[pos + 3u]);
                if (ch >= (uint16_t)'0' && ch <= (uint16_t)'9') {
                    uid = (uint32_t)(ch - (uint16_t)'0');
                } else if (ch >= (uint16_t)'A' && ch <= (uint16_t)'F') {
                    uid = 10u + (uint32_t)(ch - (uint16_t)'A');
                } else {
                    return false;
                }
            } else if (MatchAscii(Name + pos, 2u, "CP") &&
                       Name[pos + 2u] >= (uint16_t)'0' && Name[pos + 2u] <= (uint16_t)'9' &&
                       Name[pos + 3u] >= (uint16_t)'0' && Name[pos + 3u] <= (uint16_t)'9') {
                uid = (uint32_t)(Name[pos + 2u] - (uint16_t)'0') * 10u +
                      (uint32_t)(Name[pos + 3u] - (uint16_t)'0');
            } else if (AsciiUpper16(Name[pos]) == (uint16_t)'C' &&
                       Name[pos + 1u] == (uint16_t)'0' &&
                       Name[pos + 2u] >= (uint16_t)'0' && Name[pos + 2u] <= (uint16_t)'9' &&
                       Name[pos + 3u] >= (uint16_t)'0' && Name[pos + 3u] <= (uint16_t)'9') {
                uid = (uint32_t)(Name[pos + 2u] - (uint16_t)'0') * 10u +
                      (uint32_t)(Name[pos + 3u] - (uint16_t)'0');
            } else {
                return false;
            }
        } else if (pos + 5u <= CharCount && MatchAscii(Name + pos, 3u, "CL0") &&
                   Name[pos + 3u] >= (uint16_t)'0' && Name[pos + 3u] <= (uint16_t)'9' &&
                   Name[pos + 4u] == (uint16_t)'.') {
            domain = (uint32_t)(Name[pos + 3u] - (uint16_t)'0');
            pos += 5u;
            if (pos + 4u != CharCount || AsciiUpper16(Name[pos]) != (uint16_t)'C' ||
                Name[pos + 1u] != (uint16_t)'0' ||
                Name[pos + 2u] < (uint16_t)'0' || Name[pos + 2u] > (uint16_t)'9' ||
                Name[pos + 3u] < (uint16_t)'0' || Name[pos + 3u] > (uint16_t)'9') {
                return false;
            }
            uid = (uint32_t)(Name[pos + 2u] - (uint16_t)'0') * 10u +
                  (uint32_t)(Name[pos + 3u] - (uint16_t)'0');
        } else {
            return false;
        }
        if (domain >= Profile->DomainCount || uid >= Profile->MaxCpus)
            return false;
        *OutUid = uid;
        *OutDomain = domain;
        return true;
    } else {
        return false;
    }

    if (domain >= Profile->DomainCount || uid >= Profile->MaxCpus)
        return false;

    *OutUid = uid;
    *OutDomain = domain;
    return true;
}

void
AppleCpuFreqThermalInit(
    APPLE_CPUFREQ_THERMAL_STATE *State,
    const APPLE_CPUFREQ_SOC_PROFILE *Profile)
{
    uint32_t i;

    if (State == NULL || Profile == NULL)
        return;
    State->Profile = Profile;
    State->Level = AppleCpuFreqThermalNormal;
    State->LastDieDeciC = 0;
    State->LastSkinDeciC = 0;
    for (i = 0; i < APPLE_CPUFREQ_CORE_MAX_DOMAINS; i++) {
        State->MaxState[i] = (i < Profile->DomainCount)
            ? Profile->Domains[i].ThermalMaxState[AppleCpuFreqThermalNormal]
            : 0u;
    }
    State->FastDie = NULL;
    for (i = 0; i < APPLE_CPUFREQ_FAST_DIE_MAX_LANES; i++)
        State->FastDieMax[i] = 0u;
    State->FastDieRising = false;
    State->FastDieEffort = 0u;
    State->FastDieStamp = 0u;
    State->FastDieAnswerMs = 0u;
    State->FastDieNewsMs = 0u;
    State->FastDiePublications = 0u;
    State->FastDieLosses = 0u;
}

void
AppleCpuFreqThermalUseFastDie(
    APPLE_CPUFREQ_THERMAL_STATE *State,
    const APPLE_CPUFREQ_FAST_DIE *FastDie)
{
    uint32_t i;

    if (State == NULL || State->Profile == NULL)
        return;
    State->FastDie = (FastDie != NULL && FastDie->Present) ? FastDie : NULL;
    for (i = 0u; State->FastDie != NULL && i < State->Profile->DomainCount; i++)
        State->FastDieMax[i] = State->Profile->Domains[i].MaxState;
}

uint32_t
AppleCpuFreqFastDieState(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    const APPLE_CPUFREQ_FAST_DIE *FastDie,
    uint32_t Domain,
    uint32_t Effort)
{
    const APPLE_CPUFREQ_DOMAIN_DESC *d = &Profile->Domains[Domain];
    uint64_t budget;
    uint32_t best = d->MinState;
    uint32_t s;

    if (Effort == 0u)
        return d->MaxState;
    if (Effort > APPLE_CPUFREQ_FAST_DIE_EFFORT_MAX)
        Effort = APPLE_CPUFREQ_FAST_DIE_EFFORT_MAX;
    budget = FastDie->StatePower[Domain][d->MaxState] *
             (APPLE_CPUFREQ_FAST_DIE_EFFORT_MAX - Effort) / APPLE_CPUFREQ_FAST_DIE_EFFORT_MAX;
    for (s = d->MinState; s <= d->MaxState; s++) {
        if ((d->SkipStateMask & (1u << s)) == 0u && FastDie->StatePower[Domain][s] <= budget)
            best = s;
    }
    return best;
}

bool
AppleCpuFreqFastDieWanted(const APPLE_CPUFREQ_THERMAL_STATE *State)
{
    if (State == NULL || State->FastDie == NULL)
        return false;
    return State->LastDieDeciC >= APPLE_CPUFREQ_FAST_DIE_WATCH_DECIC ||
           AppleCpuFreqFastDieBusy(State);
}

bool
AppleCpuFreqFastDieBusy(const APPLE_CPUFREQ_THERMAL_STATE *State)
{
    return State != NULL && (State->FastDieEffort != 0u || State->FastDieRising);
}

/* One usable state up from State, at most to Limit. */
static uint32_t
NextStateUp(const APPLE_CPUFREQ_DOMAIN_DESC *Desc, uint32_t State, uint32_t Limit)
{
    do {
        State++;
    } while (State < Limit && (Desc->SkipStateMask & (1u << State)) != 0u);
    return State < Limit ? State : Limit;
}

/* The SMC step's ceilings, lowered by the PMP's own (FD-1). Returns true when any changed. */
static bool
ThermalApply(APPLE_CPUFREQ_THERMAL_STATE *State)
{
    bool changed = false;
    uint32_t i;

    for (i = 0u; i < State->Profile->DomainCount; i++) {
        uint32_t limit = State->Profile->Domains[i].ThermalMaxState[State->Level];

        if (State->FastDie != NULL && State->FastDieMax[i] < limit)
            limit = State->FastDieMax[i];
        if (State->MaxState[i] != limit) {
            State->MaxState[i] = limit;
            changed = true;
        }
    }
    return changed;
}

bool
AppleCpuFreqFastDieUpdate(
    APPLE_CPUFREQ_THERMAL_STATE *State,
    const APPLE_CPUFREQ_FAST_DIE_SAMPLE *Sample,
    uint64_t NowMs)
{
    bool answer;
    bool keep;
    uint32_t i;

    if (State == NULL || State->Profile == NULL || State->FastDie == NULL || Sample == NULL)
        return false;

    answer = Sample->Answer == AppleCpuFreqFastDieAnswer && Sample->Stamp != 0u;    /* FD-8 */
    if (answer) {
        if (State->FastDieStamp != 0u && Sample->Stamp != State->FastDieStamp) {
            State->FastDieEffort = Sample->Effort;
            State->FastDieNewsMs = NowMs;
            State->FastDiePublications++;
        }
        State->FastDieStamp = Sample->Stamp;
        State->FastDieAnswerMs = NowMs;
        keep = State->LastDieDeciC >= APPLE_CPUFREQ_FAST_DIE_WATCH_DECIC ||     /* FD-6 */
               NowMs - State->FastDieNewsMs <= APPLE_CPUFREQ_FAST_DIE_STALE_MS;
    } else {
        keep = (Sample->Answer == AppleCpuFreqFastDieAnswer ||
                Sample->Answer == AppleCpuFreqFastDieNoAnswer) &&
               NowMs - State->FastDieAnswerMs <= APPLE_CPUFREQ_FAST_DIE_STALE_MS;
        if (!keep)
            State->FastDieStamp = 0u;
    }
    if (!keep) {    /* FD-2 */
        if (State->FastDieEffort != 0u && Sample->Answer != AppleCpuFreqFastDieNotAsked)
            State->FastDieLosses++;
        State->FastDieEffort = 0u;
    }

    State->FastDieRising = false;
    for (i = 0u; i < State->Profile->DomainCount && i < APPLE_CPUFREQ_FAST_DIE_MAX_LANES; i++) {
        const APPLE_CPUFREQ_DOMAIN_DESC *d = &State->Profile->Domains[i];
        uint32_t laneEffort = (i < 4u) ? ((State->FastDieEffort >> (i * 8u)) & 0xFFu) : 0u;
        uint32_t next = AppleCpuFreqFastDieState(State->Profile, State->FastDie, i, laneEffort);

        if (next > State->FastDieMax[i] && keep) {  /* FD-7; without the PMP the SMC steps rule */
            uint32_t up = answer ? NextStateUp(d, State->FastDieMax[i], next)
                                 : State->FastDieMax[i];

            if (up != next)
                State->FastDieRising = true;
            next = up;
        }
        State->FastDieMax[i] = next;
    }
    return ThermalApply(State);
}

bool
AppleCpuFreqThermalUpdate(
    APPLE_CPUFREQ_THERMAL_STATE *State,
    int32_t DieDeciC,
    int32_t SkinDeciC)
{
    const APPLE_CPUFREQ_THERMAL_CFG *cfg;
    APPLE_CPUFREQ_THERMAL_LEVEL prev;
    APPLE_CPUFREQ_THERMAL_LEVEL next;

    if (State == NULL || State->Profile == NULL)
        return false;

    cfg = &State->Profile->Thermal;
    prev = State->Level;
    next = prev;
    State->LastDieDeciC = DieDeciC;
    State->LastSkinDeciC = cfg->UseSkinTemp ? SkinDeciC : 0;

    if (DieDeciC >= cfg->DieCritUpDc ||
        (cfg->UseSkinTemp && SkinDeciC >= cfg->SkinCritUpDc)) {
        next = AppleCpuFreqThermalCritical;
    } else if (DieDeciC >= cfg->DieHotUpDc ||
               (cfg->UseSkinTemp && SkinDeciC >= cfg->SkinHotUpDc)) {
        if (next < AppleCpuFreqThermalHot)
            next = AppleCpuFreqThermalHot;
    } else if (DieDeciC >= cfg->DieWarmUpDc ||
               (cfg->UseSkinTemp && SkinDeciC >= cfg->SkinWarmUpDc)) {
        if (next < AppleCpuFreqThermalWarm)
            next = AppleCpuFreqThermalWarm;
    }

    if (next == AppleCpuFreqThermalCritical &&
        DieDeciC <= cfg->DieCritDnDc &&
        (!cfg->UseSkinTemp || SkinDeciC <= cfg->SkinCritDnDc)) {
        next = AppleCpuFreqThermalHot;
    }
    if (next == AppleCpuFreqThermalHot &&
        DieDeciC <= cfg->DieHotDnDc &&
        (!cfg->UseSkinTemp || SkinDeciC <= cfg->SkinHotDnDc)) {
        next = AppleCpuFreqThermalWarm;
    }
    if (next == AppleCpuFreqThermalWarm &&
        DieDeciC <= cfg->DieWarmDnDc &&
        (!cfg->UseSkinTemp || SkinDeciC <= cfg->SkinWarmDnDc)) {
        next = AppleCpuFreqThermalNormal;
    }

    State->Level = next;
    (void)ThermalApply(State);
    return next != prev;
}

bool
AppleCpuFreqThermalSampleValid(int32_t DeciC, bool IsSkin)
{
    if (IsSkin) {
        return DeciC >= APPLE_CPUFREQ_THERMAL_SKIN_MIN_DC &&
               DeciC <= APPLE_CPUFREQ_THERMAL_SKIN_MAX_DC;
    }
    return DeciC >= APPLE_CPUFREQ_THERMAL_DIE_MIN_DC &&
           DeciC <= APPLE_CPUFREQ_THERMAL_DIE_MAX_DC;
}

bool
AppleCpuFreqThermalProbeKeys(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    APPLE_CPUFREQ_SMC_KEY_EXISTS_FN ExistsFn,
    void *Ctx,
    APPLE_CPUFREQ_THERMAL_SENSOR_SET *OutSet)
{
    const APPLE_CPUFREQ_THERMAL_CFG *cfg;
    uint8_t *raw;
    size_t k;
    uint32_t i;

    if (Profile == NULL || ExistsFn == NULL || OutSet == NULL)
        return false;

    raw = (uint8_t *)OutSet;
    for (k = 0u; k < sizeof(*OutSet); k++)
        raw[k] = 0u;

    cfg = &Profile->Thermal;
    if (cfg->DieSmcKeys != NULL) {
        for (i = 0u; i < cfg->DieSmcKeyCount && OutSet->DieKeyCount < APPLE_CPUFREQ_THERMAL_MAX_KEYS; i++) {
            if (ExistsFn(cfg->DieSmcKeys[i], Ctx)) {
                uint32_t dst = OutSet->DieKeyCount++;
                OutSet->DieKeys[dst][0] = cfg->DieSmcKeys[i][0];
                OutSet->DieKeys[dst][1] = cfg->DieSmcKeys[i][1];
                OutSet->DieKeys[dst][2] = cfg->DieSmcKeys[i][2];
                OutSet->DieKeys[dst][3] = cfg->DieSmcKeys[i][3];
                if (i < 32u)
                    OutSet->DieKeyMask |= (1u << i);
            }
        }
    }

    if (OutSet->DieKeyCount == 0u) {
        uint32_t fbCount = (uint32_t)(sizeof(kUniversalFallbackDieKeys) /
                                      sizeof(kUniversalFallbackDieKeys[0]));
        for (i = 0u; i < fbCount && OutSet->DieKeyCount < APPLE_CPUFREQ_THERMAL_MAX_KEYS; i++) {
            if (ExistsFn(kUniversalFallbackDieKeys[i], Ctx)) {
                uint32_t dst = OutSet->DieKeyCount++;
                OutSet->DieKeys[dst][0] = kUniversalFallbackDieKeys[i][0];
                OutSet->DieKeys[dst][1] = kUniversalFallbackDieKeys[i][1];
                OutSet->DieKeys[dst][2] = kUniversalFallbackDieKeys[i][2];
                OutSet->DieKeys[dst][3] = kUniversalFallbackDieKeys[i][3];
                if (i < 32u)
                    OutSet->DieKeyMask |= (1u << i);
            }
        }
        if (OutSet->DieKeyCount > 0u)
            OutSet->UsedFallbackDieKeys = true;
    }

    if (cfg->SkinSmcKeys != NULL) {
        for (i = 0u; i < cfg->SkinSmcKeyCount && OutSet->SkinKeyCount < APPLE_CPUFREQ_THERMAL_MAX_KEYS; i++) {
            if (ExistsFn(cfg->SkinSmcKeys[i], Ctx)) {
                uint32_t dst = OutSet->SkinKeyCount++;
                OutSet->SkinKeys[dst][0] = cfg->SkinSmcKeys[i][0];
                OutSet->SkinKeys[dst][1] = cfg->SkinSmcKeys[i][1];
                OutSet->SkinKeys[dst][2] = cfg->SkinSmcKeys[i][2];
                OutSet->SkinKeys[dst][3] = cfg->SkinSmcKeys[i][3];
                if (i < 32u)
                    OutSet->SkinKeyMask |= (1u << i);
            }
        }
    }

    return (OutSet->DieKeyCount > 0u || OutSet->SkinKeyCount > 0u);
}

bool
AppleCpuFreqThermalPollSensors(
    APPLE_CPUFREQ_THERMAL_SENSOR_SET *Set,
    APPLE_CPUFREQ_SMC_KEY_READ_FN ReadFn,
    void *Ctx,
    APPLE_CPUFREQ_THERMAL_SAMPLE *OutSample)
{
    uint32_t i;
    int32_t val = 0;

    if (Set == NULL || ReadFn == NULL || OutSample == NULL)
        return false;

    OutSample->DieValidCount = 0u;
    OutSample->SkinValidCount = 0u;
    OutSample->MaxDieDeciC = 0;
    OutSample->MaxSkinDeciC = 0;
    OutSample->ShouldReconnect = false;

    for (i = 0u; i < Set->DieKeyCount && i < APPLE_CPUFREQ_THERMAL_MAX_KEYS; i++) {
        if (ReadFn(Set->DieKeys[i], &val, Ctx) &&
            AppleCpuFreqThermalSampleValid(val, false)) {
            if (OutSample->DieValidCount == 0u || val > OutSample->MaxDieDeciC)
                OutSample->MaxDieDeciC = val;
            OutSample->DieValidCount++;
        }
    }
    for (i = 0u; i < Set->SkinKeyCount && i < APPLE_CPUFREQ_THERMAL_MAX_KEYS; i++) {
        if (ReadFn(Set->SkinKeys[i], &val, Ctx) &&
            AppleCpuFreqThermalSampleValid(val, true)) {
            if (OutSample->SkinValidCount == 0u || val > OutSample->MaxSkinDeciC)
                OutSample->MaxSkinDeciC = val;
            OutSample->SkinValidCount++;
        }
    }

    {
        bool primaryOk = (Set->DieKeyCount > 0u)
                             ? (OutSample->DieValidCount > 0u)
                             : (OutSample->SkinValidCount > 0u);
        if (!primaryOk) {
            if (Set->ConsecutiveMisses < UINT32_MAX)
                Set->ConsecutiveMisses++;
            if (Set->ConsecutiveMisses >= APPLE_CPUFREQ_THERMAL_MISS_LIMIT)
                OutSample->ShouldReconnect = true;
        } else {
            Set->ConsecutiveMisses = 0u;
        }
    }

    return (OutSample->DieValidCount > 0u || OutSample->SkinValidCount > 0u);
}

uint32_t
AppleCpuFreqStateAtLeast(
    const APPLE_CPUFREQ_SOC_PROFILE *Profile,
    uint32_t Domain,
    uint32_t Mhz)
{
    const APPLE_CPUFREQ_DOMAIN_DESC *d;
    uint32_t s;

    if (Profile == NULL || Domain >= Profile->DomainCount || Domain >= APPLE_CPUFREQ_CORE_MAX_DOMAINS)
        return 0u;
    d = &Profile->Domains[Domain];
    for (s = d->MinState; s < d->MaxState; s++) {
        if (s < 32u && (d->SkipStateMask & (1u << s)) != 0u)
            continue;
        if (AppleCpuFreqStateMhz(Profile, Domain, s) >= Mhz)
            return s;
    }
    return d->MaxState;
}

bool
AppleCpuFreqSmcFloatBitsToDeciC(uint32_t Bits, int32_t *OutDeciC)
{
    return AppleSmcFloatBitsToDeciC(Bits, OutDeciC);
}

uint64_t
AppleCpuFreqTicksTo100ns(uint64_t Ticks, uint64_t FrequencyHz)
{
    uint64_t whole;
    uint64_t rest;

    if (FrequencyHz == 0u)
        return 0u;
    whole = Ticks / FrequencyHz; /* seconds */
    rest = Ticks % FrequencyHz;  /* < FrequencyHz, so rest * 10^7 fits for any real timer rate */
    if (whole > UINT64_MAX / UINT64_C(10000000))
        return UINT64_MAX;
    whole *= UINT64_C(10000000);
    if (FrequencyHz > UINT64_MAX / UINT64_C(10000000)) {
        /* Faster than 1.8 EHz: not a generic timer. Drop the fraction rather than overflow. */
        return whole;
    }
    rest = rest * UINT64_C(10000000) / FrequencyHz;
    return whole > UINT64_MAX - rest ? UINT64_MAX : whole + rest;
}

void
AppleCpuFreqSleepInit(
    APPLE_CPUFREQ_SLEEP_STATE *State,
    uint64_t AuraCaps,
    bool StandbyWakeDisable)
{
    bool valid;

    if (State == NULL)
        return;
    *State = (APPLE_CPUFREQ_SLEEP_STATE){ 0 };
    valid = (AuraCaps & APPLE_CPUFREQ_AURA_CAP_VALID) != 0u &&
            (AuraCaps & APPLE_CPUFREQ_AURA_CAP_RESERVED) == 0u;
    if (!valid)
        return;
    State->HasDeepWfi = (AuraCaps & APPLE_CPUFREQ_AURA_CAP_DEEP_WFI) != 0u;
    if (!StandbyWakeDisable) {
        State->HasStandbyWake = (AuraCaps & APPLE_CPUFREQ_AURA_CAP_STANDBY_WAKE) != 0u;
        State->HasSocSleep = (AuraCaps & APPLE_CPUFREQ_AURA_CAP_SOC_SLEEP) != 0u;
        State->HasStandbySleep = (AuraCaps & APPLE_CPUFREQ_AURA_CAP_STANDBY_SLEEP) != 0u;
    }
}

uint32_t
AppleCpuFreqSleepPlatformStateCount(const APPLE_CPUFREQ_SLEEP_STATE *State)
{
    return (State != NULL && State->HasSocSleep) ? 2u : 1u;
}

APPLE_CPUFREQ_SLEEP_ACTION
AppleCpuFreqSleepUpdateEpoch(
    APPLE_CPUFREQ_SLEEP_STATE *State,
    bool DisplayOff,
    bool LowPowerEpoch)
{
    bool wantStandby;

    if (State == NULL)
        return APPLE_CPUFREQ_SLEEP_ACT_NONE;

    State->DisplayOff = DisplayOff;
    State->LowPowerEpoch = LowPowerEpoch;
    wantStandby = DisplayOff || LowPowerEpoch;

    if (wantStandby == State->StandbyActive)
        return APPLE_CPUFREQ_SLEEP_ACT_NONE;

    State->StandbyActive = wantStandby;
    if (wantStandby) {
        if (State->HasSocSleep)
            return APPLE_CPUFREQ_SLEEP_ACT_SOC_PREPARE;
        if (State->HasStandbyWake || State->HasStandbySleep)
            return APPLE_CPUFREQ_SLEEP_ACT_STBY_ENTER;
        return APPLE_CPUFREQ_SLEEP_ACT_NONE;
    }

    State->Prepared = false;
    if (State->HasSocSleep)
        return APPLE_CPUFREQ_SLEEP_ACT_SOC_RESUME;
    if (State->HasStandbyWake || State->HasStandbySleep)
        return APPLE_CPUFREQ_SLEEP_ACT_STBY_EXIT;
    return APPLE_CPUFREQ_SLEEP_ACT_NONE;
}

void
AppleCpuFreqSleepSetPrepared(
    APPLE_CPUFREQ_SLEEP_STATE *State,
    bool Prepared)
{
    if (State == NULL)
        return;
    State->Prepared = Prepared && State->StandbyActive && State->HasSocSleep;
}

bool
AppleCpuFreqSleepShouldPausePoll(const APPLE_CPUFREQ_SLEEP_STATE *State)
{
    return State != NULL && (State->DisplayOff || State->LowPowerEpoch);
}

bool
AppleCpuFreqSleepShouldClampMinOpp(const APPLE_CPUFREQ_SLEEP_STATE *State)
{
    return State != NULL && (State->DisplayOff || State->LowPowerEpoch);
}

bool
AppleCpuFreqSleepTestIdle(
    const APPLE_CPUFREQ_SLEEP_STATE *State,
    uint32_t ProcessorState,
    uint32_t PlatformState,
    uint32_t *OutVetoReason)
{
    uint32_t maxProc;
    uint32_t platCount;

    if (State == NULL || OutVetoReason == NULL)
        return false;

    maxProc = State->HasDeepWfi ? 1u : 0u;
    platCount = AppleCpuFreqSleepPlatformStateCount(State);

    if (ProcessorState > maxProc)
        return false;
    if (PlatformState != UINT32_MAX && PlatformState >= platCount)
        return false;

    if (PlatformState == 1u) {
        if (!State->Prepared || (!State->LowPowerEpoch && !State->DisplayOff)) {
            *OutVetoReason = 1u;
            return true;
        }
    }
    *OutVetoReason = 0u;
    return true;
}

void
AppleCpuFreqSleepRecordDeepEntry(
    APPLE_CPUFREQ_SLEEP_STATE *State,
    uint64_t StartTick,
    uint64_t EndTick)
{
    if (State == NULL)
        return;
    State->DeepSleepEntries++;
    if (EndTick > StartTick)
        State->DeepSleepTicks += (EndTick - StartTick);
}
