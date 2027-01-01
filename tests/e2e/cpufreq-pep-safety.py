#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""End-to-end verification for AppleCpuFreqPep ADT OPP resolution, safe
CLUSTER_PSTATE transitions, fail-stop readback checks, Aura CPPC mutual
exclusion, kernel safety, and ARM64 WDK cross-build.

Produces a verifiable JSON artifact at <out>/cpufreq-pep-safety-e2e.json.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time


REPO = Path(__file__).resolve().parents[2]


def align4(n: int) -> int:
    return (n + 3) & ~3


def build_adt_node(name: str, props: list[tuple[str, bytes]], children: list[bytes]) -> bytes:
    all_props = [("name", name.encode("ascii") + b"\x00")] + props
    out = bytearray()
    out += struct.pack("<II", len(all_props), len(children))
    for pname, pval in all_props:
        nb = pname.encode("ascii")
        assert len(nb) < 32, f"prop name too long: {pname}"
        out += nb.ljust(32, b"\x00")
        out += struct.pack("<I", len(pval))
        out += pval
        pad = align4(len(pval)) - len(pval)
        if pad:
            out += b"\x00" * pad
    for ch in children:
        out += ch
    return bytes(out)


def opp_pairs(freqs: list[int], base_mv: int = 650) -> bytes:
    out = bytearray()
    for i, f in enumerate(freqs):
        out += struct.pack("<II", f, base_mv + i * 25)
    return bytes(out)


