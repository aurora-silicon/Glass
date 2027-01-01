# SPDX-License-Identifier: MIT
import hashlib
import json
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

from auroradbg.boot import BootManager
from auroradbg.config import Config
from auroradbg.mu import (
    HID_DEFINE,
    MANIFEST_SCHEMA,
    PROFILE_SPECS,
    MuBuilder,
    _find_tool,
    profile_spec,
)
from auroradbg.service import AuroraService
from auroradbg.source_state import SourceState


ROOT = Path(__file__).resolve().parents[2]
TARGET_JSON = ROOT / "targets" / "j414s" / "target.json"
FIRMWARE_NAME = "MACBOOKPROEARLY2023_EFI.fd"

ALL_FEATURES = (
    "ans", "ans-acpi", "ans-block-io", "ans-dxe", "ans-preserve", "aop",
    "aura-windows", "battery", "csm", "display-interrupts", "g17-gpu",
    "gpu", "gpu-acpi", "isp", "j813-audio", "j813-display-device",
    "j813-gpu-local-pool", "j813-unified-display", "mca", "n1-bus",
    "wireless", "xhc2",
)
DEFAULT_ON = frozenset({
    "ans", "ans-acpi", "ans-block-io", "ans-dxe", "ans-preserve",
    "battery", "gpu", "gpu-acpi", "wireless", "xhc2",
})


def _defines_for(on):
    bool_value = lambda key: "TRUE" if key in on else "FALSE"  # noqa: E731
    flag_value = lambda key: "1" if key in on else "0"  # noqa: E731
    return {
        "BLD_*_NTASI_ENABLE_ANS": bool_value("ans"),
        "BLD_*_NTASI_ANS_PUBLISH_ACPI": bool_value("ans-acpi"),
        "BLD_*_NTASI_ANS_DXE_BRINGUP": bool_value("ans-dxe"),
        "BLD_*_NTASI_ANS_PUBLISH_BLOCK_IO": bool_value("ans-block-io"),
        "BLD_*_NTASI_ANS_PRESERVE_FOR_OS": bool_value("ans-preserve"),
        "BLD_*_NTASI_GPU_RESOURCE_PROFILE": flag_value("gpu"),
        "BLD_*_NTASI_ENABLE_GPU_ACPI_PUBLICATION": flag_value("gpu-acpi"),
        "BLD_*_NTASI_ENABLE_WIRELESS_DART_HANDOFF": flag_value("wireless"),
        "BLD_*_NTASI_ENABLE_XHC2": flag_value("xhc2"),
        "BLD_*_NTASI_ENABLE_DISPLAY_INTERRUPTS": flag_value("display-interrupts"),
        "BLD_*_NTASI_ENABLE_AOP_PUBLICATION": flag_value("aop"),
        HID_DEFINE: "24" if "gpu-acpi" in on else "23",
        "BLD_*_NTASI_USB3_PIPE_SWITCH_PORT_MASK": "0x4" if "xhc2" in on else "0x2",
        "BLD_*_NTASI_USB4_ROUTED_PIPE_SWITCH_PORT_MASK": "0x0",
    }


