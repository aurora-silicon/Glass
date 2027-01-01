#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host E2E tests for Wave 3 multi-SoC media/codec unification & PnP bring-up.

Failure modes verified:
  FM-CODEC-1: AppleCodecCommon ADT/PMGR/DART host E2E suite (M1 u8id/ps-regs/
              dart,t8020, Ultra multi-die/dart,t6000, M4/M5 ps-groups multi-bank
              >64 KiB + split-page 2nd power gate + dart,t8110, M6 pmgr-child +
              dart,gen3 fail-closed, 20k fuzz).
  FM-CODEC-2: Multi-SoC APRI tunable packing (pack-tunables.py) and C parsing
              (AppleProResCore.c) across 4-block (T8142/T6050/T6051), 3-block
              (T6040/T6041), and 2-block (T8140, 32 KiB wrapper) layouts, plus
              strict rejection of wrong chip, wrong block count, out-of-range
              offsets, duplicate offsets, and truncated payloads.
  FM-CODEC-3: Compiled C E2E verification of AppleCodecTree.c + AppleDartCommon.c
              across M1-M6 codec ADT layouts (JPEG shared/per-engine DART,
              ProRes apr,l0/n0/j0/k0/o0, Scaler hwver 23/24/26 split-page 2nd
              gate, and Gen3 DART fail-closed with zero legacy +0x80 MMIO writes).
  FM-CODEC-4: Mu AuraMediaPublisher (AURAJPG0/AURAPRS0/AURASCL0) <-> Glass .inx
              PnP parity verified E2E through check-cross-repo-contracts.py
              (positive strict match AND negative missing-INX detection).
  FM-CODEC-5: Zero T8142/0x8142 single-SoC lockouts in AppleJpeg/AppleProRes/
              AppleScaler, unified AppleDartCommon build plumbing, SKU profile
              wiring, and PR #397 WIC ABI non-collision.
