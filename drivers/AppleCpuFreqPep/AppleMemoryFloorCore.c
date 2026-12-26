/* SPDX-License-Identifier: MIT */
#include "AppleMemoryFloorCore.h"

#define RAIL_MASK 0xfu

const APPLE_MEMORY_FLOOR_DESC AppleMemoryFloorT8142 = {
    .VotersPa = UINT64_C(0x382700000),
    .VotersBytes = 0x10000u,
    .AgentStride = 0x4000u,
    .RailsPa = UINT64_C(0x382806000),
    .RailsBytes = 0x3000u,
    .RailEnableOffset = 0x2000u,
    .StaticAgents = (1u << 0) | (1u << 1) | (1u << 3), /* PMP, CLPC, AP */
    .OwnAgent = 1u,
    .SlowClusters = 1u << 0,
    .Cpu = { { 1u, 3u, 6u, 7u }, { 0u, 1u, 3u, 4u } },
    .SlowCpu = { { 1u, 2u, 3u, 3u }, { 0u, 0u, 1u, 1u } },
    .Gpu = { { 1u, 2u, 5u, 7u }, { 0u, 0u, 1u, 4u } },
    .GpuPermille = { 160u, 500u, 800u },
    .Ane = { 7u, 3u },
};

static uint32_t
RailState(uint32_t Word, uint32_t Rail)
{
    return (Word >> (4u * Rail)) & RAIL_MASK;
}

uint32_t
AppleMemoryFloorMax(uint32_t A, uint32_t B)
{
    uint32_t word = 0u;
    uint32_t rail;

    for (rail = 0u; rail < 8u; rail++) {
        const uint32_t a = RailState(A, rail);
        const uint32_t b = RailState(B, rail);

        word |= (a > b ? a : b) << (4u * rail);
    }
    return word;
}

uint32_t
AppleMemoryFloorTop(const APPLE_MEMORY_FLOOR_DESC *Desc)
{
    uint32_t word = 0u;
    uint32_t rail;

    for (rail = 0u; rail < AppleMemoryFloorRails; rail++) {
        uint32_t top = Desc->Ane[rail];
        uint32_t level;

        for (level = 0u; level < APPLE_MEMORY_FLOOR_LEVELS; level++) {
            if (Desc->Cpu[rail][level] > top)
                top = Desc->Cpu[rail][level];
            if (Desc->Gpu[rail][level] > top)
                top = Desc->Gpu[rail][level];
        }
        word |= (top & RAIL_MASK) << (4u * rail);
    }
    return word;
}

uint32_t
AppleMemoryFloorClamp(const APPLE_MEMORY_FLOOR_DESC *Desc, uint32_t Word)
{
    const uint32_t top = AppleMemoryFloorTop(Desc);
    uint32_t word = 0u;
    uint32_t rail;

    for (rail = 0u; rail < AppleMemoryFloorRails; rail++) {
        const uint32_t want = RailState(Word, rail);
        const uint32_t most = RailState(top, rail);

        word |= (want < most ? want : most) << (4u * rail);
    }
    return word;
}

void
AppleMemoryFloorInit(APPLE_MEMORY_FLOOR_STATE *State, const APPLE_MEMORY_FLOOR_DESC *Desc,
                     uint32_t RestFloor)
{
    *State = (APPLE_MEMORY_FLOOR_STATE){ 0 };
    State->Desc = Desc;
    State->RestFloor = AppleMemoryFloorClamp(Desc, RestFloor);
}

/* The level of the GPU's load: a higher one counts at once, a lower one only after a while. */
static uint32_t
GpuLevel(APPLE_MEMORY_FLOOR_STATE *State, const APPLE_MEMORY_FLOOR_INPUT *Input)
{
    const uint64_t span = Input->NowMs - State->GpuWindowMs;
    uint32_t permille;
    uint32_t level = 0u;

    if (span >= APPLE_MEMORY_FLOOR_GPU_WINDOW_MS) {
        const uint64_t active = Input->GpuActiveMs - State->GpuWindowActiveMs;

        State->GpuPermille = active >= span ? 1000u : (uint32_t)(active * 1000u / span);
        State->GpuWindowMs = Input->NowMs;
        State->GpuWindowActiveMs = Input->GpuActiveMs;
    }
    permille = Input->GpuStretchMs >= APPLE_MEMORY_FLOOR_GPU_STRETCH_MS ? 1000u
                                                                        : State->GpuPermille;
    while (level < APPLE_MEMORY_FLOOR_LEVELS - 1u && permille >= State->Desc->GpuPermille[level])
        level++;
    if (level >= State->GpuLevel ||
        Input->NowMs - State->GpuLevelMs >= APPLE_MEMORY_FLOOR_GPU_DOWN_MS) {
        State->GpuLevel = level;
        State->GpuLevelMs = Input->NowMs;
    }
    return State->GpuLevel;
}