class MuTests(unittest.TestCase):
    def _temp_config(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        workspace = Path(temp.name)
        target_dir = workspace / "AuroraSilicon" / "targets" / "j414s"
        target_dir.mkdir(parents=True)
        (target_dir / "target.json").write_text(
            TARGET_JSON.read_text(encoding="utf-8"), encoding="utf-8"
        )
        (workspace / "mu").mkdir()
        return Config.defaults(target="j414s", workspace=workspace), workspace

    def _write_v1_artifact(
        self,
        *,
        commit="a" * 40,
        configuration="j414s",
        on=None,
        overrides=None,
        firmware_name=FIRMWARE_NAME,
        firmware_bytes=b"firmware-bytes",
    ):
        config, workspace = self._temp_config()
        root = config.drivers / "build" / "mu"
        artifacts = root / configuration / commit / "artifacts"
        artifacts.mkdir(parents=True)
        firmware = artifacts / firmware_name
        firmware.write_bytes(firmware_bytes)
        features_on = set(DEFAULT_ON if on is None else on)
        manifest = {
            "schema": MANIFEST_SCHEMA,
            "device": "j414s",
            "configuration": configuration,
            "features_on": sorted(features_on),
            "features_off": sorted(set(ALL_FEATURES) - features_on),
            "defines": _defines_for(features_on),
            "source": {"commit": commit, "tree": "c" * 40, "clean": True},
            "build": {
                "toolchain": "sha256:" + "d" * 64,
                "images_verified": 95,
                "log": "native-build.log",
            },
            "firmware": {
                "name": firmware_name,
                "size": len(firmware_bytes),
                "sha256": hashlib.sha256(firmware_bytes).hexdigest(),
            },
        }
        for key, value in (overrides or {}).items():
            if isinstance(value, dict) and isinstance(manifest.get(key), dict):
                manifest[key].update(value)
            else:
                manifest[key] = value
        (artifacts / "manifest.json").write_text(
            json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8"
        )
        return MuBuilder(config), config, workspace, artifacts, firmware, manifest

    def test_ensure_reuses_valid_clean_artifact(self):
        builder = MuBuilder(Config.defaults())
        artifact = {
            "ready": True,
            "profile": "ans-gpu-wireless",
            "commit": "a" * 40,
            "source_clean": True,
        }
        with patch("auroradbg.mu.git_source_state", return_value=SourceState(
            "fingerprint", True, 0
        )), patch.object(builder, "artifact", return_value=artifact), patch.object(
            builder, "build"
        ) as build:
            result = builder.ensure("ans-gpu-wireless")
        self.assertTrue(result["reused"])
        build.assert_not_called()

    def test_tool_discovery_falls_back_to_homebrew_outside_path(self):
        with tempfile.TemporaryDirectory() as directory:
            expected = Path(directory) / "nasm"
            expected.touch()
            with patch("auroradbg.mu.shutil.which", return_value=None), patch(
                "auroradbg.mu.COMMON_TOOL_DIRS", (Path(directory),)
            ):
                self.assertEqual(_find_tool("nasm"), expected)

    def test_profiles_come_from_v1_presets(self):
        config, _ = self._temp_config()
        self.assertFalse(
            (config.mu / "Tools" / "mu_profile_manifest.py").exists()
        )
        builder = MuBuilder(config)
        profiles = builder.profiles()
        self.assertEqual(set(profiles), set(PROFILE_SPECS))
        self.assertIn("ans-gpu-wireless", profiles)
        self.assertIn("internal-storage", profiles)
        self.assertNotIn("ans-live", profiles)
        self.assertNotIn("internal-storage-usb4", profiles)
        self.assertNotIn("ans-gpu-wireless-usb3-dual", profiles)
        self.assertEqual(builder.configuration("internal-storage"), "j414s")
        self.assertEqual(
            builder.configuration("internal-storage-gpu-noacpi"),
            "j414s-gpu-acpi",
        )
        self.assertEqual(
            builder.configuration("internal-storage-aop-mic"),
            "j414s+aop",
        )

    def test_internal_storage_profile_is_explicitly_safe(self):
        builder = MuBuilder(Config.defaults())
        self.assertEqual(
            builder.require_safe_profile("internal-storage"),
            "internal-storage",
        )
        spec = profile_spec("internal-storage")
        self.assertEqual(spec.gpu_acpi_hid, "NTAS0024")
        membership = spec.feature_membership()
        self.assertTrue(membership["gpu-acpi"])
        for feature in ("ans", "ans-acpi", "ans-dxe", "ans-block-io", "ans-preserve"):
            self.assertTrue(membership[feature], feature)

    def test_launcher_accepts_only_the_two_sealed_gpu_hids(self):
        launcher = (
            Path(__file__).resolve().parents[2]
            / "targets" / "j414s" / "launch-windows.sh"
        ).read_text(encoding="utf-8")
        self.assertIn('gpu_hid not in ("NTAS0023", "NTAS0024")', launcher)
        self.assertIn("unified Mu GPU ACPI HID/build-define mismatch", launcher)
        self.assertIn("Selected Mu GPU ACPI HID", launcher)

    def test_ntas0024_launcher_mandates_backing_pool(self):
        launcher = (
            Path(__file__).resolve().parents[2]
            / "targets" / "j414s" / "launch-windows.sh"
        ).read_text(encoding="utf-8")
        gate = launcher.index('if [[ "$MU_GPU_ACPI_HID" == "NTAS0024" ]]')
        enable = launcher.index("export AURORADBG_GPU_BACKING_POOL=1", gate)
        disable = launcher.index("unset AURORADBG_GPU_BACKING_POOL", enable)
        launch = launcher.index('proxyclient/tools/run_guest.py', disable)
        self.assertLess(gate, enable)
        self.assertLess(enable, disable)
        self.assertLess(disable, launch)

    def test_gpu_noacpi_profile_keeps_gpu_reservation_but_hides_devnode(self):
        builder = MuBuilder(Config.defaults())
        self.assertEqual(builder.require_safe_profile("gpu-noacpi"), "gpu-noacpi")
        spec = profile_spec("gpu-noacpi")
        self.assertTrue(spec.gpu)
        self.assertFalse(spec.gpu_acpi)

    def test_internal_storage_gpu_noacpi_is_the_quarantined_internal_profile(self):
        builder = MuBuilder(Config.defaults())
        profile = "internal-storage-gpu-noacpi"
        self.assertEqual(builder.require_safe_profile(profile), profile)
        spec = profile_spec(profile)
        self.assertTrue(spec.gpu)
        self.assertFalse(spec.gpu_acpi)
        membership = spec.feature_membership()
        for key in ("ans", "ans-acpi", "ans-dxe", "ans-block-io", "ans-preserve", "wireless"):
            self.assertTrue(membership[key], key)

    def test_safe_feature_combinations_never_disable_gpu(self):
        builder = MuBuilder(Config.defaults())
        expected = {
            (True, True, True): "internal-storage",
            (True, False, True): "ans-gpu",
            (False, True, True): "gpu-wireless",
            (False, False, True): "gpu",
            (True, True, False): "ans-gpu-wireless-no-xhc2",
            (True, False, False): "ans-gpu-no-xhc2",
            (False, True, False): "gpu-wireless-no-xhc2",
            (False, False, False): "gpu-no-xhc2",
        }
        for features, profile in expected.items():
            self.assertEqual(
                builder.resolve_profile(ans=features[0], wireless=features[1], xhc2=features[2]), profile
            )

    def test_visible_xhc2_plus_left_usb3_fails_closed_for_v1(self):
        builder = MuBuilder(Config.defaults())
        with self.assertRaisesRegex(ValueError, "dual-port 0x6"):
            builder.resolve_profile(xhc2=True, usb3_left=True)

    def test_left_usb4_never_selects_a_left_direct_usb3_profile(self):
        """A USB4 tunnel and direct USB3 are different transports on the same
        PHY (mux 0x11 vs 0x08). Under Mu v1 xhc2 alone picks the mask; a
        USB4-left run gets the plain preset and the boot contract separately
        refuses a routed commit v1 cannot express."""
        builder = MuBuilder(Config.defaults())

        self.assertEqual(
            builder.resolve_profile(usb4_left=True), "internal-storage"
        )
        self.assertEqual(
            builder.resolve_profile(usb4_left=True, xhc2=False),
            "ans-gpu-wireless-no-xhc2",
        )

    def test_left_usb4_and_left_usb3_are_rejected_together(self):
        with self.assertRaisesRegex(ValueError, "different PIPE mux values"):
            MuBuilder(Config.defaults()).resolve_profile(
                usb3_left=True, usb4_left=True
            )

    def test_gpu_off_profile_is_rejected(self):
        with self.assertRaisesRegex(ValueError, "GPU is mandatory"):
            MuBuilder(Config.defaults()).require_safe_profile("ans-wireless")

    def test_unsupported_v1_profiles_are_rejected(self):
        builder = MuBuilder(Config.defaults())
        with self.assertRaisesRegex(ValueError, "cannot express"):
            builder.require_safe_profile("ans-gpu-wireless-usb3-dual")
        with self.assertRaisesRegex(ValueError, "routed-USB4"):
            builder.require_safe_profile("internal-storage-usb4")
        with self.assertRaisesRegex(ValueError, "unknown Mu profile.*GPU is mandatory"):
            builder.require_safe_profile("not-a-profile")

    def test_build_always_uses_v1_mu_build_frontend(self):
        builder = MuBuilder(Config.defaults())
        process = Mock(stdout=["Building firmware\n"])
        process.wait.return_value = 0
        progress = Mock()
        with patch.object(builder, "doctor", return_value={
            "ready": True, "missing_tools": [], "uninitialized_submodules": []
        }), patch("auroradbg.mu.subprocess.Popen", return_value=process) as popen:
            result = builder.build(progress=progress)
        self.assertEqual(result["profile"], "internal-storage")
        self.assertEqual(result["configuration"], "j414s")
        self.assertNotIn("backend", result)
        command = popen.call_args.args[0]
        self.assertTrue(str(command[0]).endswith("Tools/mu-build"))
        self.assertEqual(command[1:], ["j414s"])
        progress.assert_called_once_with("Building firmware")

    def test_build_passes_v1_feature_flags_for_named_profile(self):
        builder = MuBuilder(Config.defaults())
        process = Mock(stdout=["Building firmware\n"])
        process.wait.return_value = 0
        with patch.object(builder, "doctor", return_value={
            "ready": True, "missing_tools": [], "uninitialized_submodules": []
        }), patch("auroradbg.mu.subprocess.Popen", return_value=process) as popen:
            result = builder.build("internal-storage-gpu-noacpi")
        command = popen.call_args.args[0]
        self.assertTrue(str(command[0]).endswith("Tools/mu-build"))
        self.assertEqual(command[1:], ["j414s", "--without", "gpu-acpi"])
        self.assertEqual(result["configuration"], "j414s-gpu-acpi")

    def test_build_passes_with_flags_for_explicit_feature_profile(self):
        builder = MuBuilder(Config.defaults())
        process = Mock(stdout=["Building firmware\n"])
        process.wait.return_value = 0
        with patch.object(builder, "doctor", return_value={
            "ready": True, "missing_tools": [], "uninitialized_submodules": []
        }), patch("auroradbg.mu.subprocess.Popen", return_value=process) as popen:
            result = builder.build("internal-storage-aop-mic")
        command = popen.call_args.args[0]
        self.assertEqual(command[1:], ["j414s", "--with", "aop"])
        self.assertEqual(result["configuration"], "j414s+aop")

    def test_v1_artifact_accepts_valid_manifest(self):
        builder, _, _, artifacts, firmware, manifest = self._write_v1_artifact()
        with patch.object(builder, "_commit", return_value="a" * 40):
            result = builder.artifact("internal-storage")
        self.assertTrue(result["ready"])
        self.assertEqual(result["profile"], "internal-storage")
        self.assertEqual(result["configuration"], "j414s")
        self.assertEqual(result["path"], str(artifacts))
        self.assertEqual(result["manifest"], str(artifacts / "manifest.json"))
        self.assertEqual(result["firmware"], str(firmware))
        self.assertEqual(result["sha256"], manifest["firmware"]["sha256"])
        self.assertTrue(result["source_clean"])
        self.assertEqual(result["gpu_acpi_hid"], "NTAS0024")

    def test_v1_artifact_accepts_gpu_noacpi_profile_with_ntas0023(self):
        on = DEFAULT_ON - {"gpu-acpi"}
        builder, _, _, artifacts, _, _ = self._write_v1_artifact(
            configuration="j414s-gpu-acpi", on=on
        )
        with patch.object(builder, "_commit", return_value="a" * 40):
            result = builder.artifact("internal-storage-gpu-noacpi")
        self.assertTrue(result["ready"])
        self.assertEqual(result["configuration"], "j414s-gpu-acpi")
        self.assertEqual(result["path"], str(artifacts))
        self.assertEqual(result["gpu_acpi_hid"], "NTAS0023")

    def test_v1_artifact_rejects_bad_contracts(self):
        cases = {
            "schema v2": {"overrides": {"schema": "ntasi.mu-profile.v3"}},
            "wrong device": {"overrides": {"device": "j413"}},
            "wrong configuration": {"overrides": {"configuration": "j414s-gpu-acpi"}},
            "short source commit": {"overrides": {"source": {"commit": "a" * 39}}},
            "wrong source commit": {"overrides": {"source": {"commit": "b" * 40}}},
            "source clean wrong type": {"overrides": {"source": {"clean": "yes"}}},
            "wrong firmware name": {"overrides": {"firmware": {"name": "OTHER.fd"}}},
            "wrong firmware size": {"overrides": {"firmware": {"size": 1}}},
            "wrong firmware hash": {"overrides": {"firmware": {"sha256": "0" * 64}}},
            "missing GPU ACPI feature": {
                "on": DEFAULT_ON - {"gpu-acpi"},
                "overrides": {"defines": {HID_DEFINE: "23"}},
            },
            "wrong GPU HID define": {"overrides": {"defines": {HID_DEFINE: "23"}}},
            "wrong USB3 mask define": {
                "overrides": {
                    "defines": {"BLD_*_NTASI_USB3_PIPE_SWITCH_PORT_MASK": "0x2"}
                }
            },
            "missing ANS storage feature": {
                "on": DEFAULT_ON - {"ans-preserve"},
            },
            "missing mandatory GPU": {
                "on": DEFAULT_ON - {"gpu"},
                "overrides": {"defines": {"BLD_*_NTASI_GPU_RESOURCE_PROFILE": "0"}},
            },
            "overlapping features": {
                "overrides": {"features_off": sorted(ALL_FEATURES)},
            },
        }
        for name, case in cases.items():
            with self.subTest(case=name):
                builder, _, _, _, _, _ = self._write_v1_artifact(
                    on=case.get("on"), overrides=case.get("overrides")
                )
                with patch.object(builder, "_commit", return_value="a" * 40):
                    result = builder.artifact("internal-storage")
                self.assertFalse(result["ready"], name)

    def test_v1_artifact_rejects_missing_expected_define(self):
        builder, _, _, artifacts, _, manifest = self._write_v1_artifact()
        del manifest["defines"]["BLD_*_NTASI_ENABLE_WIRELESS_DART_HANDOFF"]
        with self.assertRaisesRegex(
            ValueError, "lacks define BLD_\\*_NTASI_ENABLE_WIRELESS_DART_HANDOFF"
        ):
            builder._validate_v1_manifest(
                manifest,
                profile="internal-storage",
                spec=profile_spec("internal-storage"),
                commit="a" * 40,
                manifest_path=artifacts / "manifest.json",
            )

    def test_v1_artifact_rejects_corrupt_firmware_bytes(self):
        builder, _, _, _, firmware, _ = self._write_v1_artifact()
        firmware.write_bytes(b"tampered-bytes")
        with patch.object(builder, "_commit", return_value="a" * 40):
            result = builder.artifact("internal-storage")
        self.assertFalse(result["ready"])

    def test_v1_artifact_missing_manifest_is_not_ready(self):
        builder, _, _, _, _, _ = self._write_v1_artifact()
        with patch.object(builder, "_commit", return_value="b" * 40):
            result = builder.artifact("internal-storage")
        self.assertFalse(result["ready"])
        self.assertEqual(
            result["path"],
            str(builder.output_root / "j414s" / ("b" * 40) / "artifacts"),
        )
        self.assertIsNone(result["sha256"])

    def test_artifact_rejects_unsupported_profile_even_if_default_fd_validates(self):
        builder, _, _, _, _, _ = self._write_v1_artifact()
        with patch.object(builder, "_commit", return_value="a" * 40):
            with self.assertRaisesRegex(ValueError, "routed-USB4"):
                builder.artifact("internal-storage-usb4")

    def test_artifact_keeps_legacy_v2_v3_profile_artifact_support(self):
        profile = "ans-gpu-wireless"
        commit = "a" * 40
        for schema in ("ntasi.j414s.mu-profile.v2", "ntasi.mu-profile.v3"):
            with self.subTest(schema=schema):
                config, _ = self._temp_config()
                builder = MuBuilder(config)
                artifacts = builder.output_root / profile / commit / "artifacts"
                artifacts.mkdir(parents=True)
                firmware = artifacts / FIRMWARE_NAME
                firmware.write_bytes(b"legacy-firmware")
                digest = hashlib.sha256(firmware.read_bytes()).hexdigest()
                manifest = {
                    "schema": schema,
                    "artifact_status": "READY_FOR_SUPERVISED_HARDWARE_TEST",
                    "hardware_touched": False,
                    "profile": {"name": profile},
                    "source": {"commit": commit, "clean": True},
                    "firmware": {
                        "path": f"artifacts/{FIRMWARE_NAME}",
                        "size": firmware.stat().st_size,
                        "sha256": digest,
                    },
                }
                if schema == "ntasi.mu-profile.v3":
                    manifest["target"] = "j414s"
                (artifacts / "manifest.json").write_text(
                    json.dumps(manifest), encoding="utf-8"
                )
                with patch.object(builder, "_commit", return_value=commit):
                    artifact = builder.artifact(profile)
                self.assertTrue(artifact["ready"])
                self.assertEqual(Path(artifact["path"]), artifacts)
                self.assertEqual(artifact["sha256"], digest)
                self.assertTrue(artifact["source_clean"])

    def test_boot_resolves_v1_artifacts_through_builder(self):
        _, config, _, artifacts, _, _ = self._write_v1_artifact()
        manager = BootManager(config, Mock(), Mock())
        with patch("auroradbg.mu.MuBuilder._commit", return_value="a" * 40) as mock_commit:
            self.assertEqual(
                manager.list_profiles(),
                {"internal-storage": str(artifacts)},
            )
            self.assertEqual(mock_commit.call_count, 1)
            m1n1, mu = manager._artifact_paths(
                "internal-storage", Path("/tmp/m1n1-artifacts"), None
            )
        self.assertEqual(m1n1, Path("/tmp/m1n1-artifacts"))
        self.assertEqual(mu, artifacts)
        with patch("auroradbg.mu.MuBuilder._commit", return_value="b" * 40):
            with self.assertRaisesRegex(FileNotFoundError, "no valid Mu v1"):
                manager._artifact_paths(
                    "internal-storage", Path("/tmp/m1n1-artifacts"), None
                )
        with patch(
            "auroradbg.mu.MuBuilder._commit",
            side_effect=subprocess.CalledProcessError(128, ["git", "rev-parse", "HEAD"]),
        ):
            self.assertEqual(manager.list_profiles(), {})

    def test_v1_artifact_rejects_missing_source_clean(self):
        builder, _, _, artifacts, _, manifest = self._write_v1_artifact()
        del manifest["source"]["clean"]
        with self.assertRaisesRegex(ValueError, "source.clean is not a boolean"):
            builder._validate_v1_manifest(
                manifest,
                profile="internal-storage",
                spec=profile_spec("internal-storage"),
                commit="a" * 40,
                manifest_path=artifacts / "manifest.json",
            )

    def test_v1_artifact_rejects_symlink_escape(self):
        builder, _, _, artifacts, firmware, _ = self._write_v1_artifact()
        outside = artifacts.parent.parent / "outside.fd"
        outside.write_bytes(firmware.read_bytes())
        firmware.unlink()
        firmware.symlink_to(outside)
        with patch.object(builder, "_commit", return_value="a" * 40):
            result = builder.artifact("internal-storage")
        self.assertFalse(result["ready"])
        self.assertIsNone(result["sha256"])

    def test_prepare_boot_reuses_and_validates_v1_artifact(self):
        builder, _, _, artifacts, _, _ = self._write_v1_artifact()
        service = AuroraService.__new__(AuroraService)
        service.mu = builder
        service.m1n1_builder = Mock()
        service.m1n1_builder.ensure.return_value = {
            "reused": True,
            "artifact": {"path": "/tmp/m1n1-artifacts"},
        }
        service.boot = Mock()
        service.boot.validate.return_value = {
            "valid": True, "status": 0, "output": "ok",
        }
        service.events = Mock()
        with patch.object(builder, "_commit", return_value="a" * 40), patch(
            "auroradbg.mu.git_source_state",
            return_value=SourceState("fingerprint", True, 0),
        ), patch.object(builder, "build") as build:
            result = service._prepare_boot("internal-storage")
        self.assertTrue(result["mu"]["reused"])
        self.assertEqual(result["mu"]["artifact"]["path"], str(artifacts))
        self.assertEqual(result["mu"]["artifact"]["gpu_acpi_hid"], "NTAS0024")
        build.assert_not_called()
        service.boot.validate.assert_called_once_with(
            "internal-storage",
            m1n1_artifacts=Path("/tmp/m1n1-artifacts"),
            mu_artifacts=artifacts,
            usb3_right=None,
            usb3_left=False,
            usb4_left=False,
            gpu_initdata=False,
        )

    def test_ensure_reuses_clean_v1_artifact_from_configuration_dir(self):
        builder, _, _, _, _, _ = self._write_v1_artifact()
        with patch.object(builder, "_commit", return_value="a" * 40), patch(
            "auroradbg.mu.git_source_state",
            return_value=SourceState("fingerprint", True, 0),
        ), patch.object(builder, "build") as build:
            result = builder.ensure("internal-storage")
        self.assertTrue(result["reused"])
        self.assertTrue(result["artifact"]["ready"])
        self.assertEqual(result["artifact"]["configuration"], "j414s")
        build.assert_not_called()


if __name__ == "__main__":
    unittest.main()