HARNESS_C = r"""
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "AppleAdtCore.h"
#include "AppleCpuFreqCore.h"
#include "ApplePmpReport.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond, msg) do { \
    g_checks++; \
    if (!(cond)) { \
        fprintf(stderr, "FAIL: %s (line %d)\n", (msg), __LINE__); \
        g_failures++; \
    } \
} while (0)

static uint8_t *load_file(const char *path, uint32_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return NULL; }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *out_len = (uint32_t)sz;
    return buf;
}

/* Simulated cluster hardware register with fail-stop state machine matching
 * AppleCpuFreqPep.c ApplyDomainPStateLocked. */
typedef struct {
    uint64_t reg;
    bool faulted;
    bool force_busy_timeout;
    uint64_t corrupt_xor_mask;
    uint32_t step_trace[32];
    uint32_t step_count;
} sim_cluster;

static int sim_apply(const APPLE_CPUFREQ_SOC_PROFILE *prof, uint32_t dom,
                     sim_cluster *hw, uint32_t desired) {
    const APPLE_CPUFREQ_DOMAIN_DESC *d = &prof->Domains[dom];
    if (hw->faulted) return -3;
    if (desired < d->MinState || desired > d->MaxState) return -1;
    if (hw->force_busy_timeout) {
        hw->faulted = true;
        return -2;
    }
    uint64_t before = hw->reg;
    uint32_t cur = 0;
    if (!AppleCpuFreqDecodePState(before, &cur) || cur < 1u || cur >= APPLE_CPUFREQ_CORE_MAX_STATES) {
        hw->faulted = true;
        return -4;
    }
    while (cur != desired) {
        uint32_t next = 0;
        uint64_t nextReg = 0;
        if (!AppleCpuFreqPlanNextStep(prof, dom, cur, desired, &next))
            return -1;
        if (!AppleCpuFreqEncodePState(prof, dom, hw->reg, next, &nextReg))
            return -1;
        /* Simulate hardware clearing BUSY, accepting next state, toggling APSC_BUSY. */
        hw->reg = (nextReg & ~APPLE_CPUFREQ_PSTATE_BUSY_BIT) ^ hw->corrupt_xor_mask;
        if (hw->step_count < 32u)
            hw->step_trace[hw->step_count++] = next;
        if (!AppleCpuFreqVerifyPStateReadback(prof, before, hw->reg, next)) {
            hw->faulted = true;
            return -4;
        }
        cur = next;
    }
    return 0;
}

/* The PMP and the clock of section 11. Fresh: published again since the last sample. */
static uint64_t g_pmp_ms = 1000u;
static uint64_t g_pmp_stamp = 1u;

static bool
pmp_says(APPLE_CPUFREQ_THERMAL_STATE *ts, APPLE_CPUFREQ_FAST_DIE_ANSWER answer,
         uint32_t effort, uint32_t after_ms, bool fresh)
{
    APPLE_CPUFREQ_FAST_DIE_SAMPLE sample = { answer, effort, 0u };

    g_pmp_ms += after_ms;
    if (fresh)
        g_pmp_stamp++;
    if (answer == AppleCpuFreqFastDieAnswer)
        sample.Stamp = g_pmp_stamp;
    return AppleCpuFreqFastDieUpdate(ts, &sample, g_pmp_ms);
}

static uint32_t
NextUsable(const APPLE_CPUFREQ_DOMAIN_DESC *d, uint32_t s)
{
    do {
        s++;
    } while (s < d->MaxState && (d->SkipStateMask & (1u << s)) != 0u);
    return s;
}

static void
pmp_holds(APPLE_CPUFREQ_THERMAL_STATE *ts, uint32_t effort)
{
    for (int i = 0; i < 40; i++)
        pmp_says(ts, AppleCpuFreqFastDieAnswer, effort, 5u, true);
}

/*
 * The PMP's report table as measured on T8142: entry 1 says that the PMP runs, entry 15 is the
 * effort. A stamp is there only right after a 64-bit read of the same entry's value, else it is 0.
 */
typedef struct {
    uint64_t value[32];
    uint64_t stamp[32];
    int latched;
} sim_ptd;

static uint64_t sim_ptd_read64(void *ctx, uint32_t offset) {
    sim_ptd *t = (sim_ptd *)ctx;
    uint32_t entry = offset / 16u;
    uint64_t v = 0u;

    if (entry < 32u && offset % 16u == 0u) {
        t->latched = (int)entry;
        return t->value[entry];
    }
    if (entry < 32u && t->latched == (int)entry)
        v = (t->stamp[entry] << 10) | 0x201u;   /* the flag bits below it */
    t->latched = -1;
    return v;
}

static uint32_t sim_ptd_read32(void *ctx, uint32_t offset) {
    sim_ptd *t = (sim_ptd *)ctx;

    t->latched = -1;
    return offset / 16u < 32u && offset % 16u == 0u ? (uint32_t)t->value[offset / 16u] : 0u;
}

static void sim_ptd_write64(void *ctx, uint32_t offset, uint64_t value) {
    (void)ctx; (void)offset; (void)value;
    CHECK(false, "reading the effort writes nothing");
}

/* Only the GPU handshake sends messages to the PMP. */
int apple_pmp_protocol_set_device_power(struct apple_pmp_protocol *proto, uint8_t cmd, uint8_t dev_id,
                                        bool enable, uint32_t max_polls,
                                        void (*delay_us)(void *ctx, uint32_t us), void *delay_ctx) {
    (void)proto; (void)cmd; (void)dev_id; (void)enable; (void)max_polls; (void)delay_us; (void)delay_ctx;
    CHECK(false, "reading the effort sends nothing");
    return -1;
}

/* Published only when the effort changes. */
static void sim_ptd_publish(sim_ptd *t, uint32_t effort, uint64_t ms) {
    if (t->value[15] != effort) {
        t->value[15] = effort;
        t->stamp[15] = ms * 24000u;
    }
}

/* What the two drivers do together every few milliseconds. */
static void sim_ask(struct apple_pmp_report *rep, APPLE_CPUFREQ_THERMAL_STATE *ts, uint64_t ms) {
    APPLE_CPUFREQ_FAST_DIE_SAMPLE sample = { AppleCpuFreqFastDieNotRunning, 0u, 0u };
    uint32_t effort = 0u;
    uint64_t stamp = 0u;

    if (apple_pmp_report_fast_die_effort(rep, &effort, &stamp)) {
        sample.Answer = AppleCpuFreqFastDieAnswer;
        sample.Effort = effort;
        sample.Stamp = stamp;
    }
    AppleCpuFreqFastDieUpdate(ts, &sample, ms);
}

/* 11. The effort on its whole way: table, ApplePmp's reader, limit. Wide: the SoC's profile. */
static void test_effort_from_table(const APPLE_CPUFREQ_RESOLVED_PROFILE *rp, bool wide) {
    static const struct { uint32_t id, base; const char *name; } range[2] = {
        { 2u, 1u, "PMP-STATUS" }, { 31u, 15u, "FAST-DIE-CE" } };
    uint8_t *blob = (uint8_t *)calloc(1u, 4096u);
    AURA_PMP_HANDOFF_HEADER *hdr = (AURA_PMP_HANDOFF_HEADER *)blob;
    AURA_PMP_PROP_ENTRY *prop = (AURA_PMP_PROP_ENTRY *)(blob + 2048u);
    struct apple_pmp_soc_profile profile;
    struct apple_pmp_report rep;
    struct apple_pmp_ptd_ops ops;
    APPLE_CPUFREQ_THERMAL_STATE ts;
    sim_ptd ptd;
    uint32_t effort = 1u, count, lost;
    uint64_t stamp = 1u, ms = 1000u;

    CHECK(blob != NULL && sizeof(*hdr) <= 2048u && sizeof(*prop) <= 1024u, "room for the handoff");
    if (blob == NULL)
        return;
    memset(&profile, 0, sizeof(profile));
    profile.running_any = true;
    profile.fast_die_lanes = 2u;
    profile.fast_die_wide = wide;
    memset(&ptd, 0, sizeof(ptd));
    ptd.latched = -1;
    memset(&ops, 0, sizeof(ops));
    ops.ctx = &ptd;
    ops.read32 = sim_ptd_read32;
    ops.read64 = sim_ptd_read64;
    ops.write64 = sim_ptd_write64;
    hdr->Flags = AURA_PMP_FLAG_HAS_PTD;
    hdr->PtdBase = 0x100000u;
    hdr->PtdSize = 0x20000u;
    hdr->PropCount = 1u;
    hdr->PropTableOffset = 2048u;
    strcpy(prop->Name, "ptd-range");
    prop->DataOffset = 3072u;
    prop->DataSize = 64u;
    for (uint32_t i = 0u; i < 2u; i++) {
        const uint32_t w[3] = { range[i].id, range[i].base, 1u };

        memcpy(blob + 3072u + i * 32u, w, sizeof(w));
        strcpy((char *)blob + 3072u + i * 32u + 16u, range[i].name);
    }
    apple_pmp_report_init(&rep, &ops, &profile, hdr, blob);

    CHECK(!apple_pmp_report_fast_die_effort(&rep, &effort, &stamp), "FD-8: a stopped PMP is no answer");
    ptd.value[1] = 1u;
    CHECK(apple_pmp_report_fast_die_effort(&rep, &effort, &stamp) && effort == 0u && stamp == 0u,
          "no publication yet");
    sim_ptd_publish(&ptd, 0x4700u, ms);
    CHECK(apple_pmp_report_fast_die_effort(&rep, &effort, &stamp) && effort == 0x4700u &&
              stamp == ms * 24000u,
          "FD-18: the effort comes with its stamp");

    /* A load: a new effort every 5 ms, as under Linux. The SMC reads 80 C, no step of its own. */
    AppleCpuFreqThermalInit(&ts, &rp->Profile);
    AppleCpuFreqThermalUseFastDie(&ts, &rp->FastDie);
    AppleCpuFreqThermalUpdate(&ts, 800, 300);
    for (int i = 0; i < 200; i++) {
        ms += 5u;
        sim_ptd_publish(&ptd, (0x60u + (uint32_t)(i % 7) * 4u) << 8, ms);
        sim_ask(&rep, &ts, ms);
    }
    count = ts.FastDiePublications;
    CHECK(count >= 199u && ts.FastDieLosses == 0u, "every effort arrives");
    CHECK(ts.MaxState[1] > 2u && ts.MaxState[1] < 20u && ts.MaxState[0] == 9u,
          "and limits the P cluster only");

    /* The load ends. The effort goes to 0 and stays. */
    sim_ptd_publish(&ptd, 0u, ms + 1u);
    for (int i = 0; i < 400; i++) {
        ms += AppleCpuFreqFastDieBusy(&ts) ? 5u : 50u;
        sim_ask(&rep, &ts, ms);
    }
    CHECK(ts.FastDiePublications == count + 1u && ts.FastDieLosses == 0u, "FD-6: one publication, no loss");
    CHECK(ts.MaxState[1] == 20u && ts.MaxState[0] == 9u, "and the clock is free again");

    /* Heavy again: seen by the slow samples too, and it stays while the word does not change. */
    sim_ptd_publish(&ptd, 0x8000u, ms + 1u);
    for (int i = 0; i < 100; i++) {
        ms += 50u;
        sim_ask(&rep, &ts, ms);
        CHECK(ts.MaxState[1] == AppleCpuFreqFastDieState(&rp->Profile, &rp->FastDie, 1u, 0x80u),
              "FD-6: found by a slow sample, in force for 5 s of the same word");
    }
    lost = ts.FastDieLosses;
    ptd.value[1] = 0u;
    ms += 5u;
    sim_ask(&rep, &ts, ms);
    CHECK(ts.FastDieEffort == 0u && ts.FastDieLosses == lost + 1u && ts.MaxState[1] == 20u,
          "FD-2: PMP stopped");
    free(blob);
}

int main(int argc, char **argv) {
    if (argc < 12) {
        fprintf(stderr, "usage: harness <t8142_full> <t8142_binned> <t8142_traildom> "
                        "<t8103_hz> <t8152_child> <corrupt> <cppc_owned> <fastdie> "
                        "<fastdie_no_effort> <fastdie_swapped> <fastdie_no_volts>\n");
        return 2;
    }

    uint32_t len = 0;
    uint8_t *buf = NULL;
    APPLE_CPUFREQ_RESOLVED_PROFILE rp;

    /* 1. T8142 full ADT with P19 dominated (4416 <= 4428) */
    buf = load_file(argv[1], &len);
    CHECK(buf != NULL, "load t8142_full");
    CHECK(AppleAdtDetectChipId(buf, len) == 0x8142u, "t8142 chip-id detected");
    CHECK(AppleCpuFreqResolveProfileFromAdt(0x8142u, buf, len, &rp), "resolve t8142_full");
    CHECK(rp.AdtOppDomainMask == 0x3u, "t8142_full loaded E and P from ADT");
    CHECK(rp.Profile.StepUpOnly == true, "t8142 StepUpOnly enabled");
    CHECK(AppleCpuFreqTransitionTimeoutUs(&rp.Profile) == 2000u, "t8142 timeout 2000us");
    CHECK(rp.Profile.Domains[0].MinState == 2u, "t8142 E MinState == 2");
    CHECK(rp.Profile.Domains[0].MaxState == 9u, "t8142 E MaxState == 9");
    CHECK(AppleCpuFreqStateMhz(&rp.Profile, 0u, 9u) == 3048u, "t8142 E9 == 3048 MHz");
    CHECK(rp.Profile.Domains[1].MinState == 2u, "t8142 P MinState == 2");
    CHECK(rp.Profile.Domains[1].MaxState == 20u, "t8142 P MaxState == 20");
    CHECK((rp.Profile.Domains[1].SkipStateMask & (1u << 19)) != 0u, "t8142 P19 auto-marked dominated");
    CHECK(AppleCpuFreqMhzToNearestState(&rp.Profile, 1u, 4416u) != 19u, "MhzToNearest skips dominated P19");
    CHECK(AppleCpuFreqStateMhz(&rp.Profile, 1u, 20u) == 4464u, "t8142 P20 == 4464 MHz");
    free(buf);

    /* 1a. The Neural Engine's floor on the T8142 P ladder: the lowest usable state that is fast
     *     enough. (The power budgets: drivers/AppleCpuFreqPep/tests/ApplePowerBudgetCoreTests.c.) */
    CHECK(rp.Profile.AneFloor.Mhz == 4176u && rp.Profile.AneFloor.Domain == 1u, "T8142 ANE floor");
    CHECK(AppleCpuFreqStateMhz(&rp.Profile, 1u, AppleCpuFreqStateAtLeast(&rp.Profile, 1u, 4176u)) == 4176u,
          "ANE floor is the 4176 MHz state");
    CHECK(AppleCpuFreqStateAtLeast(&rp.Profile, 1u, 4416u) == 18u &&
          AppleCpuFreqStateAtLeast(&rp.Profile, 1u, 4429u) == 20u, "a floor never is dominated P19");
    CHECK(AppleCpuFreqStateAtLeast(&rp.Profile, 1u, 9999u) == 20u, "a floor ends at MaxState");
    CHECK(AppleCpuFreqStateAtLeast(&rp.Profile, 1u, 1u) == 2u, "a floor starts at MinState");

    /* 1b. Simulated T8142 hardware transitions: ramp up step-by-step, jump down,
     *     boot handoff P1->P2, reject TargetState=1, APSC_BUSY allowed, corrupt-bit fail-stop */
    {
        sim_cluster hw;
        memset(&hw, 0, sizeof(hw));
        hw.reg = 0x40010au; /* J813 P handoff = state 10 */
        CHECK(sim_apply(&rp.Profile, 1u, &hw, 1u) == -1, "T8142 rejects TargetState=1");
        CHECK(!hw.faulted, "invalid caller target does not latch fault");
        CHECK(sim_apply(&rp.Profile, 1u, &hw, 14u) == 0, "T8142 ramp 10->14 succeeds");
        CHECK(hw.step_count == 4u && hw.step_trace[0] == 11u && hw.step_trace[1] == 12u &&
              hw.step_trace[2] == 13u && hw.step_trace[3] == 14u,
              "T8142 ramp up stepped 11,12,13,14");
        hw.step_count = 0;
        CHECK(sim_apply(&rp.Profile, 1u, &hw, 2u) == 0, "T8142 ramp down 14->2 succeeds");
        CHECK(hw.step_count == 1u && hw.step_trace[0] == 2u, "T8142 ramp down jumped directly to 2");

        /* Boot at state 1 (300 MHz floor) -> stepping up to 2 works */
        hw.reg = 0x400101u;
        hw.step_count = 0;
        CHECK(sim_apply(&rp.Profile, 0u, &hw, 2u) == 0, "T8142 boot P1->P2 succeeds");
        CHECK(hw.step_count == 1u && hw.step_trace[0] == 2u, "T8142 P1->P2 took 1 step");

        /* APSC_BUSY bit toggling is permitted; DESIRED2 or unrelated control bit flip is rejected */
        CHECK(AppleCpuFreqVerifyPStateReadback(&rp.Profile, 0x40010au,
              (0x40010bu | APPLE_CPUFREQ_PSTATE_SET_BIT | APPLE_CPUFREQ_PSTATE_APSC_BUSY_BIT), 11u),
              "T8142 allows SET + APSC_BUSY");
        CHECK(!AppleCpuFreqVerifyPStateReadback(&rp.Profile, 0x40010au,
              (0x40010bu | APPLE_CPUFREQ_PSTATE_SET_BIT | (UINT64_C(1) << 12)), 11u),
              "T8142 rejects unexpected DESIRED2 mutation");
        CHECK(!AppleCpuFreqVerifyPStateReadback(&rp.Profile, 0x40010au,
              ((0x40010bu | APPLE_CPUFREQ_PSTATE_SET_BIT) ^ (UINT64_C(1) << 22)), 11u),
              "T8142 rejects unrelated control bit 22 mutation");
        CHECK(!AppleCpuFreqVerifyPStateReadback(&rp.Profile, 0x40010au,
              (0x40010bu | APPLE_CPUFREQ_PSTATE_SET_BIT | APPLE_CPUFREQ_PSTATE_BUSY_BIT), 11u),
              "T8142 rejects BUSY still set");

        /* Fail-stop latch on corrupt readback */
        hw.reg = 0x40010au;
        hw.corrupt_xor_mask = (UINT64_C(1) << 22);
        CHECK(sim_apply(&rp.Profile, 1u, &hw, 12u) == -4, "corrupt readback fails transition");
        CHECK(hw.faulted, "corrupt readback latches per-cluster fault");
        hw.corrupt_xor_mask = 0;
        CHECK(sim_apply(&rp.Profile, 1u, &hw, 10u) == -3, "faulted cluster refuses further writes");

        /* Fail-stop latch on BUSY timeout */
        memset(&hw, 0, sizeof(hw));
        hw.reg = 0x40010au;
        hw.force_busy_timeout = true;
        CHECK(sim_apply(&rp.Profile, 1u, &hw, 11u) == -2, "BUSY timeout fails");
        CHECK(hw.faulted, "BUSY timeout latches fault");
        hw.force_busy_timeout = false;
        CHECK(sim_apply(&rp.Profile, 1u, &hw, 11u) == -3, "timed-out cluster stays fail-stopped");
    }

    /* 2. T8142 binned / shorter ADT (E caps at 6, P caps at 14) */
    buf = load_file(argv[2], &len);
    CHECK(buf != NULL, "load t8142_binned");
    CHECK(AppleCpuFreqResolveProfileFromAdt(0x8142u, buf, len, &rp), "resolve t8142_binned");
    CHECK(rp.AdtOppDomainMask == 0x3u, "t8142_binned loaded both from ADT");
    CHECK(rp.Profile.Domains[0].MaxState == 6u, "binned E capped at state 6");
    CHECK(rp.Profile.Domains[1].MaxState == 14u, "binned P capped at state 14");
    CHECK(rp.Profile.Domains[0].ThermalMaxState[0] == 6u &&
          rp.Profile.Domains[0].ThermalMaxState[1] == 6u,
          "binned E thermal ceilings clamped <= 6");
    CHECK(rp.Profile.Domains[1].ThermalMaxState[0] == 14u &&
          rp.Profile.Domains[1].ThermalMaxState[1] == 12u,
          "binned P thermal ceilings clamped <= 14");
    {
        APPLE_CPUFREQ_THERMAL_STATE ts;
        AppleCpuFreqThermalInit(&ts, &rp.Profile);
        CHECK(ts.MaxState[0] == 6u && ts.MaxState[1] == 14u, "thermal init respects ADT cap");
    }
    free(buf);

    /* 3. T8142 trailing-dominated P19 (ends at P19=4416 <= P18=4428) */
    buf = load_file(argv[3], &len);
    CHECK(buf != NULL, "load t8142_traildom");
    CHECK(AppleCpuFreqResolveProfileFromAdt(0x8142u, buf, len, &rp), "resolve t8142_traildom");
    CHECK(rp.Profile.Domains[1].MaxState == 18u, "trailing dominated P19 trimmed to P18");
    CHECK(AppleCpuFreqStateMhz(&rp.Profile, 1u, 18u) == 4428u, "P18 MHz == 4428");
    free(buf);

    /* 4. T8103 (M1 Air) Hz ADT with 15 P-states -> capped at qualified P12 (2988 MHz) */
    buf = load_file(argv[4], &len);
    CHECK(buf != NULL, "load t8103_hz");
    CHECK(AppleAdtDetectChipId(buf, len) == 0x8103u, "t8103 chip-id detected");
    CHECK(AppleCpuFreqResolveProfileFromAdt(0x8103u, buf, len, &rp), "resolve t8103_hz");
    CHECK(rp.AdtOppDomainMask == 0x3u, "t8103 Hz tables loaded");
    CHECK(rp.Profile.Domains[0].MinState == 1u && rp.Profile.Domains[0].MaxState == 5u, "t8103 E 1..5");
    CHECK(AppleCpuFreqStateMhz(&rp.Profile, 0u, 5u) == 2064u, "t8103 E5 == 2064 MHz from Hz");
    CHECK(rp.Profile.Domains[1].MinState == 1u && rp.Profile.Domains[1].MaxState == 12u,
          "t8103 P capped at qualified P12 despite 15 ADT entries");
    CHECK(AppleCpuFreqStateMhz(&rp.Profile, 1u, 12u) == 2988u, "t8103 P12 == 2988 MHz from Hz");
    CHECK(AppleCpuFreqTransitionTimeoutUs(&rp.Profile) == 400u, "t8103 timeout 400us");
    CHECK(rp.Profile.StepUpOnly == false && rp.Profile.HasDesired2 == true, "t8103 direct jump + DESIRED2");
    {
        sim_cluster hw;
        memset(&hw, 0, sizeof(hw));
        hw.reg = 0x00001001u;
        CHECK(sim_apply(&rp.Profile, 1u, &hw, 12u) == 0, "t8103 direct jump 1->12 succeeds");
        CHECK(hw.step_count == 1u && hw.step_trace[0] == 12u, "t8103 jumped in 1 step");
        CHECK(((hw.reg >> 12) & 0xFu) == 12u, "t8103 updated DESIRED2");
    }
    free(buf);

    /* 5. T8152 (M6) on /arm-io/pmgr-child with explicit cpu-perf-state0-index = 2 */
    buf = load_file(argv[5], &len);
    CHECK(buf != NULL, "load t8152_child");
    CHECK(AppleCpuFreqResolveProfileFromAdt(0x8152u, buf, len, &rp), "resolve t8152_child");
    CHECK(rp.AdtOppDomainMask == 0x3u, "t8152 pmgr-child loaded");
    CHECK(rp.Profile.Domains[0].MinState == 2u && rp.Profile.Domains[0].MaxState == 8u, "t8152 E 2..8");
    CHECK(rp.Profile.Domains[1].MinState == 2u && rp.Profile.Domains[1].MaxState == 21u, "t8152 P 2..21");
    CHECK(AppleCpuFreqStateMhz(&rp.Profile, 1u, 21u) == 4788u, "t8152 P21 == 4788 MHz");
    free(buf);

    /* 6. Corrupt / adversarial ADT -> safe fallback to static profile */
    buf = load_file(argv[6], &len);
    CHECK(buf != NULL, "load corrupt");
    CHECK(AppleCpuFreqResolveProfileFromAdt(0x8142u, buf, len, &rp), "corrupt ADT falls back cleanly");
    CHECK(rp.AdtOppDomainMask == 0u, "corrupt OPP tables rejected");
    CHECK(rp.Profile.Domains[0].MinState == 2u && rp.Profile.Domains[0].MaxState == 9u,
          "fallback E static ladder intact");
    CHECK(rp.Profile.Domains[1].MinState == 2u && rp.Profile.Domains[1].MaxState == 20u,
          "fallback P static ladder intact");
    /* Truncated / NULL ADT also safe */
    CHECK(AppleCpuFreqResolveProfileFromAdt(0x8142u, buf, 16u, &rp), "truncated ADT falls back");
    CHECK(AppleCpuFreqResolveProfileFromAdt(0x8142u, NULL, 0u, &rp), "NULL ADT falls back");
    free(buf);

    /* 7. Retired /chosen/aura,windows-cppc-v1 = 1 (Aura PR #1115 retired hv_cppc):
     *    PEP must ignore the stale property and resolve the profile normally. */
    buf = load_file(argv[7], &len);
    CHECK(buf != NULL, "load cppc_owned");
    CHECK(AppleCpuFreqResolveProfileFromAdt(0x8142u, buf, len, &rp),
          "PEP ignores retired aura,windows-cppc-v1 and resolves profile");
    CHECK(rp.AdtOppDomainMask == 0x3u, "retired cppc-v1 ADT still loads OPP tables");
    free(buf);

    /* 8. Platform idle residency: generic-timer ticks -> 100 ns units */
    CHECK(AppleCpuFreqTicksTo100ns(24000000u, 24000000u) == 10000000u, "1 s at 24 MHz == 10^7");
    CHECK(AppleCpuFreqTicksTo100ns(24u, 24000000u) == 10u, "24 ticks at 24 MHz == 1 us");
    CHECK(AppleCpuFreqTicksTo100ns(1u, 24000000u) == 0u, "sub-100ns rounds down");
    CHECK(AppleCpuFreqTicksTo100ns(12345u, 0u) == 0u, "zero frequency reports 0");
    CHECK(AppleCpuFreqTicksTo100ns(UINT64_C(24000000) * 86400u * 365u, 24000000u) ==
              UINT64_C(10000000) * 86400u * 365u, "a year at 24 MHz is exact");
    CHECK(AppleCpuFreqTicksTo100ns(UINT64_MAX, 24000000u) ==
              (UINT64_MAX / 24000000u) * 10000000u +
              (UINT64_MAX % 24000000u) * 10000000u / 24000000u, "UINT64_MAX ticks do not overflow");
    CHECK(AppleCpuFreqTicksTo100ns(UINT64_MAX, 1u) == UINT64_MAX, "1 Hz saturates");

    /* 9. Unified M1-M6 Deep Sleep Coordinator failure-mode verification:
     *    FM-PEP-1: 36-bit (M1/M2) vs 42-bit (M3/M4/M5/M6) ADT PA from ID_AA64MMFR0_EL1.
     *    FM-PEP-2: SMC thermal/LPM polling paused whenever DisplayOff || LowPowerEpoch.
     *    FM-PEP-4: Platform State 1 (SoCDeepSleep) VETOED unless Prepared && (LowPowerEpoch || DisplayOff).
     *    FM-PEP-5: Idempotent PREPARE/RESUME across overlapping DisplayOff & LowPowerEpoch edges.
     *    FM-PEP-6: Legacy Aura EL2 (no HV_AURA_CAP_SOC_SLEEP) exposes only 1 platform state and falls back to AURASTBY.
     *    FM-PEP-7: Min-OPP clamp active across all 14 M1-M6 profiles (incl. T8142 and 3-cluster T6031).
     *    FM-PEP-8: Deep sleep entry count & monotonic tick accumulation.
     *    FM-PEP-9: Out-of-range PlatformState/ProcessorState rejected. */
    {
        /* FM-PEP-1: 36-bit PARange=1 -> 0xF30000000, 42-bit PARange=3 -> 0x5300000000 */
        CHECK(AppleAdtAuraEl2PaFromMmfr0(1ULL) == APPLE_ADT_AURA_EL2_PA_36BIT,
              "FM-PEP-1: 36-bit M1/M2 ADT PA selected via Mmfr0");
        CHECK(AppleAdtAuraEl2PaFromMmfr0(3ULL) == APPLE_ADT_AURA_EL2_PA_42BIT,
              "FM-PEP-1: 42-bit M3-M6 ADT PA selected via Mmfr0");

        /* FM-PEP-6: Caps without HV_AURA_CAP_VALID or without HV_AURA_CAP_SOC_SLEEP */
        APPLE_CPUFREQ_SLEEP_STATE slp;
        AppleCpuFreqSleepInit(&slp, 0ULL, false);
        CHECK(AppleCpuFreqSleepPlatformStateCount(&slp) == 1u, "FM-PEP-6: invalid caps -> 1 platform state");
        CHECK(!slp.HasDeepWfi && !slp.HasStandbyWake && !slp.HasSocSleep, "FM-PEP-6: invalid caps clear all flags");

        /* Legacy caps: DEEP_WFI + STANDBY_WAKE, no SOC_SLEEP */
        AppleCpuFreqSleepInit(&slp, (UINT64_C(1) << 63) | 0x3ULL, false);
        CHECK(AppleCpuFreqSleepPlatformStateCount(&slp) == 1u, "FM-PEP-6: legacy caps -> 1 platform state");
        CHECK(slp.HasDeepWfi && slp.HasStandbyWake && !slp.HasSocSleep, "FM-PEP-6: legacy flags set");
        CHECK(AppleCpuFreqSleepUpdateEpoch(&slp, true, false) == APPLE_CPUFREQ_SLEEP_ACT_STBY_ENTER,
              "FM-PEP-6: legacy display off -> AURASTBY ENTER");
        CHECK(AppleCpuFreqSleepUpdateEpoch(&slp, true, true) == APPLE_CPUFREQ_SLEEP_ACT_NONE,
              "FM-PEP-5: legacy overlapping LPE does not duplicate ENTER");
        CHECK(AppleCpuFreqSleepUpdateEpoch(&slp, false, true) == APPLE_CPUFREQ_SLEEP_ACT_NONE,
              "FM-PEP-5: legacy display on while LPE active holds standby");
        CHECK(AppleCpuFreqSleepUpdateEpoch(&slp, false, false) == APPLE_CPUFREQ_SLEEP_ACT_STBY_EXIT,
              "FM-PEP-6: legacy wake -> AURASTBY EXIT");

        /* StandbyWakeDisable=1 suppresses both AURASTBY and AURASLP */
        AppleCpuFreqSleepInit(&slp, (UINT64_C(1) << 63) | 0x7ULL, true);
        CHECK(AppleCpuFreqSleepPlatformStateCount(&slp) == 1u, "FM-PEP-6: StandbyWakeDisable suppresses State 1");
        CHECK(!slp.HasSocSleep && !slp.HasStandbyWake && slp.HasDeepWfi,
              "FM-PEP-6: StandbyWakeDisable keeps DeepWfi only");

        /* Full Aura EL2 Deep Sleep caps: VALID | DEEP_WFI | STANDBY_WAKE | SOC_SLEEP */
        AppleCpuFreqSleepInit(&slp, (UINT64_C(1) << 63) | 0x7ULL, false);
        CHECK(AppleCpuFreqSleepPlatformStateCount(&slp) == 2u, "FM-PEP-6: SOC_SLEEP advertises 2 platform states");
        CHECK(!AppleCpuFreqSleepShouldPausePoll(&slp), "FM-PEP-2: active state does not pause SMC poll");
        CHECK(!AppleCpuFreqSleepShouldClampMinOpp(&slp), "FM-PEP-7: active state does not clamp OPP");

        /* FM-PEP-4: Platform State 1 MUST veto while active / unprepared */
        uint32_t veto = 99u;
        CHECK(AppleCpuFreqSleepTestIdle(&slp, 0u, 0u, &veto) && veto == 0u,
              "State 0 allowed when active");
        CHECK(AppleCpuFreqSleepTestIdle(&slp, 1u, 0u, &veto) && veto == 0u,
              "State 0 allowed from C2 Deep WFI");
        CHECK(AppleCpuFreqSleepTestIdle(&slp, 0u, 1u, &veto) && veto == 1u,
              "FM-PEP-4: State 1 VETOED while display on & LPE off");
        CHECK(!AppleCpuFreqSleepTestIdle(&slp, 2u, 0u, &veto),
              "FM-PEP-9: invalid ProcessorState rejected");
        CHECK(!AppleCpuFreqSleepTestIdle(&slp, 0u, 2u, &veto),
              "FM-PEP-9: invalid PlatformState >= 2 rejected");

        /* Display OFF -> AURASLP PREPARE (1), poll paused, min OPP clamped */
        CHECK(AppleCpuFreqSleepUpdateEpoch(&slp, true, false) == APPLE_CPUFREQ_SLEEP_ACT_SOC_PREPARE,
              "FM-PEP-5: display off -> AURASLP PREPARE");
        CHECK(AppleCpuFreqSleepShouldPausePoll(&slp), "FM-PEP-2: display off pauses 200ms SMC poll");
        CHECK(AppleCpuFreqSleepShouldClampMinOpp(&slp), "FM-PEP-7: display off clamps min OPP");
        /* Before PREPARE succeeds, State 1 is still vetoed */
        CHECK(AppleCpuFreqSleepTestIdle(&slp, 1u, 1u, &veto) && veto == 1u,
              "FM-PEP-4: State 1 vetoed until PREPARE acknowledged");
        AppleCpuFreqSleepSetPrepared(&slp, true);
        CHECK(AppleCpuFreqSleepTestIdle(&slp, 0u, 1u, &veto) && veto == 0u,
              "FM-PEP-4: State 1 allowed when Prepared && DisplayOff");
        CHECK(AppleCpuFreqSleepTestIdle(&slp, 1u, 1u, &veto) && veto == 0u,
              "FM-PEP-4: State 1 allowed from C2 when Prepared && DisplayOff");

        /* Overlapping LowPowerEpoch enter must not double-PREPARE */
        CHECK(AppleCpuFreqSleepUpdateEpoch(&slp, true, true) == APPLE_CPUFREQ_SLEEP_ACT_NONE,
              "FM-PEP-5: LPE enter while DisplayOff does not double-PREPARE");
        /* Display turns on while LPE still active -> stay prepared, stay paused */
        CHECK(AppleCpuFreqSleepUpdateEpoch(&slp, false, true) == APPLE_CPUFREQ_SLEEP_ACT_NONE,
              "FM-PEP-5: Display ON while LPE still active does not premature RESUME");
        CHECK(AppleCpuFreqSleepShouldPausePoll(&slp), "FM-PEP-2: LPE alone pauses SMC poll");
        CHECK(AppleCpuFreqSleepTestIdle(&slp, 0u, 1u, &veto) && veto == 0u,
              "FM-PEP-4: State 1 allowed while Prepared && LowPowerEpoch");

        /* FM-PEP-8: Record deep sleep entries and monotonic tick accumulation */
        AppleCpuFreqSleepRecordDeepEntry(&slp, 1000u, 25000u);
        AppleCpuFreqSleepRecordDeepEntry(&slp, 50000u, 40000u); /* backwards guard */
        CHECK(slp.DeepSleepEntries == 2u, "FM-PEP-8: two deep sleep entries counted");
        CHECK(slp.DeepSleepTicks == 24000u, "FM-PEP-8: monotonic ticks accumulated safely");

        /* LPE exits while Display ON -> AURASLP RESUME (3), State 1 immediately vetoed again */
        CHECK(AppleCpuFreqSleepUpdateEpoch(&slp, false, false) == APPLE_CPUFREQ_SLEEP_ACT_SOC_RESUME,
              "FM-PEP-5: wake -> AURASLP RESUME");
        CHECK(!slp.Prepared, "FM-PEP-4: RESUME clears Prepared");
        CHECK(!AppleCpuFreqSleepShouldPausePoll(&slp), "FM-PEP-2: wake resumes SMC poll");
        CHECK(AppleCpuFreqSleepTestIdle(&slp, 0u, 1u, &veto) && veto == 1u,
              "FM-PEP-4: State 1 vetoed immediately on wake");

        /* FM-PEP-7: Verify all M1-M6 profiles including Ultra dual-die and T6051 resolve & have valid MinState */
        static const uint32_t kAllChips[] = {
            0x8103u, 0x6000u, 0x6001u, 0x6002u,
            0x8112u, 0x6020u, 0x6021u, 0x6022u,
            0x8122u, 0x6030u, 0x6031u, 0x6032u, 0x6034u,
            0x8132u, 0x6040u, 0x6041u,
            0x8142u, 0x6050u, 0x6051u, 0x8152u
        };
        for (size_t ci = 0; ci < sizeof(kAllChips) / sizeof(kAllChips[0]); ci++) {
            const APPLE_CPUFREQ_SOC_PROFILE *p = AppleCpuFreqProfileForChipId(kAllChips[ci]);
            CHECK(p != NULL && p->DomainCount >= 2u && p->DomainCount <= APPLE_CPUFREQ_CORE_MAX_DOMAINS,
                  "FM-PEP-7: every M1-M6 profile exists with valid domain count");
            if (p != NULL) {
                for (uint32_t di = 0; di < p->DomainCount; di++) {
                    CHECK(p->Domains[di].MinState >= 1u &&
                          p->Domains[di].MinState <= p->Domains[di].MaxState,
                          "FM-PEP-7: domain MinState <= MaxState");
                }
            }
        }
    }

    /* 10. Dual-die Ultra (T6002, T6022, T6032) + T6051 (M5 Max) profiles & DIE1 ACPI path parsing */
    {
        const APPLE_CPUFREQ_SOC_PROFILE *p6051 = AppleCpuFreqProfileForChipId(0x6051u);
        const APPLE_CPUFREQ_SOC_PROFILE *p6002 = AppleCpuFreqProfileForChipId(0x6002u);
        const APPLE_CPUFREQ_SOC_PROFILE *p6022 = AppleCpuFreqProfileForChipId(0x6022u);
        const APPLE_CPUFREQ_SOC_PROFILE *p6032 = AppleCpuFreqProfileForChipId(0x6032u);
        const APPLE_CPUFREQ_SOC_PROFILE *p6021 = AppleCpuFreqProfileForChipId(0x6021u);
        CHECK(p6051 != NULL && p6051->ChipId == 0x6051u && p6051->DomainCount == 3u && p6051->MaxCpus == 18u,
              "T6051 profile has 3 domains and 18 CPUs");
        CHECK(p6002 != NULL && p6002->ChipId == 0x6002u && p6002->DomainCount == 6u && p6002->MaxCpus == 20u &&
              p6002->HasDesired2 == true,
              "T6002 M1 Ultra profile has 6 domains, 20 CPUs, HasDesired2");
        CHECK(p6022 != NULL && p6022->ChipId == 0x6022u && p6022->DomainCount == 6u && p6022->MaxCpus == 24u &&
              p6022->HasStatusCurPs == true && p6022->HasDesired2 == false,
              "T6022 M2 Ultra profile has 6 domains, 24 CPUs, HasStatusCurPs");
        CHECK(p6032 != NULL && p6032->ChipId == 0x6032u && p6032->DomainCount == 6u && p6032->MaxCpus == 32u &&
              p6032->HasStatusCurPs == true && p6032->HasDesired2 == false,
              "T6032 M3 Ultra profile has 6 domains, 32 CPUs, HasStatusCurPs");

        if (p6002 != NULL && p6022 != NULL && p6032 != NULL) {
            for (uint32_t d = 0u; d < 3u; d++) {
                CHECK(p6002->Domains[d + 3u].BasePa == p6002->Domains[d].BasePa + UINT64_C(0x2000000000),
                      "T6002 die-1 domain BasePa is die-0 + 0x20_0000_0000");
                CHECK(p6022->Domains[d + 3u].BasePa == p6022->Domains[d].BasePa + UINT64_C(0x2000000000),
                      "T6022 die-1 domain BasePa is die-0 + 0x20_0000_0000");
                CHECK(p6032->Domains[d + 3u].BasePa == p6032->Domains[d].BasePa + UINT64_C(0x2000000000),
                      "T6032 die-1 domain BasePa is die-0 + 0x20_0000_0000");
            }
        }

        /* Helper to convert ASCII path to UTF-16 and run AppleCpuFreqIdentifyAcpiProcessor */
        struct {
            const APPLE_CPUFREQ_SOC_PROFILE *prof;
            const char *path;
            bool expect_ok;
            uint32_t expect_uid;
            uint32_t expect_dom;
            const char *desc;
        } path_cases[] = {
            /* T6002 DIE0 + DIE1.CL1<d>.C1<uu> + Mu DIE1.CL08..10.C0<uu> */
            { p6002, "\\_SB.DIE0.CL00.C000", true,  0u,  0u, "T6002 DIE0 ECPU0 C000" },
            { p6002, "\\_SB.DIE0.CL02.C009", true,  9u,  2u, "T6002 DIE0 PCPU1 C009" },
            { p6002, "\\_SB.DIE1.CL10.C110", true,  10u, 3u, "T6002 DIE1 CL10 C110 -> dom 3" },
            { p6002, "\\_SB.DIE1.CL11.C114", true,  14u, 4u, "T6002 DIE1 CL11 C114 -> dom 4" },
            { p6002, "\\_SB.DIE1.CL12.C119", true,  19u, 5u, "T6002 DIE1 CL12 C119 -> dom 5" },
            { p6002, "\\_SB.DIE1.CL08.C010", true,  10u, 3u, "T6002 Mu DIE1 CL08 C010 -> dom 3" },
            { p6002, "\\_SB.DIE1.CL09.C015", true,  15u, 4u, "T6002 Mu DIE1 CL09 C015 -> dom 4" },
            { p6002, "\\_SB.DIE1.CL10.C019", true,  19u, 5u, "T6002 Mu DIE1 CL10 C019 -> dom 5" },
            /* T6022 DIE1 up to UID 23 */
            { p6022, "\\_SB.DIE1.CL10.C112", true,  12u, 3u, "T6022 DIE1 CL10 C112 -> dom 3" },
            { p6022, "\\_SB.DIE1.CL12.C123", true,  23u, 5u, "T6022 DIE1 CL12 C123 -> dom 5" },
            { p6022, "\\_SB.DIE1.CL10.C023", true,  23u, 5u, "T6022 Mu DIE1 CL10 C023 -> dom 5" },
            /* T6032 M3 Ultra DIE0 + DIE1 up to UID 31 */
            { p6032, "\\_SB.DIE0.CL02.C015", true,  15u, 2u, "T6032 DIE0 CL02 C015 -> dom 2" },
            { p6032, "\\_SB.DIE1.CL10.C116", true,  16u, 3u, "T6032 DIE1 CL10 C116 -> dom 3" },
            { p6032, "\\_SB.DIE1.CL11.C125", true,  25u, 4u, "T6032 DIE1 CL11 C125 -> dom 4" },
            { p6032, "\\_SB.DIE1.CL12.C131", true,  31u, 5u, "T6032 DIE1 CL12 C131 -> dom 5" },
            { p6032, "\\_SB.DIE1.CL10.C031", true,  31u, 5u, "T6032 Mu DIE1 CL10 C031 -> dom 5" },
            { p6032, "\\_SB.DIE1.CL12.C132", false, 0u,  0u, "T6032 UID 32 >= MaxCpus rejected" },
            /* T6051 flexible single-die paths */
            { p6051, "\\_SB.DIE0.CL02.C017", true,  17u, 2u, "T6051 DIE0 PCPU0 C017" },
            { p6051, "\\_SB.SOC.CLU2.CP17",  true,  17u, 2u, "T6051 SOC CLU2 CP17" },
            /* Negative fail-closed cases */
            { p6021, "\\_SB.DIE1.CL10.C100", false, 0u,  0u, "DIE1 rejected on single-die T6021" },
            { p6051, "\\_SB.DIE1.CL10.C100", false, 0u,  0u, "DIE1 rejected on single-die T6051" },
            { p6002, "\\_SB.DIE1.CL13.C110", false, 0u,  0u, "T6002 DIE1 CL13 out of domain range" },
            { p6002, "\\_SB.DIE1.CL12.C120", false, 0u,  0u, "T6002 UID 20 >= MaxCpus rejected" },
            { p6002, "\\_SB.DIE0.CL10.C110", false, 0u,  0u, "DIE0 + CL1x mismatch rejected" },
            { p6002, "\\_SB.DIE1.CL00.C000", false, 0u,  0u, "DIE1 + CL00 (<8) mismatch rejected" },
        };
        for (size_t pi = 0; pi < sizeof(path_cases) / sizeof(path_cases[0]); pi++) {
            uint16_t u16[64];
            size_t plen = strlen(path_cases[pi].path);
            uint32_t uid = 999u, dom = 999u;
            for (size_t ci = 0; ci < plen; ci++)
                u16[ci] = (uint16_t)(unsigned char)path_cases[pi].path[ci];
            bool ok = AppleCpuFreqIdentifyAcpiProcessor(path_cases[pi].prof, u16, plen, &uid, &dom);
            CHECK(ok == path_cases[pi].expect_ok, path_cases[pi].desc);
            if (ok && path_cases[pi].expect_ok) {
                CHECK(uid == path_cases[pi].expect_uid && dom == path_cases[pi].expect_dom,
                      path_cases[pi].desc);
            }
        }
    }

    /* 11. The PMP's fast die-temperature limit (AppleCpuFreqCore.h, FD-1 to FD-8) */
    {
        APPLE_CPUFREQ_THERMAL_STATE ts, base;
        uint32_t e, prev, held;

        buf = load_file(argv[8], &len);
        CHECK(buf != NULL, "load fastdie");
        CHECK(AppleCpuFreqResolveProfileFromAdt(0x8142u, buf, len, &rp), "resolve fastdie");
        free(buf);
        CHECK(rp.FastDie.Present, "fast limit found");

        for (uint32_t d = 0u; d < 2u; d++) {
            const APPLE_CPUFREQ_DOMAIN_DESC *desc = &rp.Profile.Domains[d];
            CHECK(AppleCpuFreqFastDieState(&rp.Profile, &rp.FastDie, d, 0u) == desc->MaxState,
                  "FD-5: effort 0 is no limit");
            CHECK(AppleCpuFreqFastDieState(&rp.Profile, &rp.FastDie, d, 255u) == desc->MinState,
                  "FD-5: effort 255 is MinState, not below");
            prev = desc->MaxState;
            for (e = 0u; e <= 255u; e++) {
                uint32_t s = AppleCpuFreqFastDieState(&rp.Profile, &rp.FastDie, d, e);
                CHECK(s <= prev && s >= desc->MinState, "more effort never gives a higher state");
                CHECK((desc->SkipStateMask & (1u << s)) == 0u, "FD-5: never a dominated state");
                prev = s;
            }
        }

        test_effort_from_table(&rp, true);
        test_effort_from_table(&rp, false);

        /* FD-1: a running PMP whose effort stays 0 up to 120 C, as seen on this machine. */
        AppleCpuFreqThermalInit(&ts, &rp.Profile);
        AppleCpuFreqThermalInit(&base, &rp.Profile);
        AppleCpuFreqThermalUseFastDie(&ts, &rp.FastDie);
        CHECK(!AppleCpuFreqFastDieWanted(&ts), "a cool die needs no samples");
        for (int32_t t = 400; t <= 1200; t += 5) {
            AppleCpuFreqThermalUpdate(&ts, t, 300);
            AppleCpuFreqThermalUpdate(&base, t, 300);
            CHECK(AppleCpuFreqFastDieWanted(&ts) == (t >= 700), "asked from 70 C on");
            pmp_holds(&ts, 0u);
            CHECK(ts.Level == base.Level && ts.MaxState[0] == base.MaxState[0] &&
                      ts.MaxState[1] == base.MaxState[1],
                  "FD-1: effort 0 changes nothing at any temperature");
        }
        CHECK(ts.MaxState[1] == 9u && ts.MaxState[0] == 5u, "FD-1: the SMC steps hold the hot die");

        /* FD-1 for everything else: any temperature, any answer, any effort, any delay. */
        AppleCpuFreqThermalInit(&ts, &rp.Profile);
        AppleCpuFreqThermalInit(&base, &rp.Profile);
        AppleCpuFreqThermalUseFastDie(&ts, &rp.FastDie);
        {
            uint32_t rng = 1u, lower = 0u, skin = 300u;
            int32_t die = 600;
            bool ok = true, order = true, state = true;

            for (int i = 0; i < 400000; i++) {
                uint32_t r = (rng = rng * 1664525u + 1013904223u) >> 8;
                uint32_t r2 = (rng = rng * 1664525u + 1013904223u) >> 8;

                if (r % 40u == 0u) {
                    die += (int32_t)(r2 % 101u) - 50;
                    die = die < 300 ? 300 : die > 1200 ? 1200 : die;
                    skin = 300u + r2 % 300u;
                    if (AppleCpuFreqThermalUpdate(&ts, die, (int32_t)skin) !=
                        AppleCpuFreqThermalUpdate(&base, die, (int32_t)skin))
                        order = false;
                } else {
                    pmp_says(&ts, (r % 16u) < 13u ? AppleCpuFreqFastDieAnswer
                                                  : (APPLE_CPUFREQ_FAST_DIE_ANSWER)(r2 % 4u),
                             (r2 & 0x700u) == 0u ? 0u : r2 & 0xFFFFu, 5u + (r2 >> 16) % 90u, (r & 3u) != 0u);
                }
                order = order && ts.Level == base.Level;
                for (uint32_t d = 0u; d < 2u; d++) {
                    const APPLE_CPUFREQ_DOMAIN_DESC *desc = &rp.Profile.Domains[d];

                    ok = ok && ts.MaxState[d] <= base.MaxState[d];
                    state = state && ts.MaxState[d] >= desc->MinState &&
                            (ts.MaxState[d] == base.MaxState[d] ||
                             (desc->SkipStateMask & (1u << ts.MaxState[d])) == 0u);
                    lower += ts.MaxState[d] < base.MaxState[d] ? 1u : 0u;
                }
            }
            CHECK(ok, "FD-1: never above the SMC steps");
            CHECK(order, "FD-1: the steps themselves do not notice the PMP");
            CHECK(state, "FD-5: never below MinState or on a dominated state");
            CHECK(lower > 100000u, "and the PMP did lower the ceilings");
        }

        /* From here on the SMC reads 80 C: no step of its own, every ceiling below is the PMP's. */
        AppleCpuFreqThermalInit(&ts, &rp.Profile);
        AppleCpuFreqThermalUseFastDie(&ts, &rp.FastDie);
        AppleCpuFreqThermalUpdate(&ts, 800, 300);
        CHECK(!pmp_says(&ts, AppleCpuFreqFastDieAnswer, 128u << 8, 5u, true) && ts.MaxState[1] == 20u,
              "FD-2: the first stamp may be of any age");
        held = AppleCpuFreqFastDieState(&rp.Profile, &rp.FastDie, 1u, 128u);
        CHECK(pmp_says(&ts, AppleCpuFreqFastDieAnswer, 128u << 8, 5u, true) && ts.MaxState[1] == held &&
                  held < 20u && held > 2u,
              "FD-7: down at once");
        CHECK(ts.MaxState[0] == 9u, "lane 1 limits the P cluster only");
        pmp_holds(&ts, 128u);
        CHECK(ts.MaxState[0] < 9u && ts.MaxState[1] == 20u, "lane 0 limits the E cluster only");

        /* The way up */
        pmp_holds(&ts, 255u << 8);
        CHECK(ts.MaxState[1] == rp.Profile.Domains[1].MinState && ts.MaxState[0] == 9u, "at the bottom");
        prev = ts.MaxState[1];
        for (e = 0u; ts.MaxState[1] != 20u && e < 40u; e++) {
            uint32_t up = NextUsable(&rp.Profile.Domains[1], prev);

            CHECK(AppleCpuFreqFastDieBusy(&ts), "sampling goes on until the ceiling is up");
            CHECK(!pmp_says(&ts, AppleCpuFreqFastDieNoAnswer, 0u, 5u, false) && ts.MaxState[1] == prev,
                  "FD-7: no answer, no rise");
            pmp_says(&ts, AppleCpuFreqFastDieAnswer, 0u, 5u, e == 0u);
            CHECK(ts.MaxState[1] == up, "FD-7: one usable state per answer");
            prev = ts.MaxState[1];
        }
        CHECK(ts.MaxState[1] == 20u && !AppleCpuFreqFastDieBusy(&ts) && ts.FastDieLosses == 0u, "up again");

        /* Same word for 10 s: in force while the die is hot, dropped once it is cool. */
        pmp_holds(&ts, 128u << 8);
        for (int i = 0; i < 2000; i++)
            pmp_says(&ts, AppleCpuFreqFastDieAnswer, 128u << 8, 5u, false);
        CHECK(ts.MaxState[1] == held && ts.FastDieLosses == 0u, "FD-6: a steady effort is no silence");
        AppleCpuFreqThermalUpdate(&ts, 600, 300);
        CHECK(ts.MaxState[1] == held && AppleCpuFreqFastDieWanted(&ts), "a cool die alone does not end it");
        pmp_says(&ts, AppleCpuFreqFastDieAnswer, 128u << 8, 5u, false);
        CHECK(ts.MaxState[1] == 20u && ts.FastDieLosses == 1u && !AppleCpuFreqFastDieWanted(&ts),
              "FD-2: a stuck PMP does not hold a cool die down");
        AppleCpuFreqThermalUpdate(&ts, 800, 300);
        pmp_says(&ts, AppleCpuFreqFastDieAnswer, 128u << 8, 5u, false);
        CHECK(ts.MaxState[1] == 20u && ts.FastDieLosses == 1u, "FD-2: nor does its old word come back");
        AppleCpuFreqThermalUpdate(&ts, 600, 300);
        for (int i = 0; i < 100; i++)
            pmp_says(&ts, AppleCpuFreqFastDieAnswer, 128u << 8, 5u, true);
        CHECK(ts.MaxState[1] == held && AppleCpuFreqFastDieWanted(&ts) && ts.FastDieLosses == 1u,
              "a hot core counts long before the SMC sees it");
        AppleCpuFreqThermalUpdate(&ts, 800, 300);

        /* PMP stopped */
        CHECK(pmp_says(&ts, AppleCpuFreqFastDieNotRunning, 0u, 5u, false) && ts.MaxState[1] == 20u &&
                  ts.FastDieLosses == 2u && ts.FastDieEffort == 0u,
              "FD-2: a stopped PMP limits nothing");

        /* No answer in time */
        pmp_holds(&ts, 128u << 8);
        pmp_says(&ts, AppleCpuFreqFastDieNoAnswer, 0u, 50u, true);
        CHECK(ts.MaxState[1] == held && ts.FastDieLosses == 2u, "FD-2: one missing answer is no loss");
        pmp_says(&ts, AppleCpuFreqFastDieNoAnswer, 0u, 51u, true);
        CHECK(ts.MaxState[1] == 20u && ts.FastDieLosses == 3u, "FD-2: for more than 100 ms it is");

        /* Nobody asks */
        pmp_holds(&ts, 128u << 8);
        CHECK(pmp_says(&ts, AppleCpuFreqFastDieNotAsked, 0u, 5u, false) && ts.MaxState[1] == 20u &&
                  ts.FastDieLosses == 3u,
              "FD-2: a pause drops the effort, and is no loss");
        pmp_says(&ts, AppleCpuFreqFastDieAnswer, 200u << 8, 60000u, true);
        CHECK(ts.MaxState[1] == 20u, "FD-2: after a pause the first stamp does not count");

        /* An entry the PMP never wrote, and a stamp that reads 0 */
        {
            APPLE_CPUFREQ_FAST_DIE_SAMPLE never = { AppleCpuFreqFastDieAnswer, 200u << 8, 0u };

            pmp_says(&ts, AppleCpuFreqFastDieNotRunning, 0u, 5u, false);
            for (int i = 0; i < 5; i++)
                AppleCpuFreqFastDieUpdate(&ts, &never, g_pmp_ms += 5u);
            CHECK(ts.MaxState[1] == 20u && ts.FastDiePublications != 0u, "FD-8: stamp 0 is no publication");
            pmp_holds(&ts, 128u << 8);
            e = ts.FastDieLosses;
            for (int i = 0; i < 20; i++)
                AppleCpuFreqFastDieUpdate(&ts, &never, g_pmp_ms += 5u);
            CHECK(ts.MaxState[1] == held && ts.FastDieLosses == e, "FD-8: no loss, and no effort");
            pmp_says(&ts, AppleCpuFreqFastDieAnswer, 60u << 8, 5u, true);
            CHECK(ts.FastDieEffort == 60u << 8, "FD-8: the next stamp counts");
            for (int i = 0; i < 21; i++)
                AppleCpuFreqFastDieUpdate(&ts, &never, g_pmp_ms += 5u);
            CHECK(ts.MaxState[1] == 20u && ts.FastDieLosses == e + 1u, "FD-8: for more than 100 ms it is a loss");
        }

        for (int a = 9; a <= 11; a++) {
            buf = load_file(argv[a], &len);
            CHECK(buf != NULL, "load incomplete fastdie");
            CHECK(AppleCpuFreqResolveProfileFromAdt(0x8142u, buf, len, &rp), "resolve incomplete fastdie");
            free(buf);
            CHECK(rp.AdtOppDomainMask == 0x3u && !rp.FastDie.Present,
                  "FD-3/FD-4: no effort, swapped lanes or corrupt voltages: no fast limit");
            AppleCpuFreqThermalInit(&ts, &rp.Profile);
            AppleCpuFreqThermalUseFastDie(&ts, &rp.FastDie);
            AppleCpuFreqThermalUpdate(&ts, 1000, 300);
            pmp_holds(&ts, 255u | 255u << 8);
            CHECK(ts.MaxState[1] == 9u && !AppleCpuFreqFastDieWanted(&ts),
                  "FD-4: SMC steps as before, whatever the PMP says");
        }

        /* Multi-SoC auto-enable: T6050 (pmp0/iop-pmp0-nub, MACC0/MACC1/PACC_ANE, absent core supply) */
        buf = load_file(argv[12], &len);
        CHECK(buf != NULL, "load t6050_fastdie");
        CHECK(AppleCpuFreqResolveProfileFromAdt(0x6050u, buf, len, &rp), "resolve t6050_fastdie");
        free(buf);
        CHECK(rp.AdtOppDomainMask == 0x7u && rp.FastDie.Present,
              "T6050 auto-enables fast-die with MACC0/MACC1/PACC_ANE and freq-only proxy");
        CHECK(rp.FastDie.StatePower[0][1] == AppleCpuFreqStateMhz(&rp.Profile, 0u, 1u) &&
              rp.FastDie.StatePower[1][1] == AppleCpuFreqStateMhz(&rp.Profile, 1u, 1u) &&
              rp.FastDie.StatePower[2][1] > AppleCpuFreqStateMhz(&rp.Profile, 2u, 1u),
              "T6050 uses freq proxy for absent voltage-states22/23 and MHz*mV^2 for voltage-states5");
        CHECK(AppleCpuFreqFastDieState(&rp.Profile, &rp.FastDie, 0u, 255u) == rp.Profile.Domains[0].MinState &&
              AppleCpuFreqFastDieState(&rp.Profile, &rp.FastDie, 2u, 0u) == rp.Profile.Domains[2].MaxState,
              "T6050 fast-die effort bounds hold");

        /* Multi-SoC FD-3: T6050 swapped MACC1/MACC0 must fail closed */
        buf = load_file(argv[13], &len);
        CHECK(buf != NULL, "load t6050_swapped");
        CHECK(AppleCpuFreqResolveProfileFromAdt(0x6050u, buf, len, &rp), "resolve t6050_swapped");
        free(buf);
        CHECK(rp.AdtOppDomainMask == 0x7u && !rp.FastDie.Present,
              "T6050 swapped MACC1/MACC0 rejected (FD-3)");

        /* Multi-SoC auto-enable: T6040 (EACC/PACC0/PACC1) and T8152 (pmgr-child) */
        buf = load_file(argv[14], &len);
        CHECK(buf != NULL, "load t6040_fastdie");
        CHECK(AppleCpuFreqResolveProfileFromAdt(0x6040u, buf, len, &rp), "resolve t6040_fastdie");
        free(buf);
        CHECK(rp.AdtOppDomainMask == 0x7u && rp.FastDie.Present,
              "T6040 3-cluster EACC/PACC0/PACC1 auto-enables fast-die");

        buf = load_file(argv[15], &len);
        CHECK(buf != NULL, "load t8152_fastdie");
        CHECK(AppleCpuFreqResolveProfileFromAdt(0x8152u, buf, len, &rp), "resolve t8152_fastdie");
        free(buf);
        CHECK(rp.AdtOppDomainMask == 0x3u && rp.FastDie.Present,
              "T8152 pmgr-child auto-enables fast-die");
    }

    /* 12. Multi-SoC live-ADT PMC discovery (T8132, T6040 headless, T8140, T8142, T6050, T8152, M1-M3 disabled) */
    {
        APPLE_MEMORY_FLOOR_DESC pmc;

        /* M1-M3 (no PMC voter properties): cleanly disabled */
        buf = load_file(argv[4], &len);
        CHECK(buf != NULL, "load t8103 for pmc check");
        CHECK(!AppleCpuFreqResolvePmcFromAdt(0x8103u, buf, len, &pmc), "M1 T8103 PMC cleanly disabled");
        free(buf);

        /* T8132 (M4): 0xbc000 -> 0x382800000 / 0x3828aa000, HasPending=true, AgentRails=0x3 */
        buf = load_file(argv[16], &len);
        CHECK(buf != NULL, "load pmc_t8132");
        CHECK(AppleCpuFreqResolvePmcFromAdt(0x8132u, buf, len, &pmc), "resolve pmc_t8132");
        CHECK(pmc.VotersPa == UINT64_C(0x382800000) && pmc.RailsPa == UINT64_C(0x3828aa000) &&
              pmc.VotersBytes == 0x10000u && pmc.Agents == 4u && pmc.Rails == 3u &&
              pmc.HasPending && pmc.AgentRails == 0x3u && pmc.DcsMax == 5u &&
              pmc.StaticAgents == 0xbu && pmc.OwnAgent == 1u,
              "T8132 PMC PAs & geometry match live ADT + Linux pmc.c");
        free(buf);

        /* T6040 headless (dispext0 fallback, no disp0): 0xbc000 -> 0x504800000 / 0x5048aa000 */
        buf = load_file(argv[17], &len);
        CHECK(buf != NULL, "load pmc_t6040_headless");
        CHECK(AppleCpuFreqResolvePmcFromAdt(0x6040u, buf, len, &pmc), "resolve pmc_t6040_headless");
        CHECK(pmc.VotersPa == UINT64_C(0x504800000) && pmc.RailsPa == UINT64_C(0x5048aa000) &&
              pmc.VotersBytes == 0x10000u && pmc.Agents == 4u && pmc.Rails == 4u &&
              !pmc.HasPending && pmc.AgentRails == 0x3u && pmc.DcsMax == 5u,
              "T6040 headless dispext0 fallback matches live ADT + Linux t604x.dtsi");
        free(buf);

        /* T8140 (A18 Pro): 0xbc000 -> 0x302800000 / 0x3028aa000 */
        buf = load_file(argv[18], &len);
        CHECK(buf != NULL, "load pmc_t8140");
        CHECK(AppleCpuFreqResolvePmcFromAdt(0x8140u, buf, len, &pmc), "resolve pmc_t8140");
        CHECK(pmc.VotersPa == UINT64_C(0x302800000) && pmc.RailsPa == UINT64_C(0x3028aa000) &&
              pmc.Agents == 4u && pmc.Rails == 4u && pmc.DcsMax == 4u,
              "T8140 PMC matches live ADT + Linux t8140.dtsi");
        free(buf);

        /* T8142 (M5): 0x114000 -> 0x382700000 / 0x382806000 bit-for-bit */
        buf = load_file(argv[19], &len);
        CHECK(buf != NULL, "load pmc_t8142");
        CHECK(AppleCpuFreqResolveProfileFromAdt(0x8142u, buf, len, &rp), "resolve profile pmc_t8142");
        CHECK(rp.MemoryFloorPresent && rp.Profile.MemoryFloor == &rp.MemoryFloor &&
              rp.MemoryFloor.VotersPa == UINT64_C(0x382700000) &&
              rp.MemoryFloor.RailsPa == UINT64_C(0x382806000) &&
              rp.MemoryFloor.VotersBytes == 0x10000u && rp.MemoryFloor.Agents == 4u &&
              rp.MemoryFloor.Rails == 3u && rp.MemoryFloor.StaticAgents == 0xbu &&
              rp.MemoryFloor.DcsMax == 7u,
              "T8142 live-ADT PMC matches legacy hardcoded PAs bit-for-bit");
        free(buf);

        /* T6050 (M5 Pro/Max): 0x114000 -> 0x286700000 / 0x286806000, 5 agents, HasPending */
        buf = load_file(argv[20], &len);
        CHECK(buf != NULL, "load pmc_t6050");
        CHECK(AppleCpuFreqResolvePmcFromAdt(0x6050u, buf, len, &pmc), "resolve pmc_t6050");
        CHECK(pmc.VotersPa == UINT64_C(0x286700000) && pmc.RailsPa == UINT64_C(0x286806000) &&
              pmc.VotersBytes == 0x14000u && pmc.Agents == 5u && pmc.Rails == 4u &&
              pmc.HasPending && pmc.AgentRails == 0x3u && pmc.DcsMax == 6u,
              "T6050 5-agent PMC matches live ADT + Linux t6050-die0.dtsi");
        free(buf);

        /* T8152 (M6, pmgr-child): 0x1d4000 -> 0x302800000 / 0x3029c6000 */
        buf = load_file(argv[21], &len);
        CHECK(buf != NULL, "load pmc_t8152");
        CHECK(AppleCpuFreqResolvePmcFromAdt(0x8152u, buf, len, &pmc), "resolve pmc_t8152");
        CHECK(pmc.VotersPa == UINT64_C(0x302800000) && pmc.RailsPa == UINT64_C(0x3029c6000) &&
              pmc.VotersBytes == 0x10000u && pmc.Agents == 4u && pmc.Rails == 3u &&
              !pmc.HasPending && pmc.DcsMax == 7u,
              "T8152 pmgr-child PMC matches live ADT + Linux t8152-j873-pmc.dtsi");
        free(buf);
    }

    printf("CHECKS=%d FAILURES=%d\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
"""


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def run_cmd(cmd: list[str], env: dict[str, str] | None = None, cwd: Path | None = None) -> tuple[int, str, float]:
    t0 = time.monotonic()
    r = subprocess.run(cmd, env=env, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    return r.returncode, r.stdout, round(time.monotonic() - t0, 3)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument(
        "--out",
        type=Path,
        default=REPO / "build" / "e2e" / "cpufreq-pep-safety",
        help="Output directory for E2E artifacts",
    )
    args = ap.parse_args()

    out_dir = args.out.resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    report: dict[str, object] = {"repo": str(REPO), "stages": [], "pass": False}

    # Stage 1: kernel safety check
    rc, out, dur = run_cmd([sys.executable, str(REPO / "tests" / "check-kernel-safety.py")], cwd=REPO)
    report["stages"].append({"name": "kernel-safety", "rc": rc, "seconds": dur, "output": out.strip()})
    if rc != 0:
        print(out, file=sys.stderr)
        (out_dir / "cpufreq-pep-safety-e2e.json").write_text(json.dumps(report, indent=2) + "\n")
        return 1

    # Stage 1b: platform idle state rules in the driver source. Platform state 0 must depend on
    # every registered CPU (otherwise one CPU's WFI counts as platform idle), must not write the
    # OS-owned DependencyArrayCount, and must report measured residency, not a scaled count.
    pep_src = (REPO / "drivers" / "AppleCpuFreqPep" / "AppleCpuFreqPep.c").read_text()
    adt_win_src = (REPO / "common" / "adt" / "AppleAdtWin.h").read_text()
    agx_gpu_src = (REPO / "drivers" / "AppleAgxWddm" / "km" / "AppleAgxWddmUnifiedGpu.c").read_text()
    attach_start = agx_gpu_src.find("static BOOLEAN AgxwG17SessionAttachFloor(")
    raise_start = agx_gpu_src.find("static VOID AgxwG17SessionRaiseFloor(", max(attach_start, 0))
    boot_start = agx_gpu_src.find("NTSTATUS AgxwG17BootSession(", max(raise_start, 0))
    attach_fn = agx_gpu_src[attach_start:raise_start] if attach_start >= 0 and raise_start > attach_start else ""
    raise_fn = agx_gpu_src[raise_start:boot_start] if raise_start >= 0 and boot_start > raise_start else ""
    platform_rules = {
        "dependency per registered CPU": "DependencyArray[used].TargetProcessor = gCpus[i].KernelHandle" in pep_src,
        "DependencyArrayCount is read only": "DependencyArrayCount =" not in pep_src,
        "residency from generic timer": "AppleCpuFreqTicksTo100ns(" in pep_src,
        "every idle exit ends the interval": pep_src.count("PlatformIdleLeave();") >= 2,
        "interval starts only for platform state 0": "InterlockedExchange64(&gPlatformIdleStart, (LONG64)ReadGenericTimerCount())" in pep_src,
        "FM-PEP-1: ReadLowPowerParamsFromAdt uses AppleAdtAuraEl2PaFromMmfr0": (
            "AppleAdtWin.h" in pep_src
            and "AppleAdtAuraEl2PaFromMmfr0" in adt_win_src
            and pep_src.count("AppleAdtWinMapForChip(") >= 3
            and "pa.QuadPart = (LONGLONG)APPLE_ADT_AURA_EL2_PA;" not in pep_src
        ),
        "FM-PEP-2: Thermal/LPM thread pauses on DisplayOff || LowPowerEpoch": "AppleCpuFreqSleepShouldPausePoll(" in pep_src,
        "FM-PEP-4/6: AURASLP HVC contract wired": (
            "0x41555241534C5000ULL" in pep_src
            and "HV_AURA_CAP_SOC_SLEEP" in pep_src
            and "AppleCpuFreqSleepTestIdle(" in pep_src
        ),
        "FM-MF-MULTI-SOC: AgxwG17SessionAttachFloor attaches without pmc_floor gate": (
            "APPLE_MEMORY_FLOOR_CALLBACK_NAME" in attach_fn
            and "floor->Attach(AppleMemoryFloorGpu)" in attach_fn
            and "pmc_floor" not in attach_fn
            and "P->pmc_floor != 0u && P->pmc_windows[0] != NULL && P->pmc_windows[1] != NULL" in raise_fn
        ),
        "FM-PEP-PKG: DriverEntry opens RegistryPath dynamically (compatible with unified & legacy service keys)": (
            "InitializeObjectAttributes(" in pep_src
            and "RegistryPath, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE" in pep_src
            and "AppleCpuFreqJ813Pep" not in pep_src
        ),
    }
    inx_path = REPO / "drivers" / "AppleCpuFreqPep" / "AppleCpuFreqPep.inx"
    install_ps1 = REPO / "drivers" / "AppleCpuFreqPep" / "Install-AppleCpuFreqPep.ps1"
    inx_text = inx_path.read_text(encoding="utf-8") if inx_path.is_file() else ""
    inx_code = "\n".join(line.split(";", 1)[0].strip() for line in inx_text.splitlines())
    ps1_text = install_ps1.read_text(encoding="utf-8") if install_ps1.is_file() else ""
    platform_rules.update({
        "FM-PEP-PKG: Unified AppleCpuFreqPep.inx Primitive INF present": inx_path.is_file(),
        "FM-PEP-PKG: INX declares DefaultInstall.NT$ARCH$ & .Services (no DefaultUninstall/Manufacturer)": (
            "[DefaultInstall.NT$ARCH$]" in inx_code
            and "[DefaultInstall.NT$ARCH$.Services]" in inx_code
            and "[DefaultUninstall" not in inx_code
            and "[Manufacturer]" not in inx_code
        ),
        "FM-PEP-PKG: INX configures unified boot-start AppleCpuFreqPep service": (
            "AddService = AppleCpuFreqPep, 0x00000000, AppleCpuFreqPep_Service" in inx_code
            and "StartType = 0" in inx_code
            and "ErrorControl = 1" in inx_code
            and "LoadOrderGroup = Base" in inx_code
            and "ServiceBinary = %12%\\AppleCpuFreqPep.sys" in inx_code
            and "DefaultDestDir = 12" in inx_code
            and "CatalogFile = AppleCpuFreqPep.cat" in inx_code
        ),
        "FM-PEP-PKG: Idempotent migration helper Install-AppleCpuFreqPep.ps1 present": (
            install_ps1.is_file()
            and "AppleCpuFreqPep" in ps1_text
            and "AppleCpuFreq.+Pep" in ps1_text
            and "StandbyWakeDisable" in ps1_text
            and "FastDieEnable" in ps1_text
            and "VerboseTrace" in ps1_text
            and "MemFloorMode" in ps1_text
            and "MemFloorRest" in ps1_text
            and "LowPowerTargetMw" not in ps1_text
        ),
        "FM-PEP-PKG: Install helper respects PnpLockdown=1, pnputil exit 259, and active-first legacy sort": (
            "$pnpInstalled" in ps1_text
            and "259" in ps1_text
            and "if (-not $pnpInstalled)" in ps1_text
            and "Get-FileHash" in ps1_text
            and "if (-not ($pnpInstalled -and $unifiedExisted))" in ps1_text
            and "[int]$p.Start -eq 4" in ps1_text
        ),
    })
    failed = [k for k, ok in platform_rules.items() if not ok]
    report["stages"].append({"name": "platform-idle-source", "rc": 1 if failed else 0, "failed": failed})
    if failed:
        print("platform idle rules failed: " + ", ".join(failed), file=sys.stderr)
        (out_dir / "cpufreq-pep-safety-e2e.json").write_text(json.dumps(report, indent=2) + "\n")
        return 1

    # Stage 2: Production C E2E harness under ASan + UBSan with real binary ADT fixtures
    with tempfile.TemporaryDirectory(prefix="cpufreq-pep-e2e-") as td:
        tdir = Path(td)
        t8142_e = [972000, 1152000, 1584000, 1992000, 2352000, 2700000, 2964000, 3048000]
        t8142_p = [
            1308000, 1608000, 1932000, 2220000, 2508000, 2820000, 3072000, 3300000,
            3516000, 3720000, 3876000, 4020000, 4176000, 4248000, 4272000, 4332000,
            4428000, 4416000, 4464000,
        ]
        t8103_e_hz = [600_000_000, 972_000_000, 1_332_000_000, 1_704_000_000, 2_064_000_000]
        t8103_p_hz = [
            600_000_000, 828_000_000, 1_056_000_000, 1_284_000_000, 1_500_000_000,
            1_728_000_000, 1_956_000_000, 2_184_000_000, 2_388_000_000, 2_592_000_000,
            2_772_000_000, 2_988_000_000, 3_096_000_000, 3_144_000_000, 3_204_000_000,
        ]
        t8152_e = [972000, 1152000, 1584000, 1980000, 2304000, 2640000, 2940000]
        t8152_p = [
            1440000, 1728000, 2040000, 2340000, 2640000, 2940000, 3216000, 3468000,
            3696000, 3924000, 4092000, 4272000, 4416000, 4476000, 4512000, 4536000,
            4584000, 4644000, 4692000, 4788000,
        ]

        def make_adt(chip_id: int, pmgr_name: str, pmgr_props: list[tuple[str, bytes]],
                     chosen_extra: list[tuple[str, bytes]] | None = None,
                     arm_io_extra: list[bytes] | None = None) -> bytes:
            chosen = build_adt_node(
                "chosen",
                [("chip-id", struct.pack("<I", chip_id))] + (chosen_extra or []),
                [],
            )
            pmgr = build_adt_node(pmgr_name, pmgr_props, [])
            arm_io = build_adt_node("arm-io", [], [pmgr] + (arm_io_extra or []))
            return build_adt_node("device-tree", [], [chosen, arm_io])

        def fast_die_adt(effort: bytes = b"FAST-DIE-CE", lanes: tuple[bytes, ...] = (b"EACC", b"PACC_ANE"),
                         volts: bool = True, bad_volts: bool = False) -> bytes:
            """T8142 with the PMP's fast die-temperature effort. The voltages are made up."""
            ptd = b"".join(struct.pack("<4I16s", i, i, 1, 0, n)
                           for i, n in ((2, b"PMP-STATUS"), (31, effort)))
            ce_map = b"".join(struct.pack("<7I16s", i + 1, 0, 0, 0, 0, 0, 0, n) for i, n in enumerate(lanes))
            nub = build_adt_node("iop-pmp-nub", [("ptd-range", ptd), ("fast-die-ctrl-ce-map", ce_map)], [])
            props = [("voltage-states1-sram", opp_pairs(t8142_e, 800)),
                     ("voltage-states5-sram", opp_pairs(t8142_p, 800))]
            if bad_volts:
                props += [("voltage-states1", opp_pairs(t8142_e, 50)), ("voltage-states5", opp_pairs(t8142_p, 50))]
            elif volts:
                props += [("voltage-states1", opp_pairs(t8142_e)), ("voltage-states5", opp_pairs(t8142_p))]
            return make_adt(0x8142, "pmgr", props, arm_io_extra=[build_adt_node("pmp", [], [nub])])

        def t6050_fast_die_adt(lanes: tuple[bytes, ...] = (b"MACC0", b"MACC1", b"PACC_ANE")) -> bytes:
            ptd = b"".join(struct.pack("<4I16s", i, i, 1, 0, n)
                           for i, n in ((2, b"PMP-STATUS"), (31, b"FAST-DIE-CE")))
            ce_map = b"".join(struct.pack("<7I16s", i + 1, 0, 0, 0, 0, 0, 0, n) for i, n in enumerate(lanes))
            nub0 = build_adt_node("iop-pmp0-nub", [("ptd-range", ptd), ("fast-die-ctrl-ce-map", ce_map)], [])
            t6050_m = [900_000, 1_300_000, 1_800_000, 2_400_000, 3_000_000]
            t6050_p = [1_200_000, 2_000_000, 3_000_000, 4_000_000, 4_500_000]
            props = [
                ("voltage-states22-sram", opp_pairs(t6050_m, 800)),
                ("voltage-states23-sram", opp_pairs(t6050_m, 800)),
                ("voltage-states5-sram", opp_pairs(t6050_p, 800)),
                ("voltage-states5", opp_pairs(t6050_p)),  # voltage-states22/23 absent like real T6050 ADT
            ]
            return make_adt(0x6050, "pmgr", props, arm_io_extra=[build_adt_node("pmp0", [], [nub0])])

        def t6040_fast_die_adt() -> bytes:
            ptd = b"".join(struct.pack("<4I16s", i, i, 1, 0, n)
                           for i, n in ((2, b"PMP-STATUS"), (31, b"FAST-DIE-CE")))
            ce_map = b"".join(struct.pack("<7I16s", i + 1, 0, 0, 0, 0, 0, 0, n)
                              for i, n in enumerate((b"EACC", b"PACC0", b"PACC1")))
            nub = build_adt_node("iop-pmp-nub", [("ptd-range", ptd), ("fast-die-ctrl-ce-map", ce_map)], [])
            t6040_e = [1_020_000, 1_500_000, 2_000_000, 2_592_000]
            t6040_p = [1_260_000, 2_200_000, 3_400_000, 4_512_000]
            props = [
                ("voltage-states1-sram", opp_pairs(t6040_e, 800)),
                ("voltage-states5-sram", opp_pairs(t6040_p, 800)),
                ("voltage-states13-sram", opp_pairs(t6040_p, 800)),
                ("voltage-states1", opp_pairs(t6040_e)),
                ("voltage-states5", opp_pairs(t6040_p)),
                ("voltage-states13", opp_pairs(t6040_p)),
            ]
            return make_adt(0x6040, "pmgr", props, arm_io_extra=[build_adt_node("pmp", [], [nub])])

        def t8152_fast_die_adt() -> bytes:
            ptd = b"".join(struct.pack("<4I16s", i, i, 1, 0, n)
                           for i, n in ((2, b"PMP-STATUS"), (31, b"FAST-DIE-CE")))
            ce_map = b"".join(struct.pack("<7I16s", i + 1, 0, 0, 0, 0, 0, 0, n)
                              for i, n in enumerate((b"EACC", b"PACC_ANE")))
            nub = build_adt_node("iop-pmp-nub", [("ptd-range", ptd), ("fast-die-ctrl-ce-map", ce_map)], [])
            props = [
                ("cpu-perf-state0-index", struct.pack("<I", 2)),
                ("voltage-states1-sram", opp_pairs(t8152_e, 800)),
                ("voltage-states5-sram", opp_pairs(t8152_p, 800)),
                ("voltage-states1", opp_pairs(t8152_e)),
                ("voltage-states5", opp_pairs(t8152_p)),
            ]
            return make_adt(0x8152, "pmgr-child", props, arm_io_extra=[build_adt_node("pmp", [], [nub])])

        def pmc_adt(chip_id: int, pmgr_name: str, disp_name: str,
                    parent_base: int, bus_addr: int, win_size: int,
                    agents: int, rails: int) -> bytes:
            chosen = build_adt_node("chosen", [("chip-id", struct.pack("<I", chip_id))], [])
            ranges = struct.pack("<QQQ", 0, parent_base, 0x400000000)
            disp_reg = struct.pack("<QQQQ", 0x74000000, 0x10000, bus_addr, win_size)
            disp = build_adt_node(disp_name, [("reg", disp_reg)], [])
            pmgr = build_adt_node(pmgr_name, [
                ("clpc-voter-agent-idx", struct.pack("<I", 1)),
                ("pmp-voter-agent-idx", struct.pack("<I", 0)),
                ("ap-voter-agent-idx", struct.pack("<I", 3)),
                ("voter-agent", b"\x00" * (agents * 24)),
                ("voter-rail-data", b"\x00" * (rails * 24)),
            ], [])
            arm_io = build_adt_node("arm-io", [("ranges", ranges)], [pmgr, disp])
            return build_adt_node("device-tree", [], [chosen, arm_io])

        fixtures = {
            "t8142_full.adt": make_adt(0x8142, "pmgr", [
                ("voltage-states1-sram", opp_pairs(t8142_e)),
                ("voltage-states5-sram", opp_pairs(t8142_p)),
            ]),
            "t8142_binned.adt": make_adt(0x8142, "pmgr", [
                ("voltage-states1-sram", opp_pairs(t8142_e[:5])),   # E2..E6
                ("voltage-states5-sram", opp_pairs(t8142_p[:13])),  # P2..P14
            ]),
            "t8142_traildom.adt": make_adt(0x8142, "pmgr", [
                ("voltage-states1-sram", opp_pairs(t8142_e)),
                ("voltage-states5-sram", opp_pairs(t8142_p[:18])),  # ends at P19=4416 <= P18=4428
            ]),
            "t8103_hz.adt": make_adt(0x8103, "pmgr", [
                ("voltage-states1-sram", opp_pairs(t8103_e_hz)),
                ("voltage-states5-sram", opp_pairs(t8103_p_hz)),
            ]),
            "t8152_child.adt": make_adt(0x8152, "pmgr-child", [
                ("cpu-perf-state0-index", struct.pack("<I", 2)),
                ("voltage-states1-sram", opp_pairs(t8152_e)),
                ("voltage-states5-sram", opp_pairs(t8152_p)),
            ]),
            "corrupt.adt": make_adt(0x8142, "pmgr", [
                ("voltage-states1-sram", b"\x01\x02\x03\x04\x05"),  # misaligned
                ("voltage-states5-sram", opp_pairs([3000000, 900000, 3500000])),  # >50% corrupt drop
            ]),
            "cppc_owned.adt": make_adt(0x8142, "pmgr", [
                ("voltage-states1-sram", opp_pairs(t8142_e)),
                ("voltage-states5-sram", opp_pairs(t8142_p)),
            ], chosen_extra=[("aura,windows-cppc-v1", struct.pack("<I", 1))]),
            "fastdie.adt": fast_die_adt(),
            "fastdie_no_effort.adt": fast_die_adt(effort=b"FAST-DIE-OTHER"),
            "fastdie_swapped.adt": fast_die_adt(lanes=(b"PACC_ANE", b"EACC")),
            "fastdie_bad_volts.adt": fast_die_adt(bad_volts=True),
            "t6050_fastdie.adt": t6050_fast_die_adt(),
            "t6050_swapped.adt": t6050_fast_die_adt(lanes=(b"MACC1", b"MACC0", b"PACC_ANE")),
            "t6040_fastdie.adt": t6040_fast_die_adt(),
            "t8152_fastdie.adt": t8152_fast_die_adt(),
            "pmc_t8132.adt": pmc_adt(0x8132, "pmgr", "disp0", 0x200000000, 0x182800000, 0xbc000, 4, 3),
            "pmc_t6040_headless.adt": pmc_adt(0x6040, "pmgr", "dispext0", 0x200000000, 0x304800000, 0xbc000, 4, 4),
            "pmc_t8140.adt": pmc_adt(0x8140, "pmgr", "disp0", 0x200000000, 0x102800000, 0xbc000, 4, 4),
            "pmc_t8142.adt": pmc_adt(0x8142, "pmgr", "disp0", 0x210000000, 0x172700000, 0x114000, 4, 3),
            "pmc_t6050.adt": pmc_adt(0x6050, "pmgr", "disp0", 0x200000000, 0x086700000, 0x114000, 5, 4),
            "pmc_t8152.adt": pmc_adt(0x8152, "pmgr-child", "disp0", 0x200000000, 0x102800000, 0x1d4000, 4, 3),
        }
        fixture_paths: list[str] = []
        for fname, blob in fixtures.items():
            p = tdir / fname
            p.write_bytes(blob)
            fixture_paths.append(str(p))

        harness_c = tdir / "harness.c"
        harness_c.write_text(HARNESS_C)
        harness_bin = tdir / "harness"
        compile_cmd = [
            "clang", "-std=c11", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
            f"-I{REPO / 'drivers' / 'AppleCpuFreqPep'}",
            f"-I{REPO / 'drivers' / 'ApplePmp'}",
            f"-I{REPO / 'common' / 'adt'}",
            str(REPO / "drivers" / "AppleCpuFreqPep" / "AppleCpuFreqCore.c"),
            str(REPO / "drivers" / "ApplePmp" / "ApplePmpReport.c"),
            str(REPO / "drivers" / "AppleCpuFreqPep" / "AppleMemoryFloorCore.c"),
            str(harness_c),
            "-o", str(harness_bin),
        ]
        rc, out, dur = run_cmd(compile_cmd, cwd=REPO)
        report["stages"].append({"name": "asan-ubsan-compile", "rc": rc, "seconds": dur, "output": out.strip()})
        if rc != 0:
            print(out, file=sys.stderr)
            (out_dir / "cpufreq-pep-safety-e2e.json").write_text(json.dumps(report, indent=2) + "\n")
            return 1

        rc, out, dur = run_cmd([str(harness_bin), *fixture_paths], cwd=REPO)
        report["stages"].append({"name": "asan-ubsan-e2e", "rc": rc, "seconds": dur, "output": out.strip()})
        if rc != 0:
            print(out, file=sys.stderr)
            (out_dir / "cpufreq-pep-safety-e2e.json").write_text(json.dumps(report, indent=2) + "\n")
            return 1

    # Stage 3: ARM64 WDK cross-build + Authenticode signing + PE/COFF verification
    arm64_out = out_dir / "arm64-build"
    env = os.environ.copy()
    env["OUT_DIR"] = str(arm64_out)
    rc, out, dur = run_cmd(
        [str(REPO / "drivers" / "AppleCpuFreqPep" / "build-macos.sh")],
        env=env,
        cwd=REPO,
    )
    sys_path = arm64_out / "AppleCpuFreqPep.sys"
    inf_path = arm64_out / "AppleCpuFreqPep.inf"
    stage3: dict[str, object] = {"name": "arm64-wdk-build", "rc": rc, "seconds": dur, "output": out.strip()}
    if rc == 0 and sys_path.is_file():
        stage3["sys_path"] = str(sys_path)
        stage3["sys_sha256"] = sha256_file(sys_path)
        stage3["sys_bytes"] = sys_path.stat().st_size
    if rc == 0:
        if not inf_path.is_file():
            rc = 1
            stage3["rc"] = 1
            stage3["inf_error"] = f"build-macos.sh did not stamp {inf_path}"
        else:
            inf_text = inf_path.read_text(encoding="utf-8")
            stage3["inf_path"] = str(inf_path)
            stage3["inf_sha256"] = sha256_file(inf_path)
            if "$ARCH$" in inf_text or "[DefaultInstall.NTarm64]" not in inf_text:
                rc = 1
                stage3["rc"] = 1
                stage3["inf_error"] = "AppleCpuFreqPep.inf failed $ARCH$ stamping"
    report["stages"].append(stage3)
    if rc != 0:
        print(out, file=sys.stderr)
        (out_dir / "cpufreq-pep-safety-e2e.json").write_text(json.dumps(report, indent=2) + "\n")
        return 1

    report["pass"] = True
    artifact = out_dir / "cpufreq-pep-safety-e2e.json"
    artifact.write_text(json.dumps(report, indent=2) + "\n")
    print(f"PASS: AppleCpuFreqPep safety E2E verified ({len(report['stages'])} stages); artifact: {artifact}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
