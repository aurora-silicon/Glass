#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Verification suite for live-ADT hardware discovery in AppleAne, AppleAvd, and AppleAve.

Compiles and runs a native C11 host harness directly against:
  - common/adt/AppleAdtCore.h
  - drivers/AppleAne/AppleAneAdt.h
  - drivers/AppleAvd/AppleAvdAdt.h
  - drivers/AppleAve/AppleAveAdt.h

Covers:
  1. Real J516c ADT (DeviceTree.j516cap.adt, both raw and padded to 608 KiB
     APPLE_ADT_MAP_BYTES_LARGE) for /arm-io/ane0, /arm-io/avd0, /arm-io/ave0,
     /arm-io/ave1, /arm-io/dart-*, and /arm-io/pmgr.
  2. Synthetic ADTs for T6030, T6031/T6034, T8142, and T8152 (including shifted
     /arm-io/ranges proving dynamic translation rather than hardcoded bases).
  3. Fail-closed checks for unknown/unsupported SoCs (M1/M2/M3/M4/M4 Pro/Max/
     M5 Pro/unknown chip-id, including spoofed ane-type=0x210).
  4. Generic ANE naming and zero T8142/H17 string leakage on non-T8142 SoCs.
  5. Static driver wiring, fail-closed profile initialization, KMDF 1.33 / LPAC
     preservation, and monotonic DriverVer bumps across AppleAne, AppleAvd, and
     AppleAve.
