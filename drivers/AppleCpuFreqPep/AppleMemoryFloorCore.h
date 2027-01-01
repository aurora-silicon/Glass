/* SPDX-License-Identifier: MIT */
#pragma once

/*
 * The memory and fabric speed floor (T8142): what the CPUs, the GPU and the ANE need of the DRAM
 * controller (DCS) and the SoC fabric, as one floor word of the PMC's CLPC voter agent.
 *
 * The PMC takes, per rail, the highest floor of its voter agents: PMP 0, CLPC 1, GFX 2, AP 3. It
 * counts an agent only while that agent's enable bit is set on the rail. The boot loader leaves
 * every bit clear, so without this part no vote counts and both rails stay at their lowest state.
 *
 * Portable C11 without any register access. The policy is that of the Linux driver
 * (drivers/soc/apple/clpc.c): the same states, the same thresholds.
 *
 * What can go wrong, and the rule against it:
 *  MF-1  A vote is cast but does not count, because the enable bit is clear: at boot, after the SoC
 *        slept, after hibernation. The bits are set before the first floor and read back; they are
 *        looked at again with every sample and after every pause, and set again if they are gone.
 *  MF-2  Only our own agent is enabled, so what the PMP asks for (the display's needs) is ignored.
 *        The PMP's, the CLPC's and the AP's bits are always set together, on every rail.
 *  MF-3  Two drivers write the CLPC word. A GPU driver from before this part holds it at the top for
 *        good. The floor follows demand only after the GPU driver said that it reports its work
 *        instead (Attach); and if the word ever reads back as something nobody here wrote, this
 *        part gives it up for the rest of the boot and leaves what the other one wrote.
 *  MF-4  The rails slow down under work in flight. The GPU driver reports work before it submits and
 *        the end of it after it completed; the floor rises at the report, not at the next sample. A
 *        demand that ends is kept for APPLE_MEMORY_FLOOR_HOLD_MS.
 *  MF-5  The display starves at the lowest state. Linux runs there, but Windows hung twice on
 *        2026-12-09 while the floor was moved, and why was never settled. RestFloor is the lowest word
 *        while the display is on; it is a setting, so that it can go down step by step.
 *  MF-6  The sampling keeps the machine awake. It runs on a no-wake timer, stops with the last
 *        demand, and is off while the display is off or the system sleeps.
 *  MF-7  Windows idles the CPUs in a way this driver does not see, so they look busy all the time.
 *        The floor is then too high, which is what it is today: slower to cool, never too slow.
 *  MF-8  A register is touched while the SoC sleeps or the voter page is gone. The owner stops this
 *        part first; Step is never called then.
 *  MF-9  A write does not stick. After APPLE_MEMORY_FLOOR_MAX_ERRORS in a row this part gives up,
 *        with the top floor as its last try.
 *  MF-10 A driver reports work and never its end (GPU reset, crash). The floor stays high: warm, but
 *        safe. A driver that restarts reports "no work" first.
 *  MF-11 One long GPU job looks like a light load, as the share of a window is only known at its
 *        end. A job that runs for a whole sample counts as full load.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define APPLE_MEMORY_FLOOR_AGENTS     4u    /* IOCTL snapshot slots (Floor[4], Counted[4]) */
#define APPLE_MEMORY_FLOOR_RAILS      3u    /* IOCTL snapshot slots (Enable[3]) */
#define APPLE_MEMORY_FLOOR_MAX_AGENTS 32u
#define APPLE_MEMORY_FLOOR_MAX_RAILS  8u
#define APPLE_MEMORY_FLOOR_LEVELS     4u
#define APPLE_MEMORY_FLOOR_CLUSTERS   8u

#define APPLE_MEMORY_FLOOR_BUSY_PCT   50u   /* a busier CPU asks for its cluster */
#define APPLE_MEMORY_FLOOR_SUSTAIN_MS 12u   /* busy this long before background work is heard */
#define APPLE_MEMORY_FLOOR_BURST_MS   4u    /* the same for a fast cluster at a high clock */
#define APPLE_MEMORY_FLOOR_SAMPLE_MS  4u    /* while anything asks; Windows rounds it up to a clock tick */
#define APPLE_MEMORY_FLOOR_HOLD_MS    32u   /* after the last demand */
#define APPLE_MEMORY_FLOOR_GPU_DOWN_MS 400u /* before a lower GPU level counts */
#define APPLE_MEMORY_FLOOR_GPU_WINDOW_MS 100u
#define APPLE_MEMORY_FLOOR_GPU_STRETCH_MS 16u
#define APPLE_MEMORY_FLOOR_MAX_ERRORS 3u

enum { AppleMemoryFloorDcs = 0, AppleMemoryFloorSoc = 1, AppleMemoryFloorRails = 2 };

/* Per SoC. Physical addresses and voter geometry are resolved from live ADT
 * by AppleCpuFreqResolvePmcFromAdt(); demand curves come from AppleMemoryFloorPolicyForChipId().
 * State tables: [DCS, SOC][level]. */
