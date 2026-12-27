#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Behavior tests for the NTAS0024 AppleAgxWddm deployment tool."""

import json
from pathlib import Path
import shutil
import struct
import subprocess
import unittest


ROOT = Path(__file__).resolve().parents[1]
SCRIPT = (
    ROOT
    / "integration"
    / "hardware"
    / "m2-pro"
    / "agx-wddm"
    / "manage-apple-agx-wddm-full.ps1"
)


class AppleAgxWddmFullManagerTests(unittest.TestCase):
    @unittest.skipUnless(shutil.which("pwsh"), "PowerShell Core is not installed")
    def test_asc_trace_decodes_release_and_terminal_state_exactly(self):
        fields = [
            0x54534141, 1, 112, 1, 7, 0,
            0, 2, 0x00020001, 0x00020001,
            0x10, 1, 0x00020001, 0x00100101,
            0x10, 1, 0x00020001, 0x00021101,
            0x00040044, 0x000000FF, 0x000000FF,
            0x00040044, 0x000000FF, 0x000000FF,
            0, 0x00070001, 0x00070001, 0,
        ]
        raw = struct.pack("<28I", *fields)
        self.assertEqual(len(raw), 112)
        completed = subprocess.run(
            [
                shutil.which("pwsh"),
                "-NoLogo",
                "-NoProfile",
                "-File",
                str(SCRIPT),
                "-Action",
                "DecodeAscBootTrace",
                "-TelemetryHex",
                raw.hex(),
                "-Json",
            ],
            check=True,
            capture_output=True,
            text=True,
        )
        decoded = json.loads(completed.stdout)
        self.assertEqual(decoded["Magic"], "AAST")
        self.assertEqual(decoded["Version"], 1)
        self.assertEqual(decoded["StructSize"], 112)
        self.assertEqual(
            decoded["ActiveSamples"],
            ["pre-release", "post-release", "boot-terminal"],
        )
        self.assertFalse(decoded["PreRelease"]["CpuControl"]["StartRequested"])
        self.assertTrue(decoded["PreRelease"]["CpuStatus"]["Stopped"])
        self.assertEqual(decoded["PreRelease"]["PmgrGpx"]["Minimum"], 4)
        self.assertEqual(decoded["PreRelease"]["PmgrGpx"]["Actual"], 4)
        self.assertTrue(decoded["PostRelease"]["CpuControl"]["StartRequested"])
        self.assertTrue(decoded["PostRelease"]["CpuStatus"]["Running"])
        self.assertTrue(decoded["PostRelease"]["I2aControl"]["Readable"])
        self.assertEqual(decoded["PostRelease"]["I2aControl"]["FifoCount"], 1)
        self.assertEqual(decoded["PostRelease"]["SgxPoke"], "0x00070001")
        terminal = decoded["BootTerminal"]
        self.assertTrue(terminal["CpuStatus"]["Running"])
        self.assertEqual(terminal["I2aControl"]["ReadPointer"], 1)
        self.assertEqual(terminal["I2aControl"]["WritePointer"], 1)
        self.assertTrue(terminal["I2aControl"]["Drained"])
        self.assertEqual(
            decoded["Assessment"],
            "CPU_STATUS.RUNNING is set and I2A is empty/drained at terminal",
        )

    @unittest.skipUnless(shutil.which("pwsh"), "PowerShell Core is not installed")
    def test_asc_trace_decoder_rejects_bad_size_flags_and_reserved_fields(self):
        fields = [
            0x54534141, 1, 112, 1, 7, 0,
            0, 2, 0x00020001, 0x00020001,
            0x10, 1, 0x00020001, 0x00100101,
            0x10, 1, 0x00020001, 0x00021101,
            0x00040044, 0x000000FF, 0x000000FF,
            0x00040044, 0x000000FF, 0x000000FF,
            0, 0x00070001, 0x00070001, 0,
        ]
        valid = struct.pack("<28I", *fields)
        cases = {"short": valid[:-1]}
        for name, index, replacement in (
            ("bad-magic", 0, 0),
            ("bad-version", 1, 2),
            ("not-valid", 3, 0),
            ("unknown-flags", 4, 1 << 3),
            ("missing-pre", 4, 2),
            ("terminal-without-post", 4, 5),
            ("reserved-header", 5, 1),
            ("reserved-tail", 27, 1),
        ):
            mutated = fields.copy()
            mutated[index] = replacement
            cases[name] = struct.pack("<28I", *mutated)
        no_post = fields.copy()
        no_post[4] = 1
        cases["post-fields-without-flag"] = struct.pack("<28I", *no_post)
        no_terminal = fields.copy()
        no_terminal[4] = 3
        cases["terminal-fields-without-flag"] = struct.pack("<28I", *no_terminal)

        for name, record in cases.items():
            with self.subTest(name=name):
                completed = subprocess.run(
                    [
                        shutil.which("pwsh"),
                        "-NoLogo",
                        "-NoProfile",
                        "-File",
                        str(SCRIPT),
                        "-Action",
                        "DecodeAscBootTrace",
                        "-TelemetryHex",
                        record.hex(),
                        "-Json",
                    ],
                    check=False,
                    capture_output=True,
                    text=True,
                )
                self.assertNotEqual(completed.returncode, 0)

    @unittest.skipUnless(shutil.which("pwsh"), "PowerShell Core is not installed")
    def test_live_016_firmware_trace_decodes_exactly(self):
        raw = (
            "41574654010000007000000001000000EAFFFFFFB50000C0"
            "000000000000000003000000400D03000000000000000000"
            "000000000000000000000000000000000000000000000000"
            "000000000000000000000000400D03000000000000000000"
            "01110200000000000000000000000000"
        )
        self.assertEqual(len(bytes.fromhex(raw)), 112)
        completed = subprocess.run(
            [
                shutil.which("pwsh"),
                "-NoLogo",
                "-NoProfile",
                "-File",
                str(SCRIPT),
                "-Action",
                "DecodeFirmwareBootTrace",
                "-TelemetryHex",
                raw,
                "-Json",
            ],
            check=True,
            capture_output=True,
            text=True,
        )
        decoded = json.loads(completed.stdout)
        self.assertEqual(decoded["Magic"], "AWFT")
        self.assertEqual(decoded["StructSize"], 112)
        self.assertEqual(decoded["RtkitResult"]["Signed"], -22)
        self.assertEqual(decoded["RtkitResult"]["Name"], "ERR_TIMEOUT")
        self.assertEqual(decoded["PlatformStatus"]["Hex"], "0xC00000B5")
        self.assertEqual(decoded["PlatformStatus"]["Name"], "STATUS_IO_TIMEOUT")
        self.assertEqual(decoded["ReleaseStatus"]["Name"], "STATUS_SUCCESS")
        self.assertEqual(decoded["FirmwareFlags"], "0x00000000")
        self.assertEqual(decoded["BootStep"], 3)
        self.assertEqual(decoded["BootStepName"], "WAIT_HELLO")
        self.assertEqual(decoded["PollAttempts"], 200000)
        self.assertEqual(decoded["MessagesReceived"], 0)
        self.assertEqual(decoded["MessagesSent"], 0)
        self.assertEqual(decoded["LastSyncStatus"]["Name"], "STATUS_SUCCESS")
        self.assertEqual(decoded["SyncCalls"], 200000)
        self.assertEqual(decoded["SyncFailures"], 0)
        self.assertEqual(decoded["DirectFallbackMessages"], 0)
        self.assertFalse(decoded["RuntimeBooted"])
        self.assertFalse(decoded["RuntimeCrashed"])
        control = decoded["RawI2aControl"]
        self.assertEqual(control["Hex"], "0x00021101")
        self.assertEqual(control["FifoCount"], 0)
        self.assertEqual(control["ReadPointer"], 1)
        self.assertEqual(control["WritePointer"], 1)
        self.assertTrue(control["Empty"])
        self.assertFalse(control["Consumable"])
        self.assertTrue(control["Drained"])
        self.assertEqual(
            control["ReceiveDecision"],
            "EMPTY bit set: do not read RECV0/RECV1",
        )

    @unittest.skipUnless(shutil.which("pwsh"), "PowerShell Core is not installed")
    def test_firmware_trace_decoder_rejects_bad_size_and_v1_invariants(self):
        fmt = "<IIIIiiiIIIIIIIIIQQiIIIIIII"
        fields = [
            0x54465741, 1, 112, 1,
            -22, -1073741643, 0,
            0, 3, 200000, 0, 0, 0, 0, 0, 0,
            0, 0,
            0, 200000, 0, 0, 0x21101, 0, 0, 0,
        ]
        valid = struct.pack(fmt, *fields)
        cases = {"short": valid[:-1]}
        for name, index, replacement in (
            ("bad-magic", 0, 0),
            ("not-valid", 3, 0),
            ("unknown-result", 4, -19),
            ("bad-boot-step", 8, 14),
            ("unknown-flags", 7, 1 << 13),
            ("noncanonical-booted", 23, 2),
            ("nonzero-reserved", 25, 1),
        ):
            mutated = fields.copy()
            mutated[index] = replacement
            cases[name] = struct.pack(fmt, *mutated)

        for name, record in cases.items():
            with self.subTest(name=name):
                completed = subprocess.run(
                    [
                        shutil.which("pwsh"),
                        "-NoLogo",
                        "-NoProfile",
                        "-File",
                        str(SCRIPT),
                        "-Action",
                        "DecodeFirmwareBootTrace",
                        "-TelemetryHex",
                        record.hex(),
                        "-Json",
                    ],
                    check=False,
                    capture_output=True,
                    text=True,
                )
                self.assertNotEqual(completed.returncode, 0)

    @unittest.skipUnless(shutil.which("pwsh"), "PowerShell Core is not installed")
    def test_decoder_preserves_exact_statuses_and_stage_ownership(self):
        record = struct.pack(
            "<IIIIiIIiiiII",
            0x46574741,
            1,
            48,
            2,
            -5,
            5,
            0x1F,
            -1073741643,  # 0xc00000b5
            -1073741435,  # 0xc0000185
            -1073741823,  # 0xc0000001
            9,
            0,
        )
        completed = subprocess.run(
            [
                shutil.which("pwsh"),
                "-NoLogo",
                "-NoProfile",
                "-File",
                str(SCRIPT),
                "-Action",
                "DecodeHex",
                "-TelemetryHex",
                record.hex(),
                "-Json",
            ],
            check=True,
            capture_output=True,
            text=True,
        )
        decoded = json.loads(completed.stdout)
        self.assertEqual(decoded["FailedStageName"], "asc-cpu")
        self.assertEqual(decoded["AcquiredMask"], "0x0000001F")
        self.assertEqual(decoded["BackendStatus"]["Hex"], "0xC00000B5")
        self.assertEqual(decoded["StartBackendStatus"]["Hex"], "0xC0000185")
        self.assertEqual(decoded["ReturnedStatus"]["Hex"], "0xC0000001")
        self.assertEqual(
            decoded["AcquiredStages"],
            [
                "resource-contract",
                "carveout-contract",
                "apertures",
                "interrupt-resource",
                "power-domains",
            ],
        )

    @unittest.skipUnless(shutil.which("pwsh"), "PowerShell Core is not installed")
    def test_decoder_rejects_unknown_stage(self):
        record = struct.pack(
            "<IIIIiIIiiiII",
            0x46574741, 1, 48, 2, -4, 9, 0, -1, -1, -1, 9, 0,
        )
        completed = subprocess.run(
            [
                shutil.which("pwsh"),
                "-NoLogo",
                "-NoProfile",
                "-File",
                str(SCRIPT),
                "-Action",
                "DecodeHex",
                "-TelemetryHex",
                record.hex(),
                "-Json",
            ],
            check=False,
            capture_output=True,
            text=True,
        )
        self.assertNotEqual(completed.returncode, 0)
        self.assertIn("failed stage is out of range", completed.stderr)