"""

from __future__ import annotations

import os
from pathlib import Path
import re
import struct
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[1]
APPLE_ADT_MAP_BYTES_LARGE = 0x98000  # 608 KiB


def _resolve_j516c_adt_path() -> Path | None:
    adt_env = os.environ.get("J516C_ADT_PATH") or os.environ.get("AURORA_J516C_ADT")
    if not adt_env:
        return None
    path = Path(adt_env)
    return path if path.is_file() else None


def _align4(n: int) -> int:
    return (n + 3) & ~3


def _u32(val: int) -> bytes:
    return struct.pack("<I", val)


def _u64_pairs(pairs: list[tuple[int, int]]) -> bytes:
    out = bytearray()
    for base, size in pairs:
        out += struct.pack("<QQ", base, size)
    return bytes(out)


def _ranges_entries(entries: list[tuple[int, int, int]]) -> bytes:
    out = bytearray()
    for bus, parent, size in entries:
        out += struct.pack("<QQQ", bus, parent, size)
    return bytes(out)


def _build_node(
    name: str,
    props: list[tuple[str, bytes]],
    children: list[bytes] | None = None,
) -> bytes:
    children = children or []
    all_props = [("name", name.encode("ascii") + b"\x00")] + props
    out = bytearray()
    out += struct.pack("<II", len(all_props), len(children))
    for pname, pval in all_props:
        raw_name = pname.encode("ascii")
        assert len(raw_name) < 32, f"property name too long: {pname}"
        out += raw_name.ljust(32, b"\x00")
        out += struct.pack("<I", len(pval))
        out += pval
        pad = _align4(len(pval)) - len(pval)
        if pad:
            out += b"\x00" * pad
    for child in children:
        out += child
    return bytes(out)


def _build_synthetic_adt(
    *,
    chip_id: int,
    arm_io_compat: bytes,
    ranges: list[tuple[int, int, int]],
    arm_io_children: list[bytes],
    target_type: str = "SYNTH",
) -> bytes:
    chosen = _build_node("chosen", [("chip-id", _u32(chip_id))])
    arm_io = _build_node(
        "arm-io",
        [
            ("compatible", arm_io_compat),
            ("ranges", _ranges_entries(ranges)),
        ],
        arm_io_children,
    )
    return _build_node(
        "device-tree",
        [("target-type", target_type.encode("ascii") + b"\x00")],
        [chosen, arm_io],
    )


HARNESS_C = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "AppleAdtCore.h"
#include "AppleAneAdt.h"
#include "AppleAvdAdt.h"
#include "AppleAveAdt.h"

static uint8_t *read_blob(const char *path, uint32_t pad_to, uint32_t *out_len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz <= 0) { fclose(f); return NULL; }
    rewind(f);
    uint32_t alloc_sz = ((uint32_t)sz < pad_to) ? pad_to : (uint32_t)sz;
    uint8_t *buf = (uint8_t *)calloc(1u, alloc_sz);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1u, (size_t)sz, f) != (size_t)sz) {
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *out_len = alloc_sz;
    return buf;
}

static void check_j516c_buffer(const uint8_t *buf, uint32_t len)
{
    /* 1. AppleAne live-ADT discovery on real J516c /arm-io/ane0 + dart-ane0 + pmgr */
    APPLE_ANE_ADT_MMIO ane;
    assert(AppleAneAdtQueryMmio(buf, len, &ane) == 1);
    assert(ane.ChipId == 0x6031u);
    assert(ane.AneType == 0xe0u);
    assert(AppleAneAdtSelectSupportedSoc(ane.ChipId, ane.AneType) == 0x6031u);
    assert((ane.ValidMask & APPLE_ANE_ADT_RES_ENGINE) != 0u);
    assert(ane.EnginePa == 0x3C8000000ULL);
    assert(ane.EngineSize == 0x2000000ULL);
    assert((ane.ValidMask & APPLE_ANE_ADT_RES_DARTS) != 0u);
    assert(ane.DartCount == 3u);
    assert(ane.DartPa[0] == 0x3C9800000ULL);
    assert(ane.DartPa[1] == 0x3C9810000ULL);
    assert(ane.DartPa[2] == 0x3C9820000ULL);
    assert((ane.ValidMask & APPLE_ANE_ADT_RES_DAPF_MMIO) != 0u);
    assert(ane.DapfMmioPa == 0x3C9804000ULL);
    assert((ane.ValidMask & APPLE_ANE_ADT_RES_PMGR) != 0u);
    assert(ane.PmgrPa == 0x292280000ULL);
    assert(ane.PmgrIsPmgr2 == 0u);

    /* 2. AppleAvd live-ADT discovery on real J516c /arm-io/avd0 + dart-avd0 + pmgr */
    APPLE_AVD_ADT_MMIO avd;
    assert(AppleAvdAdtQueryMmio(buf, len, &avd) == 1);
    assert(avd.ChipId == 0x6031u);
    assert(AppleAvdAdtSupportedSoc(avd.ChipId) == 0x6031u);
    assert((avd.ValidMask & APPLE_AVD_ADT_RES_AVD) != 0u);
    assert((avd.ValidMask & APPLE_AVD_ADT_RES_DART) != 0u);
    assert((avd.ValidMask & APPLE_AVD_ADT_RES_PMGR) != 0u);
    assert(avd.AvdPa == 0x2CC000000ULL);
    assert(avd.AvdSize == 0x1404000ULL);
    assert(avd.DartPa == 0x2CD010000ULL);
    assert(avd.PmgrPa == 0x292800000ULL);

    APPLE_AVD_MMIO_BASES avd_bases = {
        .PmgrBase = 0x292800000ULL,
        .DartBase = 0x2CD010000ULL,
        .CodeBase = 0x2CD080000ULL, .CodeSize = 0x10000u,
        .SramBase = 0x2CD090000ULL, .SramSize = 0x12000u,
        .MboxBase = 0x2CD0A4000ULL, .MboxSize = 0x4000u,
        .CtrlBase = 0x2CD100000ULL, .CtrlSize = 0x10000u,
        .UsePmgr2Psd = 0u,
    };
    uint32_t avd_applied = AppleAvdAdtApplyOverrides(&avd, &avd_bases);
    assert(avd_applied == (APPLE_AVD_ADT_RES_AVD | APPLE_AVD_ADT_RES_DART | APPLE_AVD_ADT_RES_PMGR));
    assert(avd_bases.PmgrBase == 0x292800000ULL);
    assert(avd_bases.DartBase == 0x2CD010000ULL);
    assert(avd_bases.CodeBase == 0x2CD080000ULL);
    assert(avd_bases.SramBase == 0x2CD090000ULL);
    assert(avd_bases.MboxBase == 0x2CD0A4000ULL);
    assert(avd_bases.CtrlBase == 0x2CD100000ULL);

    /* 3. AppleAve live-ADT discovery on real J516c /arm-io/ave0 + ave1 */
    APPLE_AVE_ADT_MMIO ave0, ave1;
    assert(AppleAveAdtQueryEngineMmio(buf, len, "ave0", "dart-ave0", &ave0) == 1);
    assert(ave0.ChipId == 0x6031u);
    assert(AppleAveAdtSupportedSoc(ave0.ChipId) == 0x6031u);
    assert(ave0.CoprocPa == 0x285800000ULL && ave0.CoprocSize == 0x800000ULL);
    assert(ave0.MboxPa == 0x285050000ULL && ave0.MboxSize == 0x4000ULL);
    assert(ave0.Dart0Pa == 0x285030000ULL);
    assert(ave0.Dart1Pa == 0x285040000ULL);
    assert(ave0.HasAvePmgrReg == 1u && ave0.AvePmgrRegPa == 0x292800430ULL);

    APPLE_AVE_MMIO_BASES ave0_bases = {
        .EngineIndex = 0u, .UsePmgr2Psd = 0u, .FirstPmgrDomainOff = 0x430u,
        .PmgrBase = 0x292800000ULL,
        .Dart0Base = 0x285030000ULL, .Dart1Base = 0x285040000ULL,
        .MboxBase = 0x285050000ULL, .MboxSize = 0x4000u,
        .CoprocBase = 0x285800000ULL, .CoprocSize = 0x800000u,
    };
    uint32_t ave0_applied = AppleAveAdtApplyOverrides(&ave0, &ave0_bases);
    assert((ave0_applied & (APPLE_AVE_ADT_RES_COPROC | APPLE_AVE_ADT_RES_MBOX |
                            APPLE_AVE_ADT_RES_DART0 | APPLE_AVE_ADT_RES_DART1 |
                            APPLE_AVE_ADT_RES_PMGR)) ==
           (APPLE_AVE_ADT_RES_COPROC | APPLE_AVE_ADT_RES_MBOX |
            APPLE_AVE_ADT_RES_DART0 | APPLE_AVE_ADT_RES_DART1 |
            APPLE_AVE_ADT_RES_PMGR));
    assert(ave0_bases.PmgrBase == 0x292800000ULL);
    assert(ave0_bases.Dart0Base == 0x285030000ULL);
    assert(ave0_bases.Dart1Base == 0x285040000ULL);
    assert(ave0_bases.MboxBase == 0x285050000ULL);
    assert(ave0_bases.CoprocBase == 0x285800000ULL);

    assert(AppleAveAdtQueryEngineMmio(buf, len, "ave1", "dart-ave1", &ave1) == 1);
    assert(ave1.CoprocPa == 0x3C5800000ULL && ave1.CoprocSize == 0x800000ULL);
    assert(ave1.MboxPa == 0x3C5050000ULL && ave1.MboxSize == 0x4000ULL);
    assert(ave1.Dart0Pa == 0x3C5030000ULL);
    assert(ave1.Dart1Pa == 0x3C5040000ULL);
    assert(ave1.HasAvePmgrReg == 1u && ave1.AvePmgrRegPa == 0x292280510ULL);

    APPLE_AVE_MMIO_BASES ave1_bases = {
        .EngineIndex = 1u, .UsePmgr2Psd = 0u, .FirstPmgrDomainOff = 0x510u,
        .PmgrBase = 0x292280000ULL,
        .Dart0Base = 0x3C5030000ULL, .Dart1Base = 0x3C5040000ULL,
        .MboxBase = 0x3C5050000ULL, .MboxSize = 0x4000u,
        .CoprocBase = 0x3C5800000ULL, .CoprocSize = 0x800000u,
    };
    uint32_t ave1_applied = AppleAveAdtApplyOverrides(&ave1, &ave1_bases);
    assert((ave1_applied & (APPLE_AVE_ADT_RES_COPROC | APPLE_AVE_ADT_RES_MBOX |
                            APPLE_AVE_ADT_RES_DART0 | APPLE_AVE_ADT_RES_DART1 |
                            APPLE_AVE_ADT_RES_PMGR)) ==
           (APPLE_AVE_ADT_RES_COPROC | APPLE_AVE_ADT_RES_MBOX |
            APPLE_AVE_ADT_RES_DART0 | APPLE_AVE_ADT_RES_DART1 |
            APPLE_AVE_ADT_RES_PMGR));
    assert(ave1_bases.PmgrBase == 0x292280000ULL);
    assert(ave1_bases.Dart0Base == 0x3C5030000ULL);
    assert(ave1_bases.Dart1Base == 0x3C5040000ULL);
    assert(ave1_bases.MboxBase == 0x3C5050000ULL);
    assert(ave1_bases.CoprocBase == 0x3C5800000ULL);
}

static void check_synthetic_shifted(const char *t6030_path, const char *t8142_path,
                                    const char *t8152_path, const char *bad_soc_path,
                                    const char *corrupt_path)
{
    uint32_t len = 0u;
    uint8_t *buf = NULL;

    /* T6030 shifted by +0x20000000 in /arm-io/ranges */
    buf = read_blob(t6030_path, 0u, &len);
    assert(buf != NULL);
    {
        APPLE_ANE_ADT_MMIO ane;
        assert(AppleAneAdtQueryMmio(buf, len, &ane) == 1);
        assert(ane.ChipId == 0x6030u);
        assert(ane.EnginePa == 0x328000000ULL && ane.EngineSize == 0x2000000ULL);
        assert(ane.DartCount == 3u && ane.DartPa[0] == 0x329800000ULL &&
               ane.DartPa[1] == 0x329810000ULL && ane.DartPa[2] == 0x329820000ULL);
        assert(ane.PmgrPa == 0x370700000ULL);

        APPLE_AVD_ADT_MMIO avd;
        assert(AppleAvdAdtQueryMmio(buf, len, &avd) == 1);
        assert(avd.ChipId == 0x6030u);
        APPLE_AVD_MMIO_BASES b = {
            .PmgrBase = 0x350700000ULL, .DartBase = 0x30B010000ULL,
            .CodeBase = 0x30B080000ULL, .CodeSize = 0x10000u,
            .SramBase = 0x30B090000ULL, .SramSize = 0x12000u,
            .MboxBase = 0x30B0A4000ULL, .MboxSize = 0x4000u,
            .CtrlBase = 0x30B100000ULL, .CtrlSize = 0x10000u,
            .UsePmgr2Psd = 0u,
        };
        assert(AppleAvdAdtApplyOverrides(&avd, &b) ==
               (APPLE_AVD_ADT_RES_AVD | APPLE_AVD_ADT_RES_DART | APPLE_AVD_ADT_RES_PMGR));
        assert(b.PmgrBase == 0x370700000ULL);
        assert(b.DartBase == 0x32B010000ULL);
        assert(b.CodeBase == 0x32B080000ULL);
        assert(b.SramBase == 0x32B090000ULL);
        assert(b.MboxBase == 0x32B0A4000ULL);
        assert(b.CtrlBase == 0x32B100000ULL);

        APPLE_AVE_ADT_MMIO ave;
        assert(AppleAveAdtQueryEngineMmio(buf, len, "ave", "dart-ave", &ave) == 1);
        APPLE_AVE_MMIO_BASES ab = {
            .EngineIndex = 0u, .UsePmgr2Psd = 0u, .FirstPmgrDomainOff = 0x3d0u,
            .PmgrBase = 0x350700000ULL,
            .Dart0Base = 0x2CD030000ULL, .Dart1Base = 0x2CD040000ULL,
            .MboxBase = 0x2CD050000ULL, .MboxSize = 0x4000u,
            .CoprocBase = 0x2CD800000ULL, .CoprocSize = 0x800000u,
        };
        assert(AppleAveAdtApplyOverrides(&ave, &ab) ==
               (APPLE_AVE_ADT_RES_COPROC | APPLE_AVE_ADT_RES_MBOX |
                APPLE_AVE_ADT_RES_DART0 | APPLE_AVE_ADT_RES_DART1 |
                APPLE_AVE_ADT_RES_PMGR));
        assert(ab.PmgrBase == 0x370700000ULL);
        assert(ab.Dart0Base == 0x2ED030000ULL);
        assert(ab.Dart1Base == 0x2ED040000ULL);
        assert(ab.MboxBase == 0x2ED050000ULL);
        assert(ab.CoprocBase == 0x2ED800000ULL);
    }
    free(buf);

    /* T8142 shifted by +0x10000000 in /arm-io/ranges */
    buf = read_blob(t8142_path, 0u, &len);
    assert(buf != NULL);
    {
        APPLE_ANE_ADT_MMIO ane;
        assert(AppleAneAdtQueryMmio(buf, len, &ane) == 1);
        assert(ane.ChipId == 0x8142u && ane.AneType == 0x210u);
        assert(AppleAneAdtSelectSupportedSoc(ane.ChipId, ane.AneType) == 0x8142u);
        assert(ane.EnginePa == 0x430000000ULL && ane.EngineSize == 0x2000000ULL);
        assert(ane.DartCount == 3u && ane.DartPa[0] == 0x431800000ULL &&
               ane.DartPa[1] == 0x431820000ULL && ane.DartPa[2] == 0x431840000ULL);
        assert(ane.PmgrPa == 0x390700000ULL);

        APPLE_AVD_ADT_MMIO avd;
        assert(AppleAvdAdtQueryMmio(buf, len, &avd) == 1);
        APPLE_AVD_MMIO_BASES b = {
            .PmgrBase = 0x380700000ULL, .DartBase = 0x501020000ULL,
            .CodeBase = 0x501080000ULL, .CodeSize = 0x14000u,
            .SramBase = 0x501094000ULL, .SramSize = 0x14000u,
            .MboxBase = 0x5010A8000ULL, .MboxSize = 0x4000u,
            .CtrlBase = 0x501100000ULL, .CtrlSize = 0x10000u,
            .UsePmgr2Psd = 0u,
        };
        assert(AppleAvdAdtApplyOverrides(&avd, &b) ==
               (APPLE_AVD_ADT_RES_AVD | APPLE_AVD_ADT_RES_DART | APPLE_AVD_ADT_RES_PMGR));
        assert(b.PmgrBase == 0x390700000ULL);
        assert(b.DartBase == 0x511020000ULL);
        assert(b.CodeBase == 0x511080000ULL);
        assert(b.SramBase == 0x511094000ULL);
        assert(b.MboxBase == 0x5110A8000ULL);
        assert(b.CtrlBase == 0x511100000ULL);

        APPLE_AVE_ADT_MMIO ave;
        assert(AppleAveAdtQueryEngineMmio(buf, len, "ave", "dart-ave", &ave) == 1);
        APPLE_AVE_MMIO_BASES ab = {
            .EngineIndex = 0u, .UsePmgr2Psd = 0u, .FirstPmgrDomainOff = 0x298u,
            .PmgrBase = 0x380700000ULL,
            .Dart0Base = 0x281080000ULL, .Dart1Base = 0x2810A0000ULL,
            .MboxBase = 0x281050000ULL, .MboxSize = 0x4000u,
            .CoprocBase = 0x281800000ULL, .CoprocSize = 0x800000u,
        };
        assert(AppleAveAdtApplyOverrides(&ave, &ab) ==
               (APPLE_AVE_ADT_RES_COPROC | APPLE_AVE_ADT_RES_MBOX |
                APPLE_AVE_ADT_RES_DART0 | APPLE_AVE_ADT_RES_DART1 |
                APPLE_AVE_ADT_RES_PMGR));
        assert(ab.PmgrBase == 0x390700000ULL);
        assert(ab.Dart0Base == 0x291080000ULL);
        assert(ab.Dart1Base == 0x2910A0000ULL);
        assert(ab.MboxBase == 0x291050000ULL);
        assert(ab.CoprocBase == 0x291800000ULL);
    }
    free(buf);

    /* T8152 shifted by +0x10000000 (PMGR2 + pmgr-child + single AVE Gen3 DART + direct AVD) */
    buf = read_blob(t8152_path, 0u, &len);
    assert(buf != NULL);
    {
        APPLE_ANE_ADT_MMIO ane;
        assert(AppleAneAdtQueryMmio(buf, len, &ane) == 1);
        assert(ane.ChipId == 0x8152u);
        assert(ane.PmgrIsPmgr2 == 1u);
        assert(ane.EnginePa == 0x428000000ULL && ane.EngineSize == 0x1970000ULL);
        assert(ane.PostOfficeMboxPa == 0x326020C00ULL);
        assert(ane.PsdPa == 0x313A10000ULL);
        assert(ane.Pmgr0Pa == 0x310700000ULL);
        assert(ane.PmgrSubPa == 0x31070C000ULL);
        assert(ane.DartCount == 4u && ane.DartPa[3] == 0x429860000ULL);

        APPLE_AVD_ADT_MMIO avd;
        assert(AppleAvdAdtQueryMmio(buf, len, &avd) == 1);
        assert(avd.PmgrIsPmgr2 == 1u);
        APPLE_AVD_MMIO_BASES b = {
            .PmgrBase = 0x303A10000ULL, .DartBase = 0x485020000ULL,
            .CtrlBase = 0x485100000ULL, .CtrlSize = 0x10000u,
            .WrapCtrlBase = 0x4850C0000ULL, .WrapCtrlSize = 0x4000u,
            .PioDmaBase = 0x485070000ULL, .PioDmaSize = 0x4000u,
            .UsePmgr2Psd = 1u,
        };
        assert(AppleAvdAdtApplyOverrides(&avd, &b) ==
               (APPLE_AVD_ADT_RES_AVD | APPLE_AVD_ADT_RES_DART | APPLE_AVD_ADT_RES_PMGR));
        assert(b.PmgrBase == 0x313A10000ULL);
        assert(b.DartBase == 0x495020000ULL);
        assert(b.CtrlBase == 0x495100000ULL);
        assert(b.WrapCtrlBase == 0x4950C0000ULL);
        assert(b.PioDmaBase == 0x495070000ULL);
        assert(b.CodeBase == 0ULL && b.SramBase == 0ULL && b.MboxBase == 0ULL);

        APPLE_AVE_ADT_MMIO ave;
        assert(AppleAveAdtQueryEngineMmio(buf, len, "ave", "dart-ave", &ave) == 1);
        APPLE_AVE_MMIO_BASES ab = {
            .EngineIndex = 0u, .UsePmgr2Psd = 1u, .FirstPmgrDomainOff = 0u,
            .PmgrBase = 0x303A10000ULL,
            .Pmgr0Base = 0x300700000ULL, .PmgrSubBase = 0x300708000ULL,
            .Dart0Base = 0x283020000ULL, .Dart1Base = 0ULL,
            .MboxBase = 0x283050000ULL, .MboxSize = 0x4000u,
            .CoprocBase = 0x281000000ULL, .CoprocSize = 0x7F4000u,
        };
        uint32_t applied = AppleAveAdtApplyOverrides(&ave, &ab);
        assert((applied & (APPLE_AVE_ADT_RES_COPROC | APPLE_AVE_ADT_RES_MBOX |
                           APPLE_AVE_ADT_RES_DART0 | APPLE_AVE_ADT_RES_PMGR |
                           APPLE_AVE_ADT_RES_PMGR_CHILD)) ==
               (APPLE_AVE_ADT_RES_COPROC | APPLE_AVE_ADT_RES_MBOX |
                APPLE_AVE_ADT_RES_DART0 | APPLE_AVE_ADT_RES_PMGR |
                APPLE_AVE_ADT_RES_PMGR_CHILD));
        assert((applied & APPLE_AVE_ADT_RES_DART1) == 0u);
        assert(ab.PmgrBase == 0x313A10000ULL);
        assert(ab.Pmgr0Base == 0x310700000ULL);
        assert(ab.PmgrSubBase == 0x310708000ULL);
        assert(ab.Dart0Base == 0x293020000ULL);
        assert(ab.Dart1Base == 0ULL); /* single Gen3 DART must NOT gain a second DART */
        assert(ab.MboxBase == 0x293050000ULL);
        assert(ab.CoprocBase == 0x291000000ULL);
    }
    free(buf);

    /* Unsupported SoC (T8132 M4 with spoofed ane-type=0x210) MUST fail closed */
    buf = read_blob(bad_soc_path, 0u, &len);
    assert(buf != NULL);
    {
        APPLE_ANE_ADT_MMIO ane;
        assert(AppleAneAdtQueryMmio(buf, len, &ane) == 1);
        assert(ane.ChipId == 0x8132u && ane.AneType == 0x210u);
        assert(AppleAneAdtSelectSupportedSoc(ane.ChipId, ane.AneType) == 0u);
        assert(AppleAvdAdtSupportedSoc(ane.ChipId) == 0u);
        assert(AppleAveAdtSupportedSoc(ane.ChipId) == 0u);
    }
    free(buf);

    /* Corrupt / unaligned / undersized ADT must safely ignore bad overrides */
    buf = read_blob(corrupt_path, 0u, &len);
    assert(buf != NULL);
    {
        APPLE_AVD_ADT_MMIO avd;
        (void)AppleAvdAdtQueryMmio(buf, len, &avd);
        APPLE_AVD_MMIO_BASES b = {
            .PmgrBase = 0x292800000ULL, .DartBase = 0x2CD010000ULL,
            .CodeBase = 0x2CD080000ULL, .CodeSize = 0x10000u,
            .SramBase = 0x2CD090000ULL, .SramSize = 0x12000u,
            .MboxBase = 0x2CD0A4000ULL, .MboxSize = 0x4000u,
            .CtrlBase = 0x2CD100000ULL, .CtrlSize = 0x10000u,
            .UsePmgr2Psd = 0u,
        };
        assert(AppleAvdAdtApplyOverrides(&avd, &b) == 0u);
        assert(b.PmgrBase == 0x292800000ULL);
        assert(b.DartBase == 0x2CD010000ULL);
        assert(b.CtrlBase == 0x2CD100000ULL);
    }
    free(buf);

    /* Fail-closed SoC matrix across unsupported chips */
    {
        const uint32_t ane_unsupported[] = {
            0x0000u, 0x6000u, 0x6001u, 0x6002u, 0x6020u, 0x6021u, 0x6022u,
            0x6032u, 0x6040u, 0x6041u,
            0x8103u, 0x8112u, 0x8122u, 0x8132u, 0x8140u, 0x9999u,
        };
        for (size_t i = 0; i < sizeof(ane_unsupported) / sizeof(ane_unsupported[0]); ++i) {
            uint32_t c = ane_unsupported[i];
            if (c != 0u) {
                assert(AppleAneAdtSelectSupportedSoc(c, 0x210u) == 0u);
                assert(AppleAneAdtSelectSupportedSoc(c, 0x310u) == 0u);
            } else {
                assert(AppleAneAdtSelectSupportedSoc(0u, 0u) == 0u);
                assert(AppleAneAdtSelectSupportedSoc(0u, 0x999u) == 0u);
            }

            const char *arch = AppleAneAdtArchNameAscii(c);
            const char *bios = AppleAneAdtBiosNameAscii(c);
            assert(strcmp(arch, "Apple Neural Engine") == 0);
            assert(strcmp(bios, "Apple ANE RTKit") == 0);
            assert(strstr(arch, "T8142") == NULL && strstr(arch, "M5") == NULL &&
                   strstr(arch, "H17") == NULL);
        }

        const uint32_t media_unsupported[] = {
            0x0000u, 0x6000u, 0x6001u, 0x6002u, 0x6020u, 0x6021u, 0x6022u,
            0x6032u, 0x6051u, 0x6052u,
            0x8103u, 0x8112u, 0x8132u, 0x8140u, 0x9999u,
        };
        for (size_t i = 0; i < sizeof(media_unsupported) / sizeof(media_unsupported[0]); ++i) {
            uint32_t c = media_unsupported[i];
            assert(AppleAvdAdtSupportedSoc(c) == 0u);
            assert(AppleAveAdtSupportedSoc(c) == 0u);
        }

        const uint32_t media_verified[] = {
            0x8122u, 0x6030u, 0x6031u, 0x6034u, 0x6040u, 0x6041u,
            0x8142u, 0x6050u, 0x8152u,
        };
        for (size_t i = 0; i < sizeof(media_verified) / sizeof(media_verified[0]); ++i) {
            uint32_t c = media_verified[i];
            uint32_t want = (c == 0x6034u) ? 0x6031u : c;
            assert(AppleAvdAdtSupportedSoc(c) == want);
            assert(AppleAveAdtSupportedSoc(c) == want);
        }

        /* Supported non-T8142 SoCs must never advertise T8142 / M5 / H17 */
        const uint32_t non_m5_supported[] = { 0x6030u, 0x6031u, 0x6034u, 0x8152u };
        for (size_t i = 0; i < sizeof(non_m5_supported) / sizeof(non_m5_supported[0]); ++i) {
            const char *arch = AppleAneAdtArchNameAscii(non_m5_supported[i]);
            const char *bios = AppleAneAdtBiosNameAscii(non_m5_supported[i]);
            assert(strstr(arch, "T8142") == NULL);
            assert(strstr(arch, "M5") == NULL);
            assert(strstr(arch, "H17") == NULL);
            assert(strstr(bios, "H17") == NULL);
        }

        /* T8142 itself still gets its exact H17 identity */
        assert(strcmp(AppleAneAdtArchNameAscii(0x8142u), "Apple M5 ANE (T8142 H17)") == 0);
        assert(strcmp(AppleAneAdtBiosNameAscii(0x8142u), "Apple H17 RTKit") == 0);

        /* T6050 (M5 Pro / J714s) is supported for ANE, AVD, and AVE; T6051 maps to T6050 ANE */
        assert(AppleAneAdtSelectSupportedSoc(0x6050u, 0x220u) == 0x6050u);
        assert(AppleAneAdtSelectSupportedSoc(0x6051u, 0x220u) == 0x6050u);
        assert(AppleAvdAdtSupportedSoc(0x6050u) == 0x6050u);
        assert(AppleAveAdtSupportedSoc(0x6050u) == 0x6050u);
        assert(strcmp(AppleAneAdtArchNameAscii(0x6050u), "Apple M5 Pro ANE (T6050 H17)") == 0);
        assert(strcmp(AppleAneAdtArchNameAscii(0x6051u), "Apple M5 Max ANE (T6051 H17)") == 0);
        assert(strcmp(AppleAneAdtBiosNameAscii(0x6050u), "Apple H17 RTKit") == 0);
    }
}

int main(int argc, char **argv)
{
    if (argc < 7) {
        fprintf(stderr, "usage: harness <j516c_or_none> <t6030> <t8142> <t8152> <bad_soc> <corrupt>\n");
        return 2;
    }

    if (strcmp(argv[1], "NONE") != 0) {
        uint32_t raw_len = 0u;
        uint8_t *raw = read_blob(argv[1], 0u, &raw_len);
        assert(raw != NULL);
        check_j516c_buffer(raw, raw_len);
        free(raw);

        uint32_t padded_len = 0u;
        uint8_t *padded = read_blob(argv[1], APPLE_ADT_MAP_BYTES_LARGE, &padded_len);
        assert(padded != NULL && padded_len == APPLE_ADT_MAP_BYTES_LARGE);
        check_j516c_buffer(padded, padded_len);
        free(padded);
        puts("J516c real ADT (raw + 608 KiB): PASS");
    }

    check_synthetic_shifted(argv[2], argv[3], argv[4], argv[5], argv[6]);
    puts("Synthetic shifted + fail-closed + naming: PASS");
    return 0;
}
"""