typedef struct _APPLE_MEMORY_FLOOR_DESC {
    uint64_t VotersPa;              /* floor word of agent n at n * AgentStride */
    uint32_t VotersBytes;
    uint32_t AgentStride;
    uint64_t RailsPa;               /* word n: the floor the PMC counts for agent n */
    uint32_t RailsBytes;
    uint32_t RailEnableOffset;      /* + 4 * rail: one bit per agent */
    uint32_t Agents;                /* total voter agents from ADT voter-agent */
    uint32_t Rails;                 /* total rails from ADT voter-rail-data */
    uint32_t AgentRails;            /* bitmask of rails where agents are enabled; 0 = all Rails */
    uint32_t StaticAgents;          /* bits of the agents that always count */
    uint32_t OwnAgent;              /* the CLPC's */
    uint32_t ApAgent;               /* the AP's */
    uint32_t PmpAgent;              /* the PMP's */
    uint32_t SlowClusters;          /* bits of the efficiency clusters */
    uint8_t  DcsMax;                /* highest DCS perf state on this SoC */
    bool     HasPending;            /* T8132/T6050: poll floor+4 bit(OwnAgent)==0 before/after write */
    uint8_t Cpu[AppleMemoryFloorRails][APPLE_MEMORY_FLOOR_LEVELS];
    uint8_t SlowCpu[AppleMemoryFloorRails][APPLE_MEMORY_FLOOR_LEVELS];
    uint8_t Gpu[AppleMemoryFloorRails][APPLE_MEMORY_FLOOR_LEVELS];
    uint16_t GpuPermille[APPLE_MEMORY_FLOOR_LEVELS - 1u]; /* from which level 1, 2, 3 */
    uint8_t Ane[AppleMemoryFloorRails];
} APPLE_MEMORY_FLOOR_DESC;

/* Populate per-SoC demand curves, DcsMax, HasPending, AgentRails, and SlowClusters
 * for ChipId (T8132/T6040/T6041/T8140/T8142/T6050/T6051/T8152). Leaves physical
 * addresses zeroed so live ADT discovery must supply them. Returns false on M1-M3
 * or unknown chips. */
bool AppleMemoryFloorPolicyForChipId(uint32_t ChipId, APPLE_MEMORY_FLOOR_DESC *Out);

/* What one sample knows. */
typedef struct _APPLE_MEMORY_FLOOR_INPUT {
    uint64_t NowMs;
    uint32_t Clusters;
    struct {
        uint32_t BusyPct;           /* of the busiest CPU since the last sample */
        uint32_t LevelPct;          /* the clock, of the cluster's highest */
        bool Rising;                /* Windows raised the clock just now: do not wait for a sample */
    } Cluster[APPLE_MEMORY_FLOOR_CLUSTERS];
    bool GpuActive;
    uint64_t GpuActiveMs;           /* time with work in flight so far, the current stretch included */
    uint64_t GpuStretchMs;          /* the current stretch */
    bool AneActive;
    bool LowPower;
} APPLE_MEMORY_FLOOR_INPUT;

typedef struct _APPLE_MEMORY_FLOOR_STATE {
    const APPLE_MEMORY_FLOOR_DESC *Desc;
    uint32_t RestFloor;
    uint64_t LastMs;
    uint32_t StreakMs[APPLE_MEMORY_FLOOR_CLUSTERS];
    struct {
        uint64_t LastDemandMs;
        uint32_t State;
    } Vote[AppleMemoryFloorRails];
    uint64_t GpuWindowMs;           /* start of the current window */
    uint64_t GpuWindowActiveMs;
    uint32_t GpuPermille;
    uint32_t GpuLevel;
    uint64_t GpuLevelMs;
    uint32_t Reasons;               /* APPLE_MEMORY_FLOOR_REASON_*, of the last step */
} APPLE_MEMORY_FLOOR_STATE;

#define APPLE_MEMORY_FLOOR_REASON_CPU  0x01u
#define APPLE_MEMORY_FLOOR_REASON_GPU  0x02u
#define APPLE_MEMORY_FLOOR_REASON_ANE  0x04u
#define APPLE_MEMORY_FLOOR_REASON_HOLD 0x08u

void AppleMemoryFloorInit(APPLE_MEMORY_FLOOR_STATE *State, const APPLE_MEMORY_FLOOR_DESC *Desc,
                          uint32_t RestFloor);

/* The word to vote now. *Again: something still asks or is held, so sample again. */
uint32_t AppleMemoryFloorStep(APPLE_MEMORY_FLOOR_STATE *State, const APPLE_MEMORY_FLOOR_INPUT *Input,
                              bool *Again);

/* The highest word this SoC knows; each rail at the highest state of any table. */
uint32_t AppleMemoryFloorTop(const APPLE_MEMORY_FLOOR_DESC *Desc);

/* Per rail the higher state of two words. */
uint32_t AppleMemoryFloorMax(uint32_t A, uint32_t B);

/* RestFloor from a setting: every rail clamped to the highest state this SoC knows. */
uint32_t AppleMemoryFloorClamp(const APPLE_MEMORY_FLOOR_DESC *Desc, uint32_t Word);
