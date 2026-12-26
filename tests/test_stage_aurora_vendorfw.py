#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Contract verification for tools/stage-aurora-vendorfw.ps1 and driver firmware paths."""
from __future__ import annotations

import hashlib
import io
import re
import tarfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
SCRIPT = REPO / "tools" / "stage-aurora-vendorfw.ps1"
ISP_DRIVER = REPO / "drivers" / "AppleIsp" / "AppleIspT8142.c"
AOP_DRIVER = REPO / "drivers" / "AppleAopSensors" / "AppleAopSensors.c"
CENTAURI_DRIVER = REPO / "drivers" / "AppleCentauriBus" / "AppleCentauriBus.c"


def build_ustar_and_manifest(
    files: list[tuple[str, bytes, str | None]],
) -> tuple[bytes, bytes]:
    """Build deterministic USTAR + manifest.txt matching aurora-installer FirmwarePackageBuilder."""
    buf = io.BytesIO()
    first: dict[str, str] = {}
    manifest_lines: list[str] = []
    with tarfile.open(fileobj=buf, mode="w", format=tarfile.USTAR_FORMAT) as tf:
        for name, data, source in files:
            digest = hashlib.sha256(data).hexdigest()
            target = first.get(digest)
            if target is not None and len(target.encode("utf-8")) > 100:
                target = None
            suffix = f" SOURCE {source}" if source else ""
            ti = tarfile.TarInfo(name=name)
            ti.mode = 0o644
            ti.uid = 0
            ti.gid = 0
            ti.mtime = 0
            if target is not None:
                ti.type = tarfile.LNKTYPE
                ti.linkname = target
                ti.size = 0
                tf.addfile(ti)
                manifest_lines.append(f"LINK {name} {target}{suffix}\n")
            else:
                ti.type = tarfile.REGTYPE
                ti.size = len(data)
                tf.addfile(ti, io.BytesIO(data))
                manifest_lines.append(f"FILE {name} SHA256 {digest}{suffix}\n")
                first[digest] = name
    return buf.getvalue(), "".join(manifest_lines).encode("utf-8")


class StageAuroraVendorFwContractTests(unittest.TestCase):
    def test_script_exists_is_mit_and_avoids_external_tar_extraction(self) -> None:
        text = SCRIPT.read_text(encoding="utf-8")
        self.assertTrue(text.startswith("# SPDX-License-Identifier: MIT"))
        # Must parse USTAR directly in PowerShell rather than invoking external tar.exe.
        self.assertNotIn("tar.exe", text.lower())
        self.assertIn("Read-UstarArchive", text)
        self.assertIn("Read-ManifestEntries", text)
        self.assertIn("Test-WindowsSafeRelativePath", text)
        # Must reject symlinks (typeflag '2' / 0x32) by admitting only regular ('0'/0) and hardlink ('1').
        self.assertIn("$typeflag -eq 0 -or $typeflag -eq 0x30", text)
        self.assertIn("$typeflag -eq 0x31", text)
        # Must always unmount temporary ESP letter in finally block.
        self.assertIn("mountvol.exe", text)
        self.assertIn("finally {", text)
        # Balanced curly braces sanity check.
        self.assertEqual(text.count("{"), text.count("}"))

    def test_script_supports_both_manifest_formats_and_ntfs_safety_checks(self) -> None:
        text = SCRIPT.read_text(encoding="utf-8")
        self.assertIn("SOURCE", text)
        self.assertIn("SHA256", text)
        self.assertIn("OrdinalIgnoreCase", text)
        for reserved in ("CON", "PRN", "AUX", "NUL", "COM1", "LPT1"):
            self.assertIn(f"'{reserved}'", text)
        # Verify synthetic bundle matching FirmwarePackageBuilder output parses cleanly.
        tar_bytes, manifest_bytes = build_ustar_and_manifest([
            ("apple/aop-als-cal.bin", b"synthetic-als", "machine:calibration"),
            ("apple/centauri/j813-ftab.bin", b"synthetic-n1-ftab", "stub:preboot"),
            ("apple/isp_2224_01XX.dat", b"\x22\x24\x01\x06" + b"\x00" * 60, "stub:recovery"),
            ("brcm/brcmfmac4388c2-pcie.apple,jura.bin", b"synthetic-wifi", "ipsw:26B123"),
            ("brcm/brcmfmac4388c2-pcie.apple,jura-X0.bin", b"synthetic-wifi", "ipsw:26B123"),
        ])
        self.assertEqual(len(tar_bytes) % 512, 0)
        lines = manifest_bytes.decode("utf-8").splitlines()
        self.assertEqual(len(lines), 5)
        self.assertTrue(
            re.fullmatch(
                r"FILE apple/isp_2224_01XX\.dat SHA256 [0-9a-f]{64} SOURCE stub:recovery",
                lines[2],
            )
        )
        self.assertEqual(
            lines[4],
            "LINK brcm/brcmfmac4388c2-pcie.apple,jura-X0.bin "
            "brcm/brcmfmac4388c2-pcie.apple,jura.bin SOURCE ipsw:26B123",
        )

    def test_drivers_prefer_canonical_aurora_firmware_paths(self) -> None:
        isp = ISP_DRIVER.read_text(encoding="utf-8")
        aop = AOP_DRIVER.read_text(encoding="utf-8")
        centauri = CENTAURI_DRIVER.read_text(encoding="utf-8")

        self.assertIn(
            r"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\isp_2224_01XX.dat",
            isp,
        )
        self.assertIn("ntasi_isp_setfile_is_imx958", isp)
        self.assertIn("ntasi_isp_setfile_fixup_h17", isp)

        self.assertIn(
            r"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\aop-als-cal.bin",
            aop,
        )
        self.assertIn(
            r"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\centauri\\j813-ftab.bin",
            centauri,
        )
        # Centauri must still enforce FirmwareSha256 authentication.
        self.assertIn('L"FirmwareSha256"', centauri)
        self.assertIn("Authenticate(b,b->Firmware,b->FirmwareLength)", centauri)
        # No hardcoded J804 legacy firmware/calibration fallbacks.
        self.assertNotIn("j804-aop-als-cal.bin", aop)
        self.assertNotIn("j804-ftab", centauri)

    def test_script_uses_wildcard_als_calibration_detection(self) -> None:
        text = SCRIPT.read_text(encoding="utf-8")
        self.assertIn("apple/*-aop-als-cal.bin", text)
        self.assertNotIn("apple/j804-aop-als-cal.bin", text)


if __name__ == "__main__":
    unittest.main()