def _write_synthetic_adts(tmpdir: Path) -> dict[str, Path]:
    paths: dict[str, Path] = {}

    # 1. T6030 shifted by +0x20000000 via /arm-io/ranges (0x0 -> 0x220000000)
    t6030 = _build_synthetic_adt(
        chip_id=0x6030,
        arm_io_compat=b"arm-io,t6030\x00",
        ranges=[(0x0, 0x220000000, 0x200000000)],
        arm_io_children=[
            _build_node(
                "pmgr",
                [
                    ("compatible", b"pmgr1,t6030\x00"),
                    ("reg", _u64_pairs([(0x150700000, 0x10000)])),
                ],
            ),
            _build_node(
                "ane",
                [
                    ("compatible", b"iop,ascwrap-v6\x00"),
                    ("ane-type", _u32(0xC0)),
                    (
                        "reg",
                        _u64_pairs(
                            [
                                (0x109400000, 0x6C000),
                                (0x109050000, 0x4000),
                                (0x108000000, 0x2000000),
                                (0x150700000, 0x10000),
                            ]
                        ),
                    ),
                ],
            ),
            _build_node(
                "dart-ane",
                [
                    ("compatible", b"dart,t8110\x00"),
                    (
                        "reg",
                        _u64_pairs(
                            [
                                (0x109800000, 0x4000),
                                (0x109810000, 0x4000),
                                (0x109820000, 0x4000),
                                (0x109804000, 0x4000),
                            ]
                        ),
                    ),
                ],
            ),
            _build_node(
                "avd",
                [
                    ("compatible", b"avd,t6030\x00"),
                    ("reg", _u64_pairs([(0x10A000000, 0x1404000)])),
                ],
            ),
            _build_node(
                "dart-avd",
                [
                    ("compatible", b"dart,t8110\x00"),
                    ("reg", _u64_pairs([(0x10B010000, 0x4000)])),
                ],
            ),
            _build_node(
                "ave",
                [
                    ("compatible", b"ave2\x00"),
                    (
                        "reg",
                        _u64_pairs(
                            [
                                (0xCD100000, 0x45C000),
                                (0xCD800000, 0x800000),
                                (0xCD050000, 0x4000),
                                (0x1507003D0, 0x7C60),
                            ]
                        ),
                    ),
                ],
            ),
            _build_node(
                "dart-ave",
                [
                    ("compatible", b"dart,t8110\x00"),
                    ("reg", _u64_pairs([(0xCD030000, 0x4000), (0xCD040000, 0x4000)])),
                ],
            ),
        ],
    )
    paths["t6030"] = tmpdir / "t6030.adt"
    paths["t6030"].write_bytes(t6030)

    # 2. T8142 shifted by +0x10000000 via /arm-io/ranges (0x0 -> 0x10000000)
    t8142 = _build_synthetic_adt(
        chip_id=0x8142,
        arm_io_compat=b"arm-io,t8142\x00",
        ranges=[(0x0, 0x10000000, 0x600000000)],
        arm_io_children=[
            _build_node(
                "pmgr",
                [
                    ("compatible", b"pmgr1,t8142\x00"),
                    ("reg", _u64_pairs([(0x380700000, 0x18000)])),
                ],
            ),
            _build_node(
                "ane",
                [
                    ("compatible", b"iop,ascwrap-v7\x00"),
                    ("ane-type", _u32(0x210)),
                    (
                        "reg",
                        _u64_pairs(
                            [
                                (0x421600000, 0x6C000),
                                (0x421050000, 0x4000),
                                (0x420000000, 0x2000000),
                                (0x380700000, 0x18000),
                            ]
                        ),
                    ),
                ],
            ),
            _build_node(
                "dart-ane",
                [
                    ("compatible", b"dart,t8110\x00"),
                    (
                        "reg",
                        _u64_pairs(
                            [
                                (0x421800000, 0xC000),
                                (0x421820000, 0xC000),
                                (0x421840000, 0xC000),
                            ]
                        ),
                    ),
                ],
            ),
            _build_node(
                "avd",
                [
                    ("compatible", b"avd,t8142\x00"),
                    ("reg", _u64_pairs([(0x500000000, 0x1404000)])),
                ],
            ),
            _build_node(
                "dart-avd",
                [
                    ("compatible", b"dart,t8110\x00"),
                    ("reg", _u64_pairs([(0x501020000, 0x20000)])),
                ],
            ),
            _build_node(
                "ave",
                [
                    ("compatible", b"ave2\x00"),
                    (
                        "reg",
                        _u64_pairs(
                            [
                                (0x281100000, 0x45C000),
                                (0x281800000, 0x800000),
                                (0x281050000, 0x4000),
                                (0x380700298, 0x7D90),
                            ]
                        ),
                    ),
                ],
            ),
            _build_node(
                "dart-ave",
                [
                    ("compatible", b"dart,t8110\x00"),
                    ("reg", _u64_pairs([(0x281080000, 0xC000), (0x2810A0000, 0xC000)])),
                ],
            ),
        ],
    )
    paths["t8142"] = tmpdir / "t8142.adt"
    paths["t8142"].write_bytes(t8142)

    # 3. T8152 shifted by +0x10000000 via /arm-io/ranges (0x0 -> 0x210000000)
    t8152 = _build_synthetic_adt(
        chip_id=0x8152,
        arm_io_compat=b"arm-io,t8152\x00",
        ranges=[(0x0, 0x210000000, 0x300000000)],
        arm_io_children=[
            _build_node(
                "pmgr",
                [
                    ("compatible", b"pmgr2,t8152\x00pmgr2,arch\x00"),
                    ("reg", _u64_pairs([(0x103A10000, 0x10000)])),
                ],
            ),
            _build_node(
                "pmgr-child",
                [
                    ("reg", _u64_pairs([(0x100700000, 0x10000)])),
                ],
            ),
            _build_node(
                "ane",
                [
                    ("compatible", b"iop,ascwrap-v8\x00"),
                    ("ane-type", _u32(0x310)),
                    (
                        "reg",
                        _u64_pairs(
                            [
                                (0x218000000, 0x1970000),
                                (0x219600000, 0x74000),
                                (0x116020000, 0x20000),
                            ]
                        ),
                    ),
                    ("msgbox-mailbox-num", _u32(12)),
                    ("msgbox-using-postoffice", _u32(1)),
                    ("msgbox-using-alias", _u32(1)),
                ],
            ),
            _build_node(
                "dart-ane",
                [
                    ("compatible", b"dart,t8152\x00"),
                    (
                        "reg",
                        _u64_pairs(
                            [
                                (0x219800000, 0xC000),
                                (0x219820000, 0xC000),
                                (0x219840000, 0xC000),
                                (0x219860000, 0xC000),
                            ]
                        ),
                    ),
                ],
            ),
            _build_node(
                "avd",
                [
                    ("compatible", b"avd,t8152\x00"),
                    ("reg", _u64_pairs([(0x284000000, 0x1404000)])),
                ],
            ),
            _build_node(
                "dart-avd",
                [
                    ("compatible", b"dart,t8152\x00"),
                    ("reg", _u64_pairs([(0x285020000, 0xC000)])),
                ],
            ),
            _build_node(
                "ave",
                [
                    ("compatible", b"ave3\x00"),
                    (
                        "reg",
                        _u64_pairs(
                            [
                                (0x83100000, 0x45C000),
                                (0x81000000, 0x7F4000),
                                (0x83050000, 0x4000),
                            ]
                        ),
                    ),
                ],
            ),
            _build_node(
                "dart-ave",
                [
                    ("compatible", b"dart,t8152\x00"),
                    # Include a 2nd entry to confirm single-DART T8152 keeps Dart1Base == 0
                    ("reg", _u64_pairs([(0x83020000, 0xC000), (0x83040000, 0xC000)])),
                ],
            ),
        ],
    )
    paths["t8152"] = tmpdir / "t8152.adt"
    paths["t8152"].write_bytes(t8152)

    # 4. Unsupported SoC (T8132 M4) with spoofed ane-type=0x210
    bad_soc = _build_synthetic_adt(
        chip_id=0x8132,
        arm_io_compat=b"arm-io,t8132\x00",
        ranges=[(0x0, 0x200000000, 0x400000000)],
        arm_io_children=[
            _build_node(
                "ane",
                [
                    ("ane-type", _u32(0x210)),
                    ("reg", _u64_pairs([(0x220000000, 0x2000000)])),
                ],
            ),
            _build_node("avd", [("reg", _u64_pairs([(0x300000000, 0x1404000)]))]),
            _build_node("ave", [("reg", _u64_pairs([(0x81000000, 0x45C000), (0x81800000, 0x800000), (0x81050000, 0x4000)]))]),
        ],
    )
    paths["bad_soc"] = tmpdir / "bad_soc.adt"
    paths["bad_soc"].write_bytes(bad_soc)

    # 5. Unaligned / undersized / mismatched PMGR2 ADT for T6031 (must ignore bad overrides)
    corrupt = _build_synthetic_adt(
        chip_id=0x6031,
        arm_io_compat=b"arm-io,t6031\x00",
        ranges=[(0x0, 0x200000000, 0x400000000)],
        arm_io_children=[
            _build_node(
                "pmgr",
                [
                    ("compatible", b"pmgr2,arch\x00"),  # wrong PMGR generation for T6031
                    ("reg", _u64_pairs([(0x92800000, 0x10000)])),
                ],
            ),
            _build_node(
                "avd0",
                [("reg", _u64_pairs([(0xCC001000, 0x10000)]))],  # unaligned + undersized
            ),
            _build_node(
                "dart-avd0",
                [("reg", _u64_pairs([(0xCD011000, 0x4000)]))],  # not 16 KiB aligned
            ),
        ],
    )
    paths["corrupt"] = tmpdir / "corrupt.adt"
    paths["corrupt"].write_bytes(corrupt)

    return paths


