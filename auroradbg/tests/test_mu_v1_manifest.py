# SPDX-License-Identifier: MIT
"""Host tests for aurora.mu-firmware.v1 manifest acceptance in the launcher.

Current Mu (Tools/seal.py) seals only the v1 schema, and the deleted
verify-windows-profile.py cannot exist for it. These tests drive the real
launch-windows.sh --validate-only path against fixture artifact directories:
the v1 contract must fail closed on every tampered field, and the legacy
v2/v3 path must still demand the external verifier.

This file is the union of the tests from commits 3e83c0e0 and dc212ab8:
stricter checks are kept and every original test case is retained.
"""

import hashlib
import json
import os
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
LAUNCHER = ROOT / "targets" / "j414s" / "launch-windows.sh"
FIRMWARE_NAME = "MACBOOKPROEARLY2023_EFI.fd"
COMMIT = "b" * 40
TREE = "c" * 40
HID_DEFINE = "BLD_*_NTASI_GPU_ACPI_HID"


def _sha256(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


class MuV1ManifestTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        base = Path(self.temp.name)

        # Fake m1n1 runtime checkout: only the files --validate-only checks
        # (existence and grep tokens) are needed; nothing is executed.
        self.m1n1_dir = base / "m1n1"
        (self.m1n1_dir / ".venv" / "bin").mkdir(parents=True)
        (self.m1n1_dir / ".venv" / "bin" / "python").touch()
        proxy = self.m1n1_dir / "proxyclient" / "m1n1" / "proxy.py"
        proxy.parent.mkdir(parents=True)
        proxy.write_text(
            "class _DeferredTerminationSignals:\n"
            "    pass\n"
            "with _DeferredTerminationSignals():\n"
            "    pass\n",
            encoding="utf-8",
        )

        self.m1n1_artifacts = base / "m1n1-artifacts"
        self.m1n1_artifacts.mkdir()
        macho = self.m1n1_artifacts / "m1n1.macho"
        macho.write_bytes(b"macho-bytes")
        (self.m1n1_artifacts / "manifest.json").write_text(
            json.dumps({
                "source": {"commit": "d" * 40},
                "files": {"m1n1.macho": {"sha256": _sha256(macho)}},
            }),
            encoding="utf-8",
        )

        # Mu v1 artifacts in the layout Tools/seal.py / mu-build produce:
        # <anything>/<commit>/artifacts/{manifest.json,<fd>}.
        self.mu_artifacts = base / "mu" / COMMIT / "artifacts"
        self.mu_artifacts.mkdir(parents=True)
        self.firmware = self.mu_artifacts / FIRMWARE_NAME
        self.firmware.write_bytes(b"\x00" * 4096 + b"fd-tail")
        self.manifest_path = self.mu_artifacts / "manifest.json"
        self._write_manifest()

        # MU_DIR deliberately has no Tools/verify-windows-profile.py: v1 must
        # validate without the legacy profile verifier.
        self.mu_dir = base / "mu-src"
        self.mu_dir.mkdir()

    def _manifest(self, **overrides):
        manifest = {
            "schema": "aurora.mu-firmware.v1",
            "device": "j414s",
            "configuration": "j414s",
            "features_on": ["ans", "gpu", "gpu-acpi", "wireless", "xhc2"],
            "features_off": ["aop", "mca"],
            "defines": {HID_DEFINE: "24"},
            "source": {"commit": COMMIT, "tree": TREE, "clean": True},
            "build": {
                "toolchain": "sha256:" + "e" * 64,
                "images_verified": 95,
                "log": "native-build.log",
            },
            "firmware": {
                "name": FIRMWARE_NAME,
                "size": self.firmware.stat().st_size,
                "sha256": _sha256(self.firmware),
            },
        }
        for key, value in overrides.items():
            if key in ("defines", "source", "firmware"):
                manifest[key].update(value)
            else:
                manifest[key] = value
        return manifest

    def _write_manifest(self, **overrides):
        self.manifest_path.write_text(
            json.dumps(self._manifest(**overrides), indent=2, sort_keys=True) + "\n",
            encoding="utf-8",
        )

    def _run_launcher(self, *extra_args, **env_overrides):
        env = os.environ.copy()
        for key in list(env):
            if key.startswith(("AURORA_", "NTASI_", "AURORADBG_", "M1N1_", "MU_", "WINPE_")):
                env.pop(key)
        env["M1N1_DIR"] = str(self.m1n1_dir)
        env["MU_DIR"] = str(self.mu_dir)
        env.update(env_overrides)
        return subprocess.run(
            [
                "bash",
                str(LAUNCHER),
                "--validate-only",
                "--m1n1-artifacts",
                str(self.m1n1_artifacts),
                "--mu-artifacts",
                str(self.mu_artifacts),
                *extra_args,
            ],
            env=env,
            text=True,
            capture_output=True,
        )

    def test_v1_manifest_validates(self):
        result = self._run_launcher()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("M2 Pro artifact validation: PASS", result.stdout)
        self.assertIn("Selected Mu GPU ACPI HID: NTAS0024", result.stdout)

    def test_v1_manifest_validates_without_legacy_verifier(self):
        result = self._run_launcher()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("M2 Pro artifact validation: PASS", result.stdout)
        self.assertIn("Selected Mu profile: v1:j414s", result.stdout)
        self.assertIn("Selected Mu GPU ACPI HID: NTAS0024", result.stdout)
        self.assertNotIn("verify-windows-profile", result.stderr)

    def test_v1_gpu_acpi_off_maps_to_ntas0023(self):
        self._write_manifest(defines={HID_DEFINE: "23"})
        result = self._run_launcher()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("Selected Mu GPU ACPI HID: NTAS0023", result.stdout)

    def test_v1_gpu_hid_define_23_maps_to_ntas0023(self):
        self._write_manifest(defines={HID_DEFINE: "23"})
        result = self._run_launcher()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("Selected Mu GPU ACPI HID: NTAS0023", result.stdout)

    def test_v1_manifest_hash_pin_is_enforced(self):
        result = self._run_launcher("--mu-manifest-sha256", "0" * 64)
        self.assertEqual(result.returncode, 1)
        self.assertIn("unified Mu manifest hash mismatch", result.stderr)

    def test_v2_v3_manifest_still_requires_external_verifier(self):
        self._write_manifest(schema="ntasi.j414s.mu-profile.v2")
        result = self._run_launcher()
        self.assertEqual(result.returncode, 1)
        self.assertIn("Missing unified Mu profile verifier", result.stderr)

    def test_legacy_v2_v3_manifests_still_require_external_verifier(self):
        for schema in ("ntasi.j414s.mu-profile.v2", "ntasi.mu-profile.v3"):
            with self.subTest(schema=schema):
                self._write_manifest(schema=schema)
                result = self._run_launcher()
                self.assertEqual(result.returncode, 1)
                self.assertIn("Missing unified Mu profile verifier", result.stderr)

    def test_unknown_or_malformed_schema_fails_closed(self):
        self._write_manifest(schema="aurora.mu-firmware.v2")
        result = self._run_launcher()
        self.assertEqual(result.returncode, 1)
        self.assertIn("Unsupported Mu manifest schema", result.stderr)

        self.manifest_path.write_text("{not-json\n", encoding="utf-8")
        result = self._run_launcher()
        self.assertEqual(result.returncode, 1)
        self.assertIn("Unsupported Mu manifest schema", result.stderr)

    def test_v1_rejects_non_j414s_device(self):
        self._write_manifest(device="j413")
        result = self._run_launcher()
        self.assertEqual(result.returncode, 1)
        self.assertIn("Mu v1 manifest device is not a j414s build", result.stderr)

    def test_v1_accepts_j414s_profile_configurations(self):
        for cfg in ("j414s", "j414s-gpu-acpi", "j414s+aop", "j414s-ans-wireless+aop-xhc2"):
            with self.subTest(configuration=cfg):
                self._write_manifest(configuration=cfg)
                result = self._run_launcher()
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn(f"Selected Mu profile: v1:{cfg}", result.stdout)

    def test_v1_rejects_non_j414s_configuration(self):
        for bad_cfg in (
            "j873",
            "j414s_bad",
            "j414s-",
            "j414s+",
            "j414s--",
            "j414s+-",
            "j414s-gpu-",
            "j414s+UPPER",
            123,
            None,
        ):
            with self.subTest(configuration=bad_cfg):
                self._write_manifest(configuration=bad_cfg)
                result = self._run_launcher()
                self.assertEqual(result.returncode, 1)
                self.assertIn("Mu v1 manifest configuration is not a j414s build", result.stderr)

    def test_v1_rejects_non_bool_source_clean_and_warns_dirty(self):
        for bad_clean in ("true", "false", 0, 1, None):
            with self.subTest(clean=bad_clean):
                self._write_manifest(source={"clean": bad_clean})
                result = self._run_launcher()
                self.assertEqual(result.returncode, 1)
                self.assertIn("source.clean is not a boolean", result.stderr)

        manifest = self._manifest()
        manifest["source"].pop("clean")
        self.manifest_path.write_text(
            json.dumps(manifest, indent=2, sort_keys=True) + "\n",
            encoding="utf-8",
        )
        result = self._run_launcher()
        self.assertEqual(result.returncode, 1)
        self.assertIn("source.clean is not a boolean", result.stderr)

        self._write_manifest(source={"clean": False})
        result = self._run_launcher()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("warning: Mu v1 manifest was sealed from a dirty tree", result.stderr)

    def test_v1_rejects_malformed_source_commit(self):
        for bad_commit in ("b" * 39, "B" * 40, "g" * 40):
            with self.subTest(commit=bad_commit):
                self._write_manifest(source={"commit": bad_commit})
                result = self._run_launcher()
                self.assertEqual(result.returncode, 1)
                self.assertIn("no full lowercase hex source commit", result.stderr)

    def test_v1_rejects_artifact_dir_not_matching_commit(self):
        moved = self.mu_artifacts.parent.parent / ("f" * 40) / "artifacts"
        moved.mkdir(parents=True)
        for child in self.mu_artifacts.iterdir():
            child.rename(moved / child.name)
        self.mu_artifacts = moved
        result = self._run_launcher()
        self.assertEqual(result.returncode, 1)
        self.assertIn("artifact directory does not match its commit", result.stderr)

    def test_v1_rejects_wrong_firmware_name(self):
        self._write_manifest(firmware={"name": "OTHER_EFI.fd"})
        result = self._run_launcher()
        self.assertEqual(result.returncode, 1)
        self.assertIn("unexpected firmware name", result.stderr)

    def test_v1_rejects_missing_firmware(self):
        self.firmware.unlink()
        result = self._run_launcher()
        self.assertEqual(result.returncode, 1)
        self.assertIn("Mu v1 manifest omits its firmware", result.stderr)

    def test_v1_rejects_symlinked_firmware(self):
        outside = self.mu_artifacts.parent.parent / "outside.fd"
        outside.write_bytes(self.firmware.read_bytes())
        self.firmware.unlink()
        self.firmware.symlink_to(outside)
        result = self._run_launcher()
        self.assertEqual(result.returncode, 1)
        self.assertIn("Mu v1 manifest firmware must not be a symlink", result.stderr)

    def test_v1_rejects_firmware_size_mismatch_or_bad_size(self):
        self._write_manifest(firmware={"size": self.firmware.stat().st_size + 1})
        result = self._run_launcher()
        self.assertEqual(result.returncode, 1)
        self.assertIn("Mu v1 firmware size mismatch", result.stderr)

        self._write_manifest(firmware={"size": True})
        result = self._run_launcher()
        self.assertEqual(result.returncode, 1)
        self.assertIn("no valid firmware size", result.stderr)

    def test_v1_rejects_firmware_hash_mismatch(self):
        original = self.firmware.read_bytes()
        self.firmware.write_bytes(b"\x01" * len(original))
        result = self._run_launcher()
        self.assertEqual(result.returncode, 1)
        self.assertIn("Mu v1 firmware hash mismatch", result.stderr)

    def test_v1_rejects_firmware_hash_mismatch_or_bad_hash(self):
        self._write_manifest(firmware={"sha256": "not-a-sha256"})
        result = self._run_launcher()
        self.assertEqual(result.returncode, 1)
        self.assertIn("no valid firmware SHA-256", result.stderr)

        original = self.firmware.read_bytes()
        self._write_manifest()
        self.firmware.write_bytes(b"\x01" + original[1:])
        result = self._run_launcher()
        self.assertEqual(result.returncode, 1)
        self.assertIn("Mu v1 firmware hash mismatch", result.stderr)

    def test_v1_rejects_unsupported_gpu_hid_define(self):
        self._write_manifest(defines={HID_DEFINE: "99"})
        result = self._run_launcher()
        self.assertEqual(result.returncode, 1)
        self.assertIn("unsupported GPU ACPI HID define", result.stderr)

    def test_v1_rejects_missing_or_unsupported_gpu_hid_define(self):
        for bad_value in ("", "0", "25", "99", None, 24, ["24"], {"hid": "24"}):
            with self.subTest(value=bad_value):
                self._write_manifest(defines={HID_DEFINE: bad_value})
                result = self._run_launcher()
                self.assertEqual(result.returncode, 1)
                self.assertNotIn("TypeError", result.stderr)
                if bad_value in ("", None):
                    self.assertIn("missing the GPU ACPI HID define", result.stderr)
                else:
                    self.assertIn("unsupported GPU ACPI HID define", result.stderr)

    def test_v1_rejects_sealed_winpe_profile_pairing(self):
        result = self._run_launcher(
            "--winpe-profile", str(self.temp.name),
            "--winpe-manifest-sha256", "0" * 64,
        )
        self.assertEqual(result.returncode, 1)
        self.assertIn("Sealed WinPE profiles require a v2/v3 Mu manifest", result.stderr)


if __name__ == "__main__":
    unittest.main()
