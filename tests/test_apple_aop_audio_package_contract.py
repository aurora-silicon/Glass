#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Fail-closed tests for the AppleAopAudio driver package pipeline.

WHY THIS FILE EXISTS
--------------------
On 2026-08-06 `build-apple-aop-audio-package.sh` staged the catalog INPUTS and
stopped. It never ran MakeCat, so `build/apple-aop-audio-stage/package/` shipped
a .sys, .inf and .cdf and NO .cat -- and it exited 0 while doing it. A package
that Windows cannot install looked exactly like a successful build, and the gap
was only found when someone tried to install it.

Two separate things were missing and each is asserted here independently:

  1. the host script never invoked the WinPE catalog step at all;
  2. the WinPE .cmd ran MakeCat but never SignTool, so even once the step ran it
     would have produced an UNSIGNED catalog, which Windows also rejects.

These are static assertions on purpose. Building the real package needs QEMU, a
WinPE image and the WDK, none of which belong in a unit test -- but every one of
the failures above is visible in the scripts themselves.
"""

from __future__ import annotations

import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DRIVER = ROOT / "tools" / "internal" / "driver"
PACKAGE = DRIVER / "build-apple-aop-audio-package.sh"
QEMU = DRIVER / "make-apple-aop-audio-catalog-qemu.sh"
VERIFY = DRIVER / "verify-apple-aop-audio-package.sh"
CATALOG_CMD = (
    ROOT / "integration" / "hardware" / "m2-pro" / "aop-audio"
    / "make-apple-aop-audio-catalog.cmd"
)
WINPESHL = (
    ROOT / "integration" / "hardware" / "m2-pro" / "aop-audio"
    / "catalog-winpeshl.ini"
)
INX = ROOT / "drivers" / "AppleAopAudio" / "AppleAopAudio.inx"
BUILD_MACOS = ROOT / "drivers" / "AppleAopAudio" / "build-macos.sh"


class CatalogStepExists(unittest.TestCase):
    def test_every_pipeline_script_is_present(self):
        for path in (PACKAGE, QEMU, VERIFY, CATALOG_CMD):
            with self.subTest(path=path.name):
                self.assertTrue(path.is_file(), f"{path} is missing")

    def test_package_script_runs_the_winpe_catalog_step(self):
        """THE ORIGINAL BUG. The host script must actually invoke the VM."""
        text = PACKAGE.read_text(encoding="utf-8")
        self.assertIn(
            "make-apple-aop-audio-catalog-qemu.sh", text,
            "the package script never runs the catalog step, so it stages "
            "inputs and ships no .cat -- while exiting 0",
        )

    def test_package_script_copies_the_catalog_back_out(self):
        text = PACKAGE.read_text(encoding="utf-8")
        self.assertRegex(
            text,
            r'cp -f "\$stage/package/AppleAopAudio\.cat"',
            "the catalog is generated but never copied back to the build dir",
        )

    def test_package_script_stages_the_signing_material(self):
        # Without these three the WinPE .cmd exits 26/27/28 and no catalog is
        # signed. Staging them is what makes the signed path possible at all.
        text = PACKAGE.read_text(encoding="utf-8")
        self.assertIn('mkdir -p "$stage/package" "$stage/makecat" "$stage/signing"', text)
        self.assertIn('cp -f "$signtool" "$stage/signing/"', text)
        self.assertIn("OEM_Test_Cert_2017.pfx", text)


class CatalogIsSigned(unittest.TestCase):
    def test_winpe_cmd_signs_the_catalog(self):
        """MakeCat alone yields an UNSIGNED .cat, which Windows rejects."""
        text = CATALOG_CMD.read_text(encoding="utf-8")
        self.assertIn("makecat.exe", text)
        self.assertIn(
            "signtool.exe", text,
            "the catalog is never signed; Windows will not accept it",
        )
        signing = [line for line in text.splitlines() if "signtool.exe" in line
                   and "if not exist" not in line]
        self.assertTrue(signing, "signtool is checked for but never invoked")
        line = signing[0]
        self.assertIn("/fd SHA256", line)
        self.assertIn("AppleAopAudio.cat", line)

    def test_winpe_cmd_guards_its_signing_inputs(self):
        text = CATALOG_CMD.read_text(encoding="utf-8")
        for needed in ("signing\\signtool.exe", "OEM_Test_Cert_2017.pfx",
                       "OEM_Intermediate_Cert_2017.cer"):
            with self.subTest(needed=needed):
                self.assertIn(needed, text)

    def test_launcher_filename_matches_winpeshl(self):
        """A mismatch here boots WinPE to a prompt and hangs until timeout.

        winpeshl.ini names the .cmd by absolute path in System32; the QEMU
        script is what puts it there. If the two disagree the VM starts, runs
        nothing, and the only symptom is a timeout with an empty serial log.
        """
        launcher = re.search(r"(ntasi-[a-z0-9-]+\.cmd)",
                             WINPESHL.read_text(encoding="utf-8"))
        self.assertIsNotNone(launcher, "winpeshl.ini names no .cmd")
        self.assertIn(
            launcher.group(1), QEMU.read_text(encoding="utf-8"),
            "the QEMU script installs the launcher under a different name "
            "than winpeshl.ini executes",
        )


class DriverVerIsGenerated(unittest.TestCase):
    """`pnputil`/`dism` will NOT replace a store package whose DriverVer is
    unchanged. MEASURED on AppleBcmWifi 2026-07-31: two deploys with a static
    DriverVer left Windows serving the OLD package through an uninstall and
    rescan, so the machine was tested against a binary nobody believed was
    running. Every symptom that produces is misattributed to the new code.
    """

    def test_inx_carries_a_placeholder_not_a_literal(self):
        line = next(text for text in INX.read_text(encoding="utf-8").splitlines()
                    if text.startswith("DriverVer"))
        self.assertEqual(
            line.strip(), "DriverVer = $DRIVERVER$",
            "a literal DriverVer in the .inx cannot increment per build",
        )

    def test_build_substitutes_a_monotonic_value(self):
        text = BUILD_MACOS.read_text(encoding="utf-8")
        self.assertIn("driver_ver=", text)
        self.assertIn("DRIVERVER", text)
        # A trailing \$ is an end-of-line ANCHOR in sed BRE, so the naive form
        # silently substitutes nothing and the INF ships the placeholder.
        self.assertNotIn(
            r"s|\$DRIVERVER\$|", text,
            "sed BRE treats the trailing \\$ as an anchor; use [$]DRIVERVER[$]",
        )
        self.assertIn("[\\$]DRIVERVER[\\$]", text)
        # And the build must refuse to emit an INF that still has the token.
        self.assertIn("DriverVer substitution failed", text)

    def test_verify_script_refuses_a_placeholder_inf(self):
        text = VERIFY.read_text(encoding="utf-8")
        self.assertIn("still contains the DriverVer placeholder", text)


class ProbeOnlyIsShipped(unittest.TestCase):
    """The first hardware boot must write nothing.

    m1n1 measured CPU_CONTROL = 0x00000000 on 2026-08-05, so the AOP core is
    NOT running and BootPolicy 0 (AUTO) would take the COLD path -- patching
    bootargs and setting CPU_RUN on a driver that has never executed. 3 is
    PROBE_ONLY, which reads and stops.
    """

    def test_inx_ships_probe_only(self):
        line = next(text for text in INX.read_text(encoding="utf-8").splitlines()
                    if text.startswith("HKR,, BootPolicy"))
        self.assertRegex(line, r",\s*3\s*$",
                         "the package does not ship BootPolicy = 3 (PROBE_ONLY)")

    def test_verify_script_enforces_the_shipped_policy(self):
        text = VERIFY.read_text(encoding="utf-8")
        self.assertIn("AOP_EXPECT_BOOT_POLICY", text)
        self.assertIn("does not ship BootPolicy", text)


class SpeakerProtectionIsUnified(unittest.TestCase):
    """Speakers must ship muted by default with speakerguardd v2 required across
    every AppleAopAudio INF install section (never bypassing on T8152/J804)."""

    def test_all_service_addreg_sections_ship_muted_with_speakerguard_required(self):
        text = INX.read_text(encoding="utf-8")
        sections = {}
        current = None
        for raw in text.splitlines():
            line = raw.split(";", 1)[0].strip()
            if not line:
                continue
            if line.startswith("[") and line.endswith("]"):
                current = line[1:-1]
                sections.setdefault(current, [])
            elif current is not None:
                sections[current].append(line)

        for section in ("AppleAopAudio_Service_AddReg", "AppleAopAudio_J813_Service_AddReg"):
            with self.subTest(section=section):
                entries = sections.get(section, [])
                self.assertIn(
                    "HKR, Parameters, SpeakerAudible, %REG_DWORD_NOCLOBBER%, 0",
                    entries,
                )
                self.assertIn(
                    "HKR, Parameters, SpeakerguardRequired, %REG_DWORD%, 1",
                    entries,
                )


if __name__ == "__main__":
    unittest.main()