uint32_t
AppleMemoryFloorStep(APPLE_MEMORY_FLOOR_STATE *State, const APPLE_MEMORY_FLOOR_INPUT *Input,
                     bool *Again)
{
    const APPLE_MEMORY_FLOOR_DESC *desc = State->Desc;
    uint32_t demand[AppleMemoryFloorRails] = { 0u, 0u };
    const uint64_t since = State->LastMs != 0u ? Input->NowMs - State->LastMs : 0u;
    const uint32_t span = since < APPLE_MEMORY_FLOOR_SUSTAIN_MS ? (uint32_t)since
                                                                : APPLE_MEMORY_FLOOR_SUSTAIN_MS;
    uint32_t word = 0u;
    uint32_t gpuLevel;
    uint32_t rail;
    uint32_t i;

    State->LastMs = Input->NowMs;
    State->Reasons = 0u;
    *Again = false;

    for (i = 0u; i < Input->Clusters && i < APPLE_MEMORY_FLOOR_CLUSTERS; i++) {
        const uint32_t levelPct = Input->Cluster[i].LevelPct < 100u ? Input->Cluster[i].LevelPct : 99u;
        const uint32_t level = levelPct * APPLE_MEMORY_FLOOR_LEVELS / 100u;
        const bool slow = (desc->SlowClusters & (1u << i)) != 0u;
        uint32_t need = APPLE_MEMORY_FLOOR_SUSTAIN_MS;

        /* A fast cluster in the upper half of its clocks is a burst, not background work. */
        if (level >= APPLE_MEMORY_FLOOR_LEVELS / 2u && !Input->LowPower && !slow)
            need = Input->Cluster[i].Rising ? 0u : APPLE_MEMORY_FLOOR_BURST_MS;
        if (Input->Cluster[i].BusyPct < APPLE_MEMORY_FLOOR_BUSY_PCT)
            State->StreakMs[i] = 0u;
        else if (State->StreakMs[i] < APPLE_MEMORY_FLOOR_SUSTAIN_MS)
            State->StreakMs[i] += span;
        if (State->StreakMs[i] != 0u)
            *Again = true;
        if (State->StreakMs[i] < need)
            continue;
        State->Reasons |= APPLE_MEMORY_FLOOR_REASON_CPU;
        for (rail = 0u; rail < AppleMemoryFloorRails; rail++) {
            const uint32_t want = slow ? desc->SlowCpu[rail][level] : desc->Cpu[rail][level];
            if (want > demand[rail])
                demand[rail] = want;
        }
    }

    gpuLevel = GpuLevel(State, Input);
    if (Input->GpuActive) {
        State->Reasons |= APPLE_MEMORY_FLOOR_REASON_GPU;
        for (rail = 0u; rail < AppleMemoryFloorRails; rail++) {
            if (desc->Gpu[rail][gpuLevel] > demand[rail])
                demand[rail] = desc->Gpu[rail][gpuLevel];
        }
    }
    if (Input->AneActive) {
        const uint32_t top = AppleMemoryFloorTop(desc);

        State->Reasons |= APPLE_MEMORY_FLOOR_REASON_ANE;
        for (rail = 0u; rail < AppleMemoryFloorRails; rail++) {
            /* Together they fill the fabric. */
            const uint32_t want = Input->GpuActive ? RailState(top, rail) : desc->Ane[rail];

            if (want > demand[rail])
                demand[rail] = want;
        }
    }

    for (rail = 0u; rail < AppleMemoryFloorRails; rail++) {
        if (demand[rail] != 0u) {
            State->Vote[rail].State = demand[rail];
            State->Vote[rail].LastDemandMs = Input->NowMs;
        } else if (State->Vote[rail].State != 0u) {
            if (Input->NowMs - State->Vote[rail].LastDemandMs >= APPLE_MEMORY_FLOOR_HOLD_MS)
                State->Vote[rail].State = 0u;
            else
                State->Reasons |= APPLE_MEMORY_FLOOR_REASON_HOLD;
        }
        word |= State->Vote[rail].State << (4u * rail);
    }
    if (word != 0u || Input->GpuActive || Input->AneActive)
        *Again = true;
    return AppleMemoryFloorMax(word, State->RestFloor);
}
