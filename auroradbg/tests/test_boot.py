# SPDX-License-Identifier: MIT
import ast
import tempfile
import threading
import unittest
import json
import hashlib
from dataclasses import replace
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import Mock

from auroradbg.boot import BootManager, BootRun
from auroradbg.config import Config
from auroradbg.target import AcceptanceCandidate


class Dummy:
    pass


class BootTests(unittest.TestCase):
    @staticmethod
    def write_target(config):
        path = config.drivers / "targets" / "j414s" / "target.json"
        path.parent.mkdir(parents=True)
        path.write_text(json.dumps({
            "schema": "aurora.target.v1",
            "name": "j414s",
            "description": "test",
            "boot_runner": "targets/j414s/launch-windows.sh",
            "mu_build_script": "Tools/mu-build",
            "mu_firmware_name": "MACBOOKPROEARLY2023_EFI.fd",
            "mu_output": "build/mu",
            "m1n1_output": "build/m1n1-unified",
            "default_profile": "ans-gpu-wireless",
            "required_features": ["gpu"],
        }), encoding="utf-8")

    def manager(self):
        manager = BootManager(Config.defaults(), Dummy(), Dummy())
        manager.run = BootRun("test", 123, 1.0, Path("/tmp/test.log"))
        return manager

    def test_fault_wins_as_explicit_outcome(self):
        manager = self.manager()
        manager._classify("Guest exception\nESR = 0x92000010")
        self.assertEqual(manager.run.outcome, "guest-exception")
        self.assertEqual(manager.run.state, "paused")

    def test_hv_panic_is_not_driver_failure(self):
        manager = self.manager()
        manager._classify("HV panic: Failed to rendezvous")
        self.assertEqual(manager.run.outcome, "hv-panic")

    def test_system_off_waits_for_explicit_psci_evidence_and_is_terminal(self):
        manager = self.manager()
        manager._classify("TTY> PSCI SYSTEM HOLD")
        self.assertIsNone(manager.run.outcome)

        manager._classify(
            "TTY> PSCI SMC DEBUG: handling PSCI request 0x84000008\n"
            "TTY> PSCI SYSTEM HOLD: guest requested SYSTEM_OFF\n"
            "[cpu2] Guest exception: EXCEPTION_LOWER/SYNC\n"
            "ESR = 0x5e000000 (EC=0x17(SMC))"
        )
        self.assertEqual(manager.run.outcome, "reset-hold")
        self.assertEqual(manager.run.detail, {"requested": "SYSTEM_OFF"})

        manager._classify("Guest exception\nESR = 0x5e000000 (EC=0x17(SMC))")
        self.assertEqual(manager.run.outcome, "reset-hold")
        self.assertEqual(manager.run.detail, {"requested": "SYSTEM_OFF"})

    def test_psci_reset_is_not_mislabeled_as_system_off(self):
        manager = self.manager()
        manager._classify(
            "PSCI SMC DEBUG: handling PSCI request 0x84000009\n"
            "PSCI SYSTEM HOLD: guest requested SYSTEM_RESET"
        )
        self.assertEqual(manager.run.outcome, "reset-hold")
        self.assertEqual(manager.run.detail, {"requested": "SYSTEM_RESET"})

        manager._classify("unrelated output after the held reset")
        self.assertEqual(manager.run.outcome, "reset-hold")
        self.assertEqual(manager.run.state, "paused")

    def test_fault_state_does_not_regress_to_booting_on_later_output(self):
        manager = self.manager()
        manager._classify("WIN bugcheck active=19 code=0x7b (0x1, 0x2, 0x3, 0x4)")
        self.assertEqual(manager.run.state, "paused")

        manager._classify("later hypervisor diagnostic output")
        self.assertEqual(manager.run.outcome, "bugcheck")
        self.assertEqual(manager.run.state, "paused")

    def test_debugger_help_is_not_a_bugcheck(self):
        manager = self.manager()
        manager._classify(
            "run win_bugcheck() FIRST: it decodes KiBugCheckData's stop code"
        )
        self.assertIsNone(manager.run.outcome)
        manager._classify("WIN bugcheck active=19 code=0x7b (0x1, 0x2, 0x3, 0x4)")
        self.assertEqual(manager.run.outcome, "bugcheck")

    def test_experimental_usb3_fails_closed_on_missing_m1n1_abi(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            config = Config.defaults()
            config.m1n1 = root / "m1n1"
            config.drivers = root / "drivers"
            self.write_target(config)
            (config.m1n1 / "src").mkdir(parents=True)
            (config.m1n1 / "src" / "proxy.h").write_text("old proxy", encoding="utf-8")
            (config.m1n1 / "src" / "atcphy.h").write_text("old atcphy", encoding="utf-8")
            errors = BootManager(config, Dummy(), Dummy())._source_contract_errors({
                "AURORADBG_USB3_RIGHT": "1"
            })
            self.assertEqual(len(errors), 2)

    def test_no_xhc2_profile_disables_right_port_handoff(self):
        manager = self.manager()
        environment = manager._environment("ans-gpu-wireless-no-xhc2")
        self.assertEqual(environment["AURORADBG_USB3_RIGHT"], "0")
        self.assertEqual(environment["AURORADBG_WIRELESS"], "1")

    def test_wireless_profile_requests_required_pre_mu_handoff(self):
        manager = self.manager()
        self.assertEqual(
            manager._environment("ans-gpu-wireless")["AURORADBG_WIRELESS"],
            "1",
        )
        self.assertEqual(
            manager._environment("ans-gpu")["AURORADBG_WIRELESS"],
            "0",
        )

    def test_internal_storage_gpu_noacpi_keeps_wireless_handoff(self):
        manager = self.manager()
        environment = manager._environment("internal-storage-gpu-noacpi")
        self.assertEqual(environment["AURORADBG_WIRELESS"], "1")

    def test_wireless_profile_fails_closed_on_missing_m1n1_abi(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            config = Config.defaults()
            config.m1n1 = root / "m1n1"
            config.drivers = root / "drivers"
            self.write_target(config)
            (config.m1n1 / "src").mkdir(parents=True)
            (config.m1n1 / "src" / "proxy.h").write_text(
                "old proxy", encoding="utf-8"
            )
            errors = BootManager(config, Dummy(), Dummy())._source_contract_errors(
                {"AURORADBG_WIRELESS": "1"}
            )
            self.assertEqual(len(errors), 3)

    def test_wireless_handoff_precedes_usb_handoff_in_preload(self):
        source = (Path(__file__).resolve().parents[1] / "src" / "auroradbg" /
                  "m1n1_plugin.py").read_text(encoding="utf-8")
        self.assertLess(
            source.index("install_wireless_handoff(hv)"),
            source.index("install_usb_handoff(hv)"),
        )

    def test_gpu_backing_pool_is_explicitly_opt_in(self):
        source = (Path(__file__).resolve().parents[1] / "src" / "auroradbg" /
                  "m1n1_plugin.py").read_text(encoding="utf-8")
        tree = ast.parse(source)
        self.assertIn('os.environ.get("AURORADBG_GPU_BACKING_POOL") == "1"',
                      source)
        reserve_calls = [
            node for node in ast.walk(tree)
            if isinstance(node, ast.Call)
            and isinstance(node.func, ast.Name)
            and node.func.id == "reserve_gpu_backing_pool"
        ]
        finalize_calls = [
            node for node in ast.walk(tree)
            if isinstance(node, ast.Call)
            and isinstance(node.func, ast.Name)
            and node.func.id == "finalize_gpu_backing_pool"
        ]
        self.assertEqual(len(reserve_calls), 1)
        self.assertEqual(len(finalize_calls), 1)

    def test_windows_storage_patches_are_quarantined(self):
        source = (Path(__file__).resolve().parents[1] / "src" / "auroradbg" /
                  "m1n1_plugin.py").read_text(encoding="utf-8")
        tree = ast.parse(source)
        installs = [
            node for node in ast.walk(tree)
            if isinstance(node, ast.Call)
            and isinstance(node.func, ast.Attribute)
            and isinstance(node.func.value, ast.Name)
            and node.func.value.id == "auroradbg_storage"
            and node.func.attr == "install"
        ]
        self.assertEqual(installs, [])
        self.assertIn("auroradbg_storage_state = auroradbg_storage.status()", source)
        self.assertIn("install no Storport", source)

    def test_right_usb3_can_be_disabled_without_hiding_xhc2(self):
        manager = self.manager()
        environment = manager._environment(
            "ans-gpu-wireless", usb3_right=False
        )
        self.assertEqual(environment["AURORADBG_USB3_RIGHT"], "0")
        self.assertEqual(environment["NTASI_ATCPHY_ARM_GUEST_USB3"], "0")

    def test_left_usb3_is_explicit_and_independent_of_hidden_xhc2(self):
        manager = self.manager()
        baseline = manager._environment("ans-gpu-wireless-no-xhc2")
        enabled = manager._environment(
            "ans-gpu-wireless-no-xhc2", usb3_left=True
        )
        self.assertEqual(baseline["AURORADBG_USB3_LEFT"], "0")
        self.assertEqual(enabled["AURORADBG_USB3_LEFT"], "1")
        self.assertEqual(enabled["AURORADBG_USB3_RIGHT"], "0")

    def test_hidden_xhc2_overrides_contradictory_right_usb3_request(self):
        environment = self.manager()._environment(
            "ans-gpu-wireless-no-xhc2", usb3_right=True, usb3_left=True
        )
        self.assertEqual(environment["AURORADBG_USB3_RIGHT"], "0")
        self.assertEqual(environment["AURORADBG_USB3_LEFT"], "1")

    def test_left_usb3_requires_mu_artifact_with_exact_port1_pipe_mask(self):
        with tempfile.TemporaryDirectory() as temporary:
            artifacts = Path(temporary)
            manifest = artifacts / "manifest.json"
            manifest.write_text(json.dumps({
                "profile": {"baseline_capabilities": {
                    "usb3_deferred_pipe_switch_port_mask": 0x2,
                    "usb_dwc3_reset_dart_handoff":
                        "m1n1_reset_clamped_mu_dart_bypass_release_v1",
                }},
                "build": {"pcds": {
                    "PcdAppleUsb3PipeSwitchPortMask": 0x2,
                }},
            }), encoding="utf-8")
            environment = {
                "AURORADBG_USB3_LEFT": "1",
                "AURORADBG_USB3_RIGHT": "0",
                "AURORADBG_USB_LEFT_PORT": "1",
                "AURORADBG_USB_RIGHT_PORT": "2",
            }
            self.assertEqual(
                self.manager()._mu_usb3_contract_errors(artifacts, environment),
                [],
            )
            manifest.write_text(json.dumps({
                "profile": {"baseline_capabilities": {
                    "usb3_deferred_pipe_switch_port_mask": 0x4,
                    "usb_dwc3_reset_dart_handoff":
                        "m1n1_reset_clamped_mu_dart_bypass_release_v1",
                }},
                "build": {"pcds": {
                    "PcdAppleUsb3PipeSwitchPortMask": 0x4,
                }},
            }), encoding="utf-8")
            errors = self.manager()._mu_usb3_contract_errors(
                artifacts, environment
            )
            self.assertEqual(len(errors), 1)
            self.assertIn("mismatch", errors[0])

    def test_left_usb3_first_acceptance_is_path_and_hash_pinned(self):
        with tempfile.TemporaryDirectory() as temporary:
            artifacts = Path(temporary) / "artifacts"
            artifacts.mkdir()
            firmware = artifacts / "candidate.fd"
            firmware.write_bytes(b"sealed-left-only")
            digest = hashlib.sha256(firmware.read_bytes()).hexdigest()
            (artifacts / "manifest.json").write_text(json.dumps({
                "firmware": {
                    "path": "artifacts/candidate.fd",
                    "sha256": digest,
                    "size": firmware.stat().st_size,
                },
            }), encoding="utf-8")

            manager = self.manager()
            candidate = AcceptanceCandidate(
                profile="ans-gpu-wireless-no-xhc2",
                mu_artifacts=artifacts,
                firmware_sha256=digest,
            )
            manager.target = replace(
                manager.target, left_usb3_acceptance=candidate
            )
            environment = manager._environment(
                candidate.profile, usb3_left=True
            )
            self.assertEqual(
                manager._pin_left_usb3_artifact(
                    candidate.profile, None,
                    usb3_right=None, usb3_left=True,
                ),
                artifacts,
            )
            self.assertEqual(
                manager._left_usb3_acceptance_errors(
                    candidate.profile, artifacts, environment
                ),
                [],
            )

            firmware.write_bytes(b"replaced")
            errors = manager._left_usb3_acceptance_errors(
                candidate.profile, artifacts, environment
            )
            self.assertEqual(len(errors), 1)
            self.assertIn("SHA-256 mismatch", errors[0])

    def test_left_usb3_acceptance_refuses_another_artifact_directory(self):
        manager = self.manager()
        manager.target = replace(
            manager.target,
            left_usb3_acceptance=AcceptanceCandidate(
                profile="ans-gpu-wireless-no-xhc2",
                mu_artifacts=Path("/sealed/left/artifacts"),
                firmware_sha256="1" * 64,
            ),
        )
        environment = manager._environment(
            "ans-gpu-wireless-no-xhc2", usb3_left=True
        )
        errors = manager._left_usb3_acceptance_errors(
            "ans-gpu-wireless-no-xhc2",
            Path("/latest/not-sealed/artifacts"),
            environment,
        )
        self.assertEqual(len(errors), 1)
        self.assertIn("pinned", errors[0])

    def test_dual_usb3_requires_mu_artifact_with_both_pipe_bits(self):
        with tempfile.TemporaryDirectory() as temporary:
            artifacts = Path(temporary)
            (artifacts / "manifest.json").write_text(json.dumps({
                "profile": {"baseline_capabilities": {
                    "usb3_deferred_pipe_switch_port_mask": "0x6",
                    "usb_dwc3_reset_dart_handoff":
                        "m1n1_reset_clamped_mu_dart_bypass_release_v1",
                }},
                "build": {"pcds": {
                    "PcdAppleUsb3PipeSwitchPortMask": "0x6",
                }},
            }), encoding="utf-8")
            errors = self.manager()._mu_usb3_contract_errors(artifacts, {
                "AURORADBG_USB3_LEFT": "1",
                "AURORADBG_USB3_RIGHT": "1",
                "AURORADBG_USB_LEFT_PORT": "1",
                "AURORADBG_USB_RIGHT_PORT": "2",
            })
            self.assertEqual(errors, [])

    def test_usb3_rejects_artifact_without_reset_dart_contract(self):
        with tempfile.TemporaryDirectory() as temporary:
            artifacts = Path(temporary)
            (artifacts / "manifest.json").write_text(json.dumps({
                "profile": {"baseline_capabilities": {
                    "usb3_deferred_pipe_switch_port_mask": 0x2,
                }},
                "build": {"pcds": {
                    "PcdAppleUsb3PipeSwitchPortMask": 0x2,
                }},
            }), encoding="utf-8")
            errors = self.manager()._mu_usb3_contract_errors(artifacts, {
                "AURORADBG_USB3_LEFT": "1",
                "AURORADBG_USB3_RIGHT": "0",
                "AURORADBG_USB_LEFT_PORT": "1",
                "AURORADBG_USB_RIGHT_PORT": "2",
            })
            self.assertEqual(len(errors), 1)
            self.assertIn("usb_dwc3_reset_dart_handoff", errors[0])

    def test_v1_usb3_contract_binds_mask_to_xhc2_feature(self):
        with tempfile.TemporaryDirectory() as temporary:
            artifacts = Path(temporary)
            manifest = artifacts / "manifest.json"
            visible = {
                "schema": "aurora.mu-firmware.v1",
                "features_on": ["gpu", "wireless", "xhc2"],
                "defines": {
                    "BLD_*_NTASI_ENABLE_XHC2": "1",
                    "BLD_*_NTASI_USB3_PIPE_SWITCH_PORT_MASK": "0x4",
                },
            }
            manifest.write_text(json.dumps(visible), encoding="utf-8")
            environment = {
                "AURORADBG_USB3_LEFT": "0",
                "AURORADBG_USB3_RIGHT": "1",
                "AURORADBG_USB_LEFT_PORT": "1",
                "AURORADBG_USB_RIGHT_PORT": "2",
            }
            self.assertEqual(
                self.manager()._mu_usb3_contract_errors(artifacts, environment),
                [],
            )
            del visible["defines"]["BLD_*_NTASI_ENABLE_XHC2"]
            manifest.write_text(json.dumps(visible), encoding="utf-8")
            errors = self.manager()._mu_usb3_contract_errors(
                artifacts, environment
            )
            self.assertEqual(len(errors), 1)
            self.assertIn("lacks BLD_*_NTASI_ENABLE_XHC2", errors[0])
            visible["defines"]["BLD_*_NTASI_ENABLE_XHC2"] = "1"
            manifest.write_text(json.dumps(visible), encoding="utf-8")
            hidden_request = dict(environment)
            hidden_request.update({
                "AURORADBG_USB3_LEFT": "1",
                "AURORADBG_USB3_RIGHT": "0",
            })
            errors = self.manager()._mu_usb3_contract_errors(
                artifacts, hidden_request
            )
            self.assertEqual(len(errors), 1)
            self.assertIn("mismatch", errors[0])

            visible["defines"]["BLD_*_NTASI_USB3_PIPE_SWITCH_PORT_MASK"] = "0x2"
            manifest.write_text(json.dumps(visible), encoding="utf-8")
            errors = self.manager()._mu_usb3_contract_errors(
                artifacts, environment
            )
            self.assertEqual(len(errors), 1)
            self.assertIn("disagrees with its sealed features", errors[0])

            visible["defines"]["BLD_*_NTASI_ENABLE_XHC2"] = "0"
            manifest.write_text(json.dumps(visible), encoding="utf-8")
            errors = self.manager()._mu_usb3_contract_errors(
                artifacts, environment
            )
            self.assertEqual(len(errors), 1)
            self.assertIn("XHC2 feature/define mismatch", errors[0])

            hidden = {
                "schema": "aurora.mu-firmware.v1",
                "features_on": ["gpu", "wireless"],
                "defines": {
                    "BLD_*_NTASI_ENABLE_XHC2": "0",
                    "BLD_*_NTASI_USB3_PIPE_SWITCH_PORT_MASK": "0x2",
                },
            }
            manifest.write_text(json.dumps(hidden), encoding="utf-8")
            self.assertEqual(
                self.manager()._mu_usb3_contract_errors(
                    artifacts, hidden_request
                ),
                [],
            )

    def test_v1_usb4_contract_refuses_routed_commit(self):
        with tempfile.TemporaryDirectory() as temporary:
            artifacts = Path(temporary)
            manifest = artifacts / "manifest.json"
            environment = {
                "AURORADBG_USB4_LEFT": "1",
                "AURORADBG_USB4_LEFT_COMMIT": "1",
                "AURORADBG_USB3_LEFT": "0",
                "AURORADBG_USB3_RIGHT": "0",
                "AURORADBG_USB_LEFT_PORT": "1",
                "AURORADBG_USB_RIGHT_PORT": "2",
            }
            manifest.write_text(json.dumps({
                "schema": "aurora.mu-firmware.v1",
                "defines": {
                    "BLD_*_NTASI_USB4_ROUTED_PIPE_SWITCH_PORT_MASK": "0x0",
                },
            }), encoding="utf-8")
            errors = self.manager()._mu_usb4_contract_errors(
                artifacts, environment
            )
            self.assertEqual(len(errors), 1)
            self.assertIn("0x0", errors[0])
            self.assertIn("routed USB4 mask", errors[0])
            self.assertEqual(
                self.manager()._mu_usb4_contract_errors(artifacts, {
                    **environment, "AURORADBG_USB4_LEFT_COMMIT": "0",
                }),
                [],
            )

            manifest.write_text(json.dumps({
                "schema": "aurora.mu-firmware.v1",
                "defines": {
                    "BLD_*_NTASI_USB4_ROUTED_PIPE_SWITCH_PORT_MASK": "0x2",
                },
            }), encoding="utf-8")
            errors = self.manager()._mu_usb4_contract_errors(
                artifacts, environment
            )
            self.assertEqual(len(errors), 1)
            self.assertIn("non-zero routed USB4 mask", errors[0])

    def test_v1_left_usb3_acceptance_uses_artifact_firmware_name(self):
        with tempfile.TemporaryDirectory() as temporary:
            artifacts = Path(temporary) / "artifacts"
            artifacts.mkdir()
            firmware = artifacts / "candidate.fd"
            firmware.write_bytes(b"sealed-left-only")
            digest = hashlib.sha256(firmware.read_bytes()).hexdigest()
            manifest = {
                "schema": "aurora.mu-firmware.v1",
                "firmware": {
                    "name": "candidate.fd",
                    "sha256": digest,
                    "size": firmware.stat().st_size,
                },
            }
            (artifacts / "manifest.json").write_text(
                json.dumps(manifest), encoding="utf-8"
            )
            manager = self.manager()
            candidate = AcceptanceCandidate(
                profile="ans-gpu-wireless-no-xhc2",
                mu_artifacts=artifacts,
                firmware_sha256=digest,
            )
            manager.target = replace(
                manager.target, left_usb3_acceptance=candidate
            )
            environment = manager._environment(
                candidate.profile, usb3_left=True
            )
            self.assertEqual(
                manager._left_usb3_acceptance_errors(
                    candidate.profile, artifacts, environment
                ),
                [],
            )
            manifest["firmware"]["name"] = "../candidate.fd"
            (artifacts / "manifest.json").write_text(
                json.dumps(manifest), encoding="utf-8"
            )
            errors = manager._left_usb3_acceptance_errors(
                candidate.profile, artifacts, environment
            )
            self.assertEqual(len(errors), 1)
            self.assertIn("cannot be verified", errors[0])

    def test_runner_receives_exact_artifact_paths(self):
        manager = self.manager()
        command = manager._command(
            "ans-gpu-wireless",
            m1n1_artifacts=Path("/tmp/m1n1-artifacts"),
            mu_artifacts=Path("/tmp/mu-artifacts"),
            validate=True,
        )
        self.assertTrue(command[0].endswith("targets/j414s/launch-windows.sh"))
        self.assertIn("/tmp/m1n1-artifacts", command)
        self.assertIn("/tmp/mu-artifacts", command)
        self.assertEqual(command[-1], "--validate-only")

    def test_dormant_usb3_work_does_not_block_default_boot(self):
        self.assertEqual(self.manager()._source_contract_errors({}), [])


if __name__ == "__main__":
    unittest.main()


class WinpeFallthroughIdentityTests(unittest.TestCase):
    """The fall-through guard must survive a repartition.

    Its most decisive marker used to be the internal ESP's GUID. When the user
    recreates the Windows partition every GUID on that disk changes, and a
    stale literal does not fail loudly -- it stops matching, and "no match"
    becomes indistinguishable from "no fall-through". The consequence is
    concrete: a run silently boots the internal ESP and lights the bright
    recovery screen we were told to eliminate.
    """

    @staticmethod
    def manager():
        return BootManager.__new__(BootManager)

    def test_a_foreign_partition_expansion_is_detected_without_any_esp_guid(self):
        manager = self.manager()
        line = ("[Bds] Expand BootNext=Boot0001 -> "
                "PciRoot(0x0)/Pci(0x0,0x0)/NVMe(0x1,00-00)/"
                "HD(1,GPT,C12A7328-F81F-11D2-BA4B-00A0C93EC93B,0x28,0x64000)/"
                "\\EFI\\Microsoft\\Boot\\bootmgfw.efi")

        detail = manager._expanded_foreign_partition(line)

        self.assertIsNotNone(detail)
        self.assertIn("C12A7328-F81F-11D2-BA4B-00A0C93EC93B", detail)

    def test_detection_survives_the_partition_guid_changing(self):
        """The whole point: a repartition must not disarm the guard."""
        manager = self.manager()
        template = ("[Bds] Expand BootNext -> HD(1,GPT,{},0x28,0x64000)/"
                    "\\EFI\\Microsoft\\Boot\\bootmgfw.efi")

        for guid in (
            "9D456750-72CB-4DFF-A9EE-7EF20951BEF3",   # the old pinned ESP
            "0FAB1234-5678-4ABC-9DEF-0123456789AB",   # after a repartition
            "FFFFFFFF-FFFF-4FFF-8FFF-FFFFFFFFFFFF",
        ):
            self.assertIsNotNone(
                manager._expanded_foreign_partition(template.format(guid)), guid
            )

    def test_our_own_ramdisk_expansion_is_never_treated_as_fallthrough(self):
        """A false positive here aborts a WORKING WinPE boot -- which has
        already happened once, when boot fonts were read as fall-through."""
        manager = self.manager()
        sentinel = BootManager.WINPE_RAMDISK_PARTITION_GUID

        for line in (
            f"[Bds] Expand BootNext -> HD(1,GPT,{sentinel},0x1,0x2)/bootmgr.efi",
            f"[Bds] Expand BootNext -> HD(1,GPT,{sentinel.lower()},0x1,0x2)/x.efi",
            "[Bds] Expand VirtualDisk(0x0)/HD(1,GPT,C12A7328-F81F-11D2-"
            "BA4B-00A0C93EC93B,0x28,0x1000)/bootmgr.efi",
        ):
            self.assertIsNone(manager._expanded_foreign_partition(line), line)

    def test_an_unrecognised_line_shape_fails_toward_non_detection(self):
        """The Expand rendering is not verified against a captured log, so a
        mismatch must produce silence, never a false abort."""
        manager = self.manager()

        for line in (
            "[Bds] Expand BootNext=Boot0001 -> <null string>",
            "[Bds]Booting Internal Storage",
            "FSOpen: Open 'segmono_boot.ttf' Success",
            "",
        ):
            self.assertIsNone(manager._expanded_foreign_partition(line), line)

    def test_a_foreign_expansion_actually_aborts_the_run(self):
        """Covers the WIRING, not just the predicate.

        Added because a mutation that made `_abort_lost_ramdisk` ignore the new
        detector entirely was NOT caught by the predicate tests above -- they
        call the function directly. A detector nothing calls is exactly the
        silent degradation this whole change exists to prevent.
        """
        manager = self.manager()
        manager._winpe_requested = True
        manager._winpe_abort_sent = False
        manager._changed = threading.Condition()
        manager.run = SimpleNamespace(outcome=None, detail=None, state="running")
        manager.events = Mock()
        manager.reap_launcher = Mock()

        manager._abort_lost_ramdisk(
            "[Bds] Expand BootNext -> HD(1,GPT,"
            "C12A7328-F81F-11D2-BA4B-00A0C93EC93B,0x28,0x64000)/bootmgfw.efi",
            Path("/tmp/boot.log"),
        )

        self.assertEqual(manager.run.outcome, "winpe-ramdisk-lost")
        self.assertIn("C12A7328", manager.run.detail["marker"])
        manager.reap_launcher.assert_called_once_with()
        self.assertEqual(
            manager.events.publish.call_args.args[0], "boot.winpe.lost"
        )

    def test_our_own_ramdisk_expansion_does_not_abort_the_run(self):
        manager = self.manager()
        manager._winpe_requested = True
        manager._winpe_abort_sent = False
        manager._changed = threading.Condition()
        manager.run = SimpleNamespace(outcome=None, detail=None, state="running")
        manager.events = Mock()
        manager.reap_launcher = Mock()

        manager._abort_lost_ramdisk(
            "[Bds] Expand BootNext -> HD(1,GPT,"
            f"{BootManager.WINPE_RAMDISK_PARTITION_GUID},0x1,0x2)/bootmgr.efi",
            Path("/tmp/boot.log"),
        )

        self.assertIsNone(manager.run.outcome)
        manager.reap_launcher.assert_not_called()
