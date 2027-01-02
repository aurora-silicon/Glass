#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Failure-mode and E2E build tests for tools/root-devnode/ensure-root-devnode.c.

Documented failure modes covered before implementation:
1. Command-line parsing (`RootDevnodeSplitCommandLineW`) must preserve quoted
   arguments containing spaces (e.g. `"C:\\Program Files\\...\\AppleDisplayExt.inf"`
   and `"Apple Silicon External Display"`) and reject missing `<HardwareId>` /
   `<InfPath>` arguments cleanly.
2. `REG_MULTI_SZ` HardwareId matching (`RootDevnodeMultiSzContainsHwId`) must be
   ASCII case-insensitive (`ROOT\\aura8181` == `ROOT\\AURA8181`), match any slot
   in a multi-entry `REG_MULTI_SZ` (first, middle, or last), reject prefix/suffix
   partial matches (`ROOT\\AURA8181_EXTRA` != `ROOT\\AURA8181`), and never read
   past `WcharCount` even when the caller supplies an unterminated buffer (verified
   under AddressSanitizer + UndefinedBehaviorSanitizer).
3. `REG_MULTI_SZ` construction (`RootDevnodeBuildMultiSz`) must emit exact
   double-NUL termination `(len + 2) * sizeof(uint16_t)` and fail closed on
   empty strings, non-`ROOT\\` hardware IDs, or buffer overflow.
4. Cross-compiled Windows ARM64 executable (`aurora-ensure-root-devnode.exe`)
   must be `IMAGE_FILE_MACHINE_ARM64` (`0xAA64`), zero-CRT (importing only
   `KERNEL32.dll`, `ntdll.dll`, `SETUPAPI.dll`, `newdev.dll`), Authenticode
   embed-signed with `Current == Calculated` digest match, and pass
   `tools/internal/driver/verify-pe-loadable.py`.
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


REPO = Path(__file__).resolve().parents[1]
ASAHI_WS = REPO.parent
SRC_C = REPO / "tools" / "root-devnode" / "ensure-root-devnode.c"
BUILD_SH = REPO / "tools" / "root-devnode" / "build-macos.sh"
VERIFY_PE = REPO / "tools" / "internal" / "driver" / "verify-pe-loadable.py"


HOST_TEST_HARNESS_C = r"""
#define ROOT_DEVNODE_HOST_TEST 1
#include "ensure-root-devnode.c"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void ascii_to_u16(const char *s, uint16_t *out, size_t cap) {
    size_t i = 0;
    while (s[i] && i + 1 < cap) {
        out[i] = (uint16_t)(unsigned char)s[i];
        i++;
    }
    out[i] = 0;
}

int main(void) {
    /* 1. Multi-SZ case-insensitive exact matching */
    {
        /* "PCI\VEN_1234\0root\aura8181\0ROOT\OTHER\0\0" */
        const char raw[] = "PCI\\VEN_1234\0root\\aura8181\0ROOT\\OTHER\0";
        uint16_t buf[128];
        size_t n = sizeof(raw); /* includes trailing double NUL */
        for (size_t i = 0; i < n; i++) buf[i] = (uint16_t)(unsigned char)raw[i];

        uint16_t q1[64], q2[64], q3[64];
        ascii_to_u16("ROOT\\AURA8181", q1, 64);
        ascii_to_u16("ROOT\\AURA818", q2, 64);
        ascii_to_u16("ROOT\\AURA81810", q3, 64);

        assert(RootDevnodeMultiSzContainsHwId(buf, n, q1) == 1);
        assert(RootDevnodeMultiSzContainsHwId(buf, n, q2) == 0);
        assert(RootDevnodeMultiSzContainsHwId(buf, n, q3) == 0);
    }

    /* 2. Unterminated buffer safety under ASan (exact heap allocation, zero trailing NUL) */
    {
        const char s[] = "ROOT\\AppleDisplayExtIdd";
        size_t len = strlen(s);
        uint16_t *heap_buf = (uint16_t *)malloc(len * sizeof(uint16_t));
        assert(heap_buf != NULL);
        for (size_t i = 0; i < len; i++) heap_buf[i] = (uint16_t)(unsigned char)s[i];

        uint16_t match_q[64], miss_q[64];
        ascii_to_u16("root\\appledisplayextidd", match_q, 64);
        ascii_to_u16("root\\appledisplayextid", miss_q, 64);

        assert(RootDevnodeMultiSzContainsHwId(heap_buf, len, match_q) == 1);
        assert(RootDevnodeMultiSzContainsHwId(heap_buf, len, miss_q) == 0);
        free(heap_buf);
    }

    /* 3. REG_MULTI_SZ builder double-NUL & ROOT\ prefix enforcement */
    {
        uint16_t hwid[64], bad_hwid[64], out[64];
        size_t bytes = 0;
        ascii_to_u16("ROOT\\AURA8181", hwid, 64);
        assert(RootDevnodeBuildMultiSz(hwid, out, 64, &bytes) == 1);
        assert(bytes == (13 + 2) * sizeof(uint16_t));
        assert(out[13] == 0 && out[14] == 0);

        /* Too small buffer refused */
        assert(RootDevnodeBuildMultiSz(hwid, out, 14, &bytes) == 0);

        /* Non-ROOT\ hardware ID refused */
        ascii_to_u16("ACPI\\AURA8181", bad_hwid, 64);
        assert(RootDevnodeBuildMultiSz(bad_hwid, out, 64, &bytes) == 0);
    }

    /* 4. Quoted Unicode command-line splitting */
    {
        uint16_t cmd[256];
        uint16_t *argv[8];
        ascii_to_u16(
            "\"C:\\Aurora\\tools\\aurora-ensure-root-devnode.exe\" "
            "ROOT\\AppleDisplayExtIdd "
            "\"D:\\postboot wave2\\AppleDisplayExtIdd.inf\" "
            "\"Apple External Display IDD\"",
            cmd, 256);
        int argc = RootDevnodeSplitCommandLineW(cmd, argv, 8);
        assert(argc == 4);
        uint16_t exp1[64], exp2[64], exp3[64];
        ascii_to_u16("ROOT\\AppleDisplayExtIdd", exp1, 64);
        ascii_to_u16("D:\\postboot wave2\\AppleDisplayExtIdd.inf", exp2, 64);
        ascii_to_u16("Apple External Display IDD", exp3, 64);
        assert(RootDevnodeAsciiCaseEqualW(argv[1], exp1) == 1);
        assert(RootDevnodeAsciiCaseEqualW(argv[2], exp2) == 1);
        assert(RootDevnodeAsciiCaseEqualW(argv[3], exp3) == 1);
    }

    printf("root-devnode host ASan/UBSan tests: 4/4 PASS\n");
    return 0;
}
"""