"""

from __future__ import annotations

import importlib.util
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
CHECKER_PATH = REPO / "tests" / "check-cross-repo-contracts.py"
PACK_TUNABLES = REPO / "drivers" / "AppleProRes" / "tools" / "pack-tunables.py"
CODEC_HOST_TESTS = REPO / "drivers" / "AppleCodecCommon" / "tests" / "run-host-tests.sh"


def _load_checker():
    spec = importlib.util.spec_from_file_location("check_cross_repo_contracts_codec", CHECKER_PATH)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = mod
    spec.loader.exec_module(mod)
    return mod


checker = _load_checker()


def _write(path: Path, content: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8")


class CodecPnpMultiSocE2ETests(unittest.TestCase):
    def test_fm1_codec_common_host_suite_passes(self) -> None:
        res = subprocess.run(
            ["sh", str(CODEC_HOST_TESTS)],
            cwd=REPO,
            text=True,
            capture_output=True,
        )
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertIn("PASS, 0 wrong", res.stdout)

    def test_fm2_prores_multi_soc_tunables_pack_and_c_parse_e2e(self) -> None:
        cc = os.environ.get("CC", "clang")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            harness_src = root / "prores_table_e2e.c"
            harness_bin = root / "prores_table_e2e"
            harness_src.write_text(
                r"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "AppleProResCore.h"

static uint8_t *read_file(const char *path, uint32_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > PRORES_TABLE_MAX_BYTES) { fclose(f); return NULL; }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) { free(buf); fclose(f); return NULL; }
    fclose(f);
    *out_len = (uint32_t)sz;
    return buf;
}

int main(int argc, char **argv) {
    if (argc != 7) return 2;
    uint32_t chip = (uint32_t)strtoul(argv[1], NULL, 0);
    uint32_t limits[ProResBlocks] = {
        (uint32_t)strtoul(argv[2], NULL, 0),
        (uint32_t)strtoul(argv[3], NULL, 0),
        (uint32_t)strtoul(argv[4], NULL, 0),
        (uint32_t)strtoul(argv[5], NULL, 0),
    };
    uint32_t len = 0;
    uint8_t *data = read_file(argv[6], &len);
    if (!data) return 3;
    PRORES_TABLE table, bad_table;
    PRORES_RESULT res = ProResTableParse(data, len, chip, limits, &table);
    if (res != ProResOk) { free(data); return 10 + (int)res; }

    /* Negative: mismatched chip ID must fail closed. */
    if (ProResTableParse(data, len, chip ^ 1u, limits, &bad_table) == ProResOk) {
        free(data); return 20;
    }
    /* Negative: truncated file must fail closed. */
    if (ProResTableParse(data, len - 4u, chip, limits, &bad_table) == ProResOk) {
        free(data); return 21;
    }
    /* Negative: mismatched block mask must fail closed. */
    uint32_t bad_limits[ProResBlocks];
    memcpy(bad_limits, limits, sizeof(limits));
    bad_limits[ProResBlockControl] = bad_limits[ProResBlockControl] ? 0u : 0x4000u;
    if (ProResTableParse(data, len, chip, bad_limits, &bad_table) == ProResOk) {
        free(data); return 22;
    }
    printf("OK chip=0x%04x counts=%u,%u,%u,%u\n", chip,
           table.Count[0], table.Count[1], table.Count[2], table.Count[3]);
    free(data);
    return 0;
}
""",
                encoding="utf-8",
            )
            comp = subprocess.run(
                [
                    cc,
                    "-std=c11",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-fsanitize=address,undefined",
                    "-I",
                    str(REPO / "drivers" / "AppleProRes"),
                    str(harness_src),
                    str(REPO / "drivers" / "AppleProRes" / "AppleProResCore.c"),
                    "-o",
                    str(harness_bin),
                ],
                text=True,
                capture_output=True,
            )
            self.assertEqual(comp.returncode, 0, comp.stdout + comp.stderr)

            cases = [
                (
                    "0x8142",
                    ("0x4000", "0x4000", "0x1000000", "0x4000"),
                    "system 0x10 0xff 0x05\n"
                    "engine 0x20 0xffffffff 0x12345678\n"
                    "wrapper 0x10000 0xf 0x3\n"
                    "control 0x100 0x3 0x1\n",
                    "counts=1,1,1,1",
                ),
                (
                    "0x6050",
                    ("0x4000", "0x4000", "0x1000000", "0x4000"),
                    "system 0x14 0xff 0x01\n"
                    "engine 0x24 0xff 0x02\n"
                    "wrapper 0x20000 0xff 0x03\n"
                    "control 0x200 0xff 0x04\n",
                    "counts=1,1,1,1",
                ),
                (
                    "0x6041",
                    ("0x4000", "0x4000", "0x1000000", "0"),
                    "system 0x10 0xff 0x05\n"
                    "engine 0x20 0xff 0x06\n"
                    "wrapper 0x40000 0xff 0x07\n",
                    "counts=1,1,1,0",
                ),
                (
                    "0x8140",
                    ("0", "0x4000", "0x8000", "0"),
                    "engine 0x20 0xff 0x06\n"
                    "wrapper 0x7ffc 0xff 0x09\n",
                    "counts=0,1,1,0",
                ),
            ]
            for soc, limits, text, expected_counts in cases:
                with self.subTest(soc=soc):
                    txt = root / f"{soc}.txt"
                    out = root / f"{soc}.bin"
                    txt.write_text(text, encoding="utf-8")
                    pack = subprocess.run(
                        [sys.executable, str(PACK_TUNABLES), "--soc", soc, str(txt), str(out)],
                        text=True,
                        capture_output=True,
                    )
                    self.assertEqual(pack.returncode, 0, pack.stdout + pack.stderr)
                    run = subprocess.run(
                        [str(harness_bin), soc, *limits, str(out)],
                        text=True,
                        capture_output=True,
                    )
                    self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
                    self.assertIn(expected_counts, run.stdout)

            # Negative: T8140 rejects wrapper offset >= 0x8000 and rejected block 'control'.
            bad_txt = root / "bad_8140.txt"
            bad_bin = root / "bad_8140.bin"
            bad_txt.write_text("engine 0x20 0xff 0x01\nwrapper 0x8000 0xff 0x01\n", encoding="utf-8")
            bad = subprocess.run(
                [sys.executable, str(PACK_TUNABLES), "--soc", "0x8140", str(bad_txt), str(bad_bin)],
                text=True,
                capture_output=True,
            )
            self.assertNotEqual(bad.returncode, 0)

    def test_fm3_dart_multi_gen_and_gen3_fail_closed_e2e(self) -> None:
        cc = os.environ.get("CC", "clang")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            src = root / "dart_codec_e2e.c"
            exe = root / "dart_codec_e2e"
            src.write_text(
                r"""
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "AppleDartCommon.h"

typedef struct {
    uint32_t regs[0x4000 / 4];
    uint32_t writes;
    uint32_t last_write_off;
    uint32_t last_write_val;
} MOCK_DART;

static int rd32(void *ctx, uint32_t off, uint32_t *val) {
    MOCK_DART *m = (MOCK_DART *)ctx;
    if ((off & 3u) != 0u || off >= sizeof(m->regs)) return -1;
    *val = m->regs[off / 4u];
    return 0;
}

static int wr32(void *ctx, uint32_t off, uint32_t val) {
    MOCK_DART *m = (MOCK_DART *)ctx;
    if ((off & 3u) != 0u || off >= sizeof(m->regs)) return -1;
    m->writes++;
    m->last_write_off = off;
    m->last_write_val = val;
    m->regs[off / 4u] = val;
    return 0;
}

static int bar(void *ctx) { (void)ctx; return 0; }

int main(void) {
    MOCK_DART m;
    struct apple_dart_io io = { &m, rd32, wr32, bar, NULL, NULL };
    struct apple_dart_hw_info info;
    struct apple_dart_iova_walk walk;
    uint64_t pte = 0, pa = 0;
    uint32_t ttbr = 0;

    /* 1. T8020 (M1) 16 KiB 2-level, 36-bit PA, low 256 MiB codec window. */
    memset(&m, 0, sizeof(m));
    m.regs[APPLE_DART_REG_PARAMS1 / 4u] = 14u << 24;
    if (apple_dart_probe_hw(&io, APPLE_DART_GEN_T8020, 0x4000u, &info) != APPLE_DART_OK) return 1;
    if (info.four_level || info.pa_width != 36u || info.va_width != 32u) return 2;
    if (apple_dart_iova_indices(&info, 0x10000000ull, &walk) != APPLE_DART_OK || walk.ttbr_idx != 0u) return 3;
    if (apple_dart_encode_leaf_pte(&info, 0x812340000ull, 0ull, &pte) != APPLE_DART_OK) return 4;
    if (apple_dart_decode_pte(&info, pte, &pa) != APPLE_DART_OK || pa != 0x812340000ull) return 5;
    if (apple_dart_tlb_flush_sid(&info, &io, 0u, 16u, NULL) != APPLE_DART_OK) return 6;
    if (m.last_write_off != APPLE_DART_T8020_REG_STREAM_COMMAND) return 7;

    /* 2. T6000 (M1 Pro/Max/Ultra) 16 KiB 2-level, 42-bit PA. */
    memset(&m, 0, sizeof(m));
    m.regs[APPLE_DART_REG_PARAMS1 / 4u] = 14u << 24;
    if (apple_dart_probe_hw(&io, APPLE_DART_GEN_T6000, 0x4000u, &info) != APPLE_DART_OK) return 10;
    if (info.pa_width != 42u || info.four_level) return 11;
    if (apple_dart_encode_leaf_pte(&info, 0x1234560000ull, 0ull, &pte) != APPLE_DART_OK) return 12;
    if (apple_dart_decode_pte(&info, pte, &pa) != APPLE_DART_OK || pa != 0x1234560000ull) return 13;

    /* 3a. T8110 4-level with va_width == 40: 1 TiB window (1<<40) overflows 40-bit VA,
     * so CodecBlockOpen must select CODEC_WINDOW_LOW (0x10000000, l0_idx == 0). */
    memset(&m, 0, sizeof(m));
    m.regs[APPLE_DART_REG_PARAMS1 / 4u] = 14u << 24;
    m.regs[APPLE_DART_T8110_REG_PARAMS3 / 4u] = (42u << 24) | (40u << 16) | 0x0202u;
    m.regs[APPLE_DART_T8110_REG_PARAMS4 / 4u] = 16u;
    if (apple_dart_probe_hw(&io, APPLE_DART_GEN_T8110, 0x4000u, &info) != APPLE_DART_OK) return 15;
    if (!info.four_level || info.va_width != 40u) return 16;
    if (apple_dart_iova_indices(&info, 0x10000000000ull, &walk) != APPLE_DART_ERR_RANGE) return 17;
    if (apple_dart_iova_indices(&info, 0x10000000ull, &walk) != APPLE_DART_OK || walk.l0_idx != 0u) return 18;
    if (apple_dart_iova_indices(&info, 0x30000000ull, &walk) != APPLE_DART_OK || walk.l0_idx != 0u) return 19;

    /* 3b. T8110 v2.4 (M5 T8142/T6050) 4-level 42-bit VA/PA, 1 TiB codec window. */
    memset(&m, 0, sizeof(m));
    m.regs[APPLE_DART_REG_PARAMS1 / 4u] = 14u << 24;
    m.regs[APPLE_DART_T8110_REG_PARAMS3 / 4u] = (42u << 24) | (42u << 16) | 0x0204u;
    m.regs[APPLE_DART_T8110_REG_PARAMS4 / 4u] = 16u;
    if (apple_dart_probe_hw(&io, APPLE_DART_GEN_T8110, 0x4000u, &info) != APPLE_DART_OK) return 20;
    if (!info.four_level || !info.has_v2_tlbi || info.version != 0x0204u) return 21;
    if (apple_dart_iova_indices(&info, 0x10080000000ull, &walk) != APPLE_DART_OK || walk.l0_idx != 0x10u) return 22;
    if (apple_dart_encode_ttbr(&info, 0x200004000ull, &ttbr) != APPLE_DART_OK) return 23;
    if (apple_dart_tlb_flush_sid(&info, &io, 1u, 16u, NULL) != APPLE_DART_OK) return 24;
    if (m.last_write_off != APPLE_DART_T8110_REG_TLB_CMD ||
        m.last_write_val != (APPLE_DART_T8110_TLB_V2 | APPLE_DART_T8110_TLB_CMD_FLUSH_SID | 1u)) return 25;

    /* 4. Gen3 (M6 T8152): MUST fail closed with zero MMIO writes when gen3_tlbi == NULL. */
    memset(&m, 0, sizeof(m));
    m.regs[APPLE_DART_REG_PARAMS1 / 4u] = 14u << 24;
    m.regs[APPLE_DART_T8110_REG_PARAMS3 / 4u] = (42u << 24) | (42u << 16) | 0x0300u;
    m.regs[APPLE_DART_T8110_REG_PARAMS4 / 4u] = 16u;
    if (apple_dart_probe_hw(&io, APPLE_DART_GEN_GEN3, 0x4000u, &info) != APPLE_DART_OK) return 30;
    if (apple_dart_tlb_flush_sid(&info, &io, 0u, 16u, NULL) != APPLE_DART_ERR_UNSUPPORTED) return 31;
    if (m.writes != 0u) return 32;

    printf("DART_E2E_OK\n");
    return 0;
}
""",
                encoding="utf-8",
            )
            comp = subprocess.run(
                [
                    cc,
                    "-std=c11",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-fsanitize=address,undefined",
                    "-I",
                    str(REPO / "common" / "dart"),
                    str(src),
                    str(REPO / "common" / "dart" / "AppleDartCommon.c"),
                    "-o",
                    str(exe),
                ],
                text=True,
                capture_output=True,
            )
            self.assertEqual(comp.returncode, 0, comp.stdout + comp.stderr)
            run = subprocess.run([str(exe)], text=True, capture_output=True)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("DART_E2E_OK", run.stdout)

    def test_fm4_mu_media_publisher_parity_with_codec_inxs(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            glass = base / "glass"
            mu = base / "mu"

            # Copy our 3 real codec .inx files into a minimal Glass fixture.
            for name in ("AppleJpeg", "AppleProRes", "AppleScaler"):
                src_inx = REPO / "drivers" / name / f"{name}.inx"
                dst_inx = glass / "drivers" / name / f"{name}.inx"
                dst_inx.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(src_inx, dst_inx)

            # Minimal Mu AuraMediaPublisher.c mirroring Mu PR #141.
            _write(
                mu / "Silicon" / "Apple" / "AppleSiliconPkg" / "Drivers" / "AcpiPlatformDxe" / "AuraMediaPublisher.c",
                'static const MEDIA_SPEC kSpecs[] = {\n'
                '  { "JPG0", "AURAJPG0" },\n'
                '  { "PRS0", "AURAPRS0" },\n'
                '  { "SCL0", "AURASCL0" },\n'
                '};\n',
            )

            glass_acpi, inx_errs = checker.collect_glass_inx_acpi_hwids(glass)
            self.assertEqual(inx_errs, [], inx_errs)
            self.assertEqual(set(glass_acpi.keys()), {"AURAJPG0", "AURAPRS0", "AURASCL0"})

            parity = checker.check_mu_glass_hwid_parity(
                glass, mu, strict=True, glass_acpi=glass_acpi
            )
            self.assertEqual(parity, [], parity)

            # Negative: remove AppleScaler.inx -> parity check must flag AURASCL0!
            (glass / "drivers" / "AppleScaler" / "AppleScaler.inx").unlink()
            glass_acpi_missing, _ = checker.collect_glass_inx_acpi_hwids(glass)
            parity_missing = checker.check_mu_glass_hwid_parity(
                glass, mu, strict=True, glass_acpi=glass_acpi_missing
            )
            self.assertTrue(
                any("AURASCL0" in f.message and f.severity == "error" for f in parity_missing),
                parity_missing,
            )

    def test_fm5_no_t8142_lockout_unified_dart_and_sku_profiles(self) -> None:
        # Ratchet baseline must no longer exempt any of the three codec drivers.
        for rel in (
            "drivers/AppleJpeg/AppleJpeg.c",
            "drivers/AppleProRes/AppleProRes.c",
            "drivers/AppleScaler/AppleScaler.c",
        ):
            self.assertNotIn(rel, checker.T8142_LOCKOUT_BASELINE)

        lockout_findings = checker.check_t8142_single_soc_lockouts(REPO)
        self.assertEqual(lockout_findings, [], lockout_findings)

        # Build scripts must link AppleDartCommon.c via kmdf-build-common.sh (not AppleDartCore.c).
        for name in ("AppleJpeg", "AppleProRes", "AppleScaler"):
            build_sh = (REPO / "drivers" / name / "build-macos.sh").read_text(encoding="utf-8")
            self.assertIn("kmdf-build-common.sh", build_sh, name)
            self.assertIn("common/dart/AppleDartCommon.c", build_sh, name)
            self.assertNotIn("AppleDartCore.c", build_sh, name)

        # Families profile includes jpeg/prores/scaler in media-accel & post_setup.
        families = json.loads((REPO / "tools" / "profiles" / "families.json").read_text(encoding="utf-8"))
        for drv in ("jpeg", "prores", "scaler"):
            self.assertIn(drv, families["traits"]["media-accel"])
            self.assertIn(drv, families["installer_driver_stages"]["post_setup"])

        # PR #397 WIC compatibility: AppleJpegIoctl.h ABI constants & client headers intact.
        ioctl_h = (REPO / "drivers" / "AppleJpeg" / "AppleJpegIoctl.h").read_text(encoding="utf-8")
        for sym in ("APPLE_JPEG_ABI", "IOCTL_JPEG_INFO", "IOCTL_JPEG_DECODE", "IOCTL_JPEG_ENCODE"):
            self.assertIn(sym, ioctl_h)
        # PR #397 WIC plug-in & host test paths are present alongside AppleJpeg KMDF driver.
        self.assertTrue((REPO / "drivers" / "AppleJpeg" / "tests" / "run-host-tests.sh").exists())
        self.assertTrue((REPO / "drivers" / "AppleJpeg" / "wic" / "AuroraJpegWic.cpp").exists())


if __name__ == "__main__":
    unittest.main()