class MediaNpuAdtUnificationTests(unittest.TestCase):
    def test_host_c_adt_discovery_real_j516c_and_synthetic(self) -> None:
        j516c_path = _resolve_j516c_adt_path()
        j516c_arg = str(j516c_path) if j516c_path is not None else "NONE"

        with tempfile.TemporaryDirectory(prefix="media-npu-adt-") as td:
            tmpdir = Path(td)
            adts = _write_synthetic_adts(tmpdir)
            harness_src = tmpdir / "harness.c"
            harness_bin = tmpdir / "harness"
            harness_src.write_text(HARNESS_C, encoding="utf-8")

            cc = os.environ.get("CC", "cc")
            compile_cmd = [
                cc,
                "-std=c11",
                "-Wall",
                "-Wextra",
                "-Werror",
                f"-I{REPO / 'common/adt'}",
                f"-I{REPO / 'drivers/AppleAne'}",
                f"-I{REPO / 'drivers/AppleAvd'}",
                f"-I{REPO / 'drivers/AppleAve'}",
                str(harness_src),
                "-o",
                str(harness_bin),
            ]
            proc = subprocess.run(compile_cmd, capture_output=True, text=True)
            self.assertEqual(
                proc.returncode,
                0,
                f"host C harness failed to compile:\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}",
            )

            run_cmd = [
                str(harness_bin),
                j516c_arg,
                str(adts["t6030"]),
                str(adts["t8142"]),
                str(adts["t8152"]),
                str(adts["bad_soc"]),
                str(adts["corrupt"]),
            ]
            run = subprocess.run(run_cmd, capture_output=True, text=True)
            self.assertEqual(
                run.returncode,
                0,
                f"host C harness failed:\nSTDOUT:\n{run.stdout}\nSTDERR:\n{run.stderr}",
            )
            if j516c_arg != "NONE":
                self.assertIn("J516c real ADT (raw + 608 KiB): PASS", run.stdout)
            self.assertIn("Synthetic shifted + fail-closed + naming: PASS", run.stdout)

    def test_apple_ane_fail_closed_and_no_default_t8142_branding(self) -> None:
        ane_c = (REPO / "drivers/AppleAne/AppleAne.c").read_text(encoding="utf-8")
        ane_inx = (REPO / "drivers/AppleAne/AppleAne.inx").read_text(encoding="utf-8")
        ane_test_c = (REPO / "drivers/AppleAne/tools/ane-test.c").read_text(encoding="utf-8")

        self.assertIn('#include "AppleAneAdt.h"', ane_c)
        self.assertIn("AppleAneAdtQueryMmio", ane_c)
        self.assertIn("AppleAneAdtSelectSupportedSoc", ane_c)

        # AneHwCreate must leave Profile = NULL so Glass#288's fail-closed check is live
        create_block = ane_c[ane_c.index("AneHwCreate("):ane_c.index("AneHwConfigureFromResourcesEx(")]
        self.assertNotIn("dev->Profile = &g_ProfileT8142", create_block)

        # AneProf must NOT silently default NULL to &g_ProfileT8142
        prof_block = ane_c[ane_c.index("AneProf("):ane_c.index("AneRtkEnqueue(")]
        self.assertNotIn("&g_ProfileT8142", prof_block)

        # AneHwGetVersionStrings must return neutral strings when Profile is NULL
        ver_block = ane_c[ane_c.index("AneHwGetVersionStrings("):ane_c.index("AneHwDestroy(")]
        self.assertIn('L"Apple Neural Engine"', ver_block)
        self.assertIn('L"Apple ANE RTKit"', ver_block)

        # INF version bumped monotonically (>= 0.2.17.4) with generic naming
        ver_match = re.search(
            r"(?m)^DriverVer\s*=\s*\d{2}/\d{2}/\d{4},(\d+\.\d+\.\d+\.\d+)\s*$",
            ane_inx,
        )
        self.assertIsNotNone(ver_match, "AppleAne.inx missing DriverVer")
        ver_tuple = tuple(int(part) for part in ver_match.group(1).split("."))
        self.assertGreaterEqual(ver_tuple, (0, 2, 17, 4))
        self.assertIn('ACPI\\AURAANE0', ane_inx)
        self.assertNotIn("T8142", ane_inx)
        self.assertNotIn("Apple M5", ane_inx)
        self.assertNotIn('L"Apple Neural Engine (H17)"', ane_test_c)

    def test_apple_avd_live_adt_overrides_and_inf_contract(self) -> None:
        avd_c = (REPO / "drivers/AppleAvd/AppleAvd.c").read_text(encoding="utf-8")
        avd_inx = (REPO / "drivers/AppleAvd/AppleAvd.inx").read_text(encoding="utf-8")
        adt_win_h = (REPO / "common/adt/AppleAdtWin.h").read_text(encoding="utf-8")

        self.assertIn('#include "AppleAvdAdt.h"', avd_c)
        self.assertIn("AppleAvdAdtSupportedSoc", avd_c)
        self.assertIn("AppleAvdAdtQueryMmio", avd_c)
        self.assertIn("AppleAvdAdtApplyOverrides", avd_c)
        self.assertTrue(
            "AppleAdtMapBytesForChip" in avd_c
            or ("AppleAdtWinMapForChip" in avd_c and "AppleAdtMapBytesForChip" in adt_win_h)
        )

        # Preserve KMDF 1.33, LPAC DACLs, NX runtime opt-in, and monotonic DriverVer >= 0.2.2.0
        ver_match = re.search(
            r"(?m)^DriverVer\s*=\s*\d{2}/\d{2}/\d{4},(\d+\.\d+\.\d+\.\d+)\s*$",
            avd_inx,
        )
        self.assertIsNotNone(ver_match, "AppleAvd.inx missing DriverVer")
        ver_tuple = tuple(int(part) for part in ver_match.group(1).split("."))
        self.assertGreaterEqual(ver_tuple, (0, 2, 2, 0))
        self.assertIn("AppleAvdAdtLookupProfile", avd_c)
        self.assertIn("AppleAvdAdtValidateMmio", avd_c)
        self.assertIn("KmdfLibraryVersion = 1.33", avd_inx)
        self.assertIn("AvdApplyLpacDeviceDacl", avd_c)
        self.assertIn("ExInitializeDriverRuntime(DrvRtPoolNxOptIn)", avd_c)

    def test_apple_ave_live_adt_overrides_and_inf_contract(self) -> None:
        ave_c = (REPO / "drivers/AppleAve/AppleAve.c").read_text(encoding="utf-8")
        ave_inx = (REPO / "drivers/AppleAve/AppleAve.inx").read_text(encoding="utf-8")

        self.assertIn('#include "AppleAveAdt.h"', ave_c)
        self.assertIn("AppleAveAdtSupportedSoc", ave_c)
        self.assertIn("AppleAveAdtQueryEngineMmio", ave_c)
        self.assertIn("AppleAveAdtApplyOverrides", ave_c)
        self.assertIn("AppleAveAdtLookupEngine", ave_c)
        self.assertIn("AppleAveAdtResolveFwLayout", ave_c)

        # AveInitHardware must map p->Pmgr0Base / p->PmgrSubBase rather than literal constants
        init_hw = ave_c[ave_c.index("AveInitHardware("):ave_c.index("AveApplyLpacDeviceDacl(")]
        self.assertNotIn("0x300700000ULL", init_hw)
        self.assertNotIn("0x300708000ULL", init_hw)
        self.assertIn("p->Pmgr0Base", init_hw)
        self.assertIn("p->PmgrSubBase", init_hw)

        # Preserve KMDF 1.33, LPAC DACLs, NX runtime opt-in, and monotonic DriverVer >= 0.2.2.0
        ver_match = re.search(
            r"(?m)^DriverVer\s*=\s*\d{2}/\d{2}/\d{4},(\d+\.\d+\.\d+\.\d+)\s*$",
            ave_inx,
        )
        self.assertIsNotNone(ver_match, "AppleAve.inx missing DriverVer")
        ver_tuple = tuple(int(part) for part in ver_match.group(1).split("."))
        self.assertGreaterEqual(ver_tuple, (0, 2, 2, 0))
        self.assertIn("KmdfLibraryVersion = 1.33", ave_inx)
        self.assertIn("AveApplyLpacDeviceDacl", ave_c)
        self.assertIn("ExInitializeDriverRuntime(DrvRtPoolNxOptIn)", ave_c)

    def test_apple_isp_live_adt_routing_and_inf_contract(self) -> None:
        isp_c = (REPO / "drivers/AppleIsp/AppleIsp.c").read_text(encoding="utf-8")
        isp_direct_c = (REPO / "drivers/AppleIsp/AppleIspDirect.c").read_text(encoding="utf-8")
        isp_direct_h = (REPO / "drivers/AppleIsp/AppleIspDirect.h").read_text(encoding="utf-8")
        isp_inx = (REPO / "drivers/AppleIsp/AppleIsp.inx").read_text(encoding="utf-8")

        self.assertIn('#include "AppleIspAdtCore.h"', isp_direct_h)
        self.assertIn("AppleIspAdtQueryMmio", isp_direct_c)
        self.assertIn("AppleIspAdtResolveBackend", isp_direct_c)
        self.assertIn("AppleIspDirectResolveRoute", isp_c)
        self.assertIn("AppleIspVerifyLegacyT6020", isp_c)
        self.assertIn("ntasi_isp_t6020_legacy_allowed", isp_c)

        ver_match = re.search(
            r"(?m)^DriverVer\s*=\s*\d{2}/\d{2}/\d{4},(\d+\.\d+\.\d+\.\d+)\s*$",
            isp_inx,
        )
        self.assertIsNotNone(ver_match, "AppleIsp.inx missing DriverVer")
        ver_tuple = tuple(int(part) for part in ver_match.group(1).split("."))
        self.assertGreaterEqual(ver_tuple, (0, 3, 42, 0))


if __name__ == "__main__":
    unittest.main()