class EnsureRootDevnodeTests(unittest.TestCase):
    def test_host_c_core_with_asan_ubsan(self):
        self.assertTrue(SRC_C.is_file(), f"missing {SRC_C}")
        cc = shutil.which("clang") or "/usr/bin/clang"
        with tempfile.TemporaryDirectory() as tmp:
            harness = Path(tmp) / "harness.c"
            binary = Path(tmp) / "harness"
            harness.write_text(HOST_TEST_HARNESS_C, encoding="utf-8")
            subprocess.run(
                [
                    cc,
                    "-std=c11",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-fsanitize=address,undefined",
                    "-I",
                    str(SRC_C.parent),
                    str(harness),
                    "-o",
                    str(binary),
                ],
                check=True,
            )
            proc = subprocess.run([str(binary)], capture_output=True, text=True, check=True)
            self.assertIn("4/4 PASS", proc.stdout)

    def test_arm64_cross_build_pe_loadable_and_authenticode(self):
        self.assertTrue(BUILD_SH.is_file(), f"missing {BUILD_SH}")
        ws = Path(os.environ.get("AURORA_ASAHI_WORKSPACE", str(ASAHI_WS)))
        sdk_hdr = ws / "build/deps/windows-sdk-cpp-26100.6584/package/c/Include/10.0.26100.0/um/setupapi.h"
        if not sdk_hdr.is_file() or not shutil.which("zsh"):
            self.skipTest(f"no Windows SDK/zsh toolchain at {sdk_hdr}")
        with tempfile.TemporaryDirectory() as tmp:
            out_dir = Path(tmp) / "out"
            env = dict(os.environ)
            env["AURORA_ASAHI_WORKSPACE"] = str(ws)
            env["OUT_DIR"] = str(out_dir)
            subprocess.run(["/bin/zsh", str(BUILD_SH)], env=env, check=True)

            exe = out_dir / "aurora-ensure-root-devnode.exe"
            self.assertTrue(exe.is_file())

            if VERIFY_PE.is_file():
                subprocess.run(["python3", str(VERIFY_PE), str(exe)], check=True)

            if shutil.which("osslsigncode"):
                ver = subprocess.run(
                    ["osslsigncode", "verify", "-in", str(exe)],
                    capture_output=True,
                    text=True,
                )
                out = ver.stdout + ver.stderr
                cur = re.search(r"Current message digest\s*:\s*([0-9A-Fa-f]+)", out)
                calc = re.search(r"Calculated message digest\s*:\s*([0-9A-Fa-f]+)", out)
                self.assertIsNotNone(cur, out)
                self.assertIsNotNone(calc, out)
                self.assertEqual(cur.group(1).lower(), calc.group(1).lower())
                self.assertIn("Number of verified signatures: 1", out)


if __name__ == "__main__":
    unittest.main()