class AppleAgxWddmPackageTriadContractTests(unittest.TestCase):
    """Contract tests for P1-3: AuroraD3D12 triad consistency across INX, CDF,
    build-apple-agx-wddm-package.sh, and tools/one-tree/build-package.py.

    Failure modes guarded (written before editing production files):
      FM-AGX1: AppleAgxWddm.cdf omits files required by AppleAgxWddm.inx
               [SourceDisksFiles] (specifically AuroraD3D12.dll,
               AuroraD3D12_arm64.dll, AuroraD3D12_ec.dll).
      FM-AGX2: [AppleAgxWddm_Driver]/[AppleAgxWddm_UMD] CopyFiles disagree with
               [SourceDisksFiles].
      FM-AGX3: tools/one-tree/build-package.py ships an INF referencing absent
               AuroraD3D12*.dll files, omits AppleAgxWddm.cdf, or fails to gate
               on-disk completeness against both INF and CDF.
      FM-AGX4: build-apple-agx-wddm-package.sh cannot stage D3D12 UMDs when
               provided, accepts partial D3D12 triads, or fails to keep stamped
               INF and generated CDF in lockstep.
    """

    INX = ROOT / "drivers" / "AppleAgxWddm" / "AppleAgxWddm.inx"
    CDF = ROOT / "drivers" / "AppleAgxWddm" / "AppleAgxWddm.cdf"
    PKG_SCRIPT = ROOT / "tools" / "internal" / "driver" / "build-apple-agx-wddm-package.sh"
    ONE_TREE = ROOT / "tools" / "one-tree" / "build-package.py"

    @staticmethod
    def _load_one_tree_module():
        import importlib.util

        spec = importlib.util.spec_from_file_location(
            "aurora_one_tree_build_package",
            ROOT / "tools" / "one-tree" / "build-package.py",
        )
        assert spec is not None and spec.loader is not None
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        return mod

    def test_fm_agx1_fm_agx2_inx_and_cdf_triad_consistency(self):
        import re

        inx = self.INX.read_text(encoding="utf-8")
        cdf = self.CDF.read_text(encoding="utf-8")

        sd_match = re.search(
            r"^\[SourceDisksFiles\]\s*$(.*?)(?=^\[|\Z)", inx, re.M | re.S
        )
        self.assertIsNotNone(sd_match)
        source_files = [
            line.split(";", 1)[0].split("=", 1)[0].strip()
            for line in sd_match.group(1).splitlines()
            if "=" in line.split(";", 1)[0]
        ]

        # CopyFiles sections must agree 1-for-1 with [SourceDisksFiles].
        copy_files: list[str] = []
        for sec in ("AppleAgxWddm_Driver", "AppleAgxWddm_UMD"):
            m = re.search(rf"^\[{sec}\]\s*$(.*?)(?=^\[|\Z)", inx, re.M | re.S)
            self.assertIsNotNone(m, f"missing [{sec}]")
            for raw in m.group(1).splitlines():
                clean = raw.split(";", 1)[0].strip()
                if clean:
                    copy_files.append(clean.split(",", 1)[0].strip())
        self.assertEqual(set(copy_files), set(source_files))

        # Every [SourceDisksFiles] entry (including the D3D12 triad) plus
        # AppleAgxWddm.inf must be covered by AppleAgxWddm.cdf [CatalogFiles].
        for d3d12 in ("AuroraD3D12.dll", "AuroraD3D12_arm64.dll", "AuroraD3D12_ec.dll"):
            self.assertIn(d3d12, source_files)

        cf_match = re.search(
            r"^\[CatalogFiles\]\s*$(.*?)(?=^\[|\Z)", cdf, re.M | re.S
        )
        self.assertIsNotNone(cf_match)
        cdf_files = []
        for raw in cf_match.group(1).splitlines():
            clean = raw.split(";", 1)[0].strip()
            if not clean or "=" not in clean:
                continue
            lhs, rhs = clean.split("=", 1)
            self.assertTrue(lhs.startswith("<HASH>"), f"missing <HASH> prefix: {clean}")
            self.assertEqual(lhs[len("<HASH>"):].strip(), rhs.strip())
            cdf_files.append(rhs.strip())

        self.assertEqual(
            set(cdf_files),
            {"AppleAgxWddm.inf"} | set(source_files),
            "AppleAgxWddm.cdf [CatalogFiles] must match AppleAgxWddm.inx [SourceDisksFiles] + AppleAgxWddm.inf",
        )

    def test_fm_agx3_one_tree_inf_cdf_rendering_and_completeness_gate(self):
        import tempfile

        mod = self._load_one_tree_module()
        inx_text = self.INX.read_text(encoding="utf-8")
        cdf_template = self.CDF.read_text(encoding="utf-8")

        base_files = [
            "AppleAgxWddm.sys",
            "AuroraD3D11Triton.dll",
            "dxvk_d3d11.dll",
            "dxvk_dxgi.dll",
            "vulkan_asahi.dll",
            "asahi_d3dkmt_icd.json",
        ]
        d3d12_files = [
            "AuroraD3D12.dll",
            "AuroraD3D12_arm64.dll",
            "AuroraD3D12_ec.dll",
        ]

        # Case 1: With D3D12 triad staged.
        with tempfile.TemporaryDirectory() as tmp:
            pkg = Path(tmp)
            inf = mod.render_agx_inf(inx_text, "12/27/2026,0.1.991.0", include_d3d12=True)
            cdf = mod.render_agx_cdf(cdf_template, inf)
            (pkg / "AppleAgxWddm.inf").write_text(inf, encoding="ascii")
            (pkg / "AppleAgxWddm.cdf").write_text(cdf, encoding="ascii")
            for name in base_files + d3d12_files:
                (pkg / name).write_bytes(b"stub")
            checked = mod.validate_package_completeness(pkg, inf, cdf)
            self.assertEqual(set(checked), set(base_files + d3d12_files))
            for name in d3d12_files:
                self.assertIn(f"<HASH>{name}={name}", cdf)

            # Negative: removing one D3D12 member must fail closed.
            (pkg / "AuroraD3D12_ec.dll").unlink()
            with self.assertRaises(mod.Stop):
                mod.validate_package_completeness(pkg, inf, cdf)

        # Case 2: Without D3D12 triad staged (D3D11 + Vulkan package).
        with tempfile.TemporaryDirectory() as tmp:
            pkg = Path(tmp)
            inf = mod.render_agx_inf(inx_text, "12/27/2026,0.1.991.0", include_d3d12=False)
            cdf = mod.render_agx_cdf(cdf_template, inf)
            (pkg / "AppleAgxWddm.inf").write_text(inf, encoding="ascii")
            (pkg / "AppleAgxWddm.cdf").write_text(cdf, encoding="ascii")
            for name in base_files:
                (pkg / name).write_bytes(b"stub")
            for name in d3d12_files:
                self.assertNotIn(name, inf)
                self.assertNotIn(name, cdf)
            checked = mod.validate_package_completeness(pkg, inf, cdf)
            self.assertEqual(set(checked), set(base_files))

            # Negative: stale CDF containing AuroraD3D12.dll must be rejected.
            with self.assertRaises(mod.Stop):
                mod.validate_package_completeness(pkg, inf, cdf_template)

    def test_fm_agx4_package_script_supports_d3d12_staging_and_cdf_sync(self):
        script = self.PKG_SCRIPT.read_text(encoding="utf-8")
        self.assertIn("AURORA_D3D12_BUILD_DIR", script)
        for name in ("AuroraD3D12.dll", "AuroraD3D12_arm64.dll", "AuroraD3D12_ec.dll"):
            self.assertIn(name, script)
        # Must fail closed on a partial D3D12 triad.
        self.assertIn("partial AuroraD3D12 triad", script)
        # Must validate CDF [CatalogFiles] against INF [SourceDisksFiles] in completeness gate.
        self.assertIn("[CatalogFiles]", script)
        self.assertIn("AppleAgxWddm.cdf", script)


if __name__ == "__main__":
    unittest.main()
