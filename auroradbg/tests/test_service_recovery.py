# SPDX-License-Identifier: MIT
import json
import tempfile
import threading
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import Mock, patch

from auroradbg.config import Config
from auroradbg.errors import BusyError, DaemonReloadRequired, ReloadRefused
from auroradbg.mu import MuBuilder
from auroradbg.reload_guard import ImportFailure, ImportSweep, ReloadGuard
from auroradbg.service import AuroraService, _last_hex_field, _last_register_value


def guard_returning(sweep: ImportSweep) -> ReloadGuard:
    return ReloadGuard(sweep=lambda *_: sweep)


BROKEN_CANDIDATE = ImportSweep(failure=ImportFailure(
    module="auroradbg.daemon",
    file="/src/auroradbg/service.py",
    line=936,
    reason="TypeError: int expected at most 2 arguments, got 3",
))


class ServiceRecoveryTests(unittest.TestCase):
    def test_duplicate_boot_start_bypasses_reload_and_recovery_work(self):
        service = AuroraService.__new__(AuroraService)
        service.boot = Mock()
        service.boot.matching_active_start.return_value = {
            "state": "booting", "pid": 42, "idempotent": True,
        }
        service._safe_profile = Mock(return_value="internal-storage-gpu-noacpi")
        service._require_current_source = Mock()
        service._recover_paused_guest_for_boot = Mock()
        service._ensure_resident_proxy_for_boot = Mock()

        result = service.dispatch("boot.start", {
            "profile": "internal-storage-gpu-noacpi",
        })

        self.assertTrue(result["idempotent"])
        service._require_current_source.assert_not_called()
        service._recover_paused_guest_for_boot.assert_not_called()
        service._ensure_resident_proxy_for_boot.assert_not_called()

    @staticmethod
    def shutdown_service():
        service = AuroraService.__new__(AuroraService)
        service.events = Mock()
        service.windows = Mock()
        service.boot = Mock()
        service._shutdown_requested_at = None
        service._shutdown_recovery_event = threading.Event()
        service._shutdown_recovery_lock = threading.Lock()
        service._shutdown_recovery_result = None
        return service

    def test_shutdown_returns_only_after_clean_recovery_and_chainload(self):
        service = self.shutdown_service()
        service.windows.shutdown.side_effect = lambda: (
            service._finish_shutdown_recovery(chainload={"sha256": "current"})
            or {"requested": "full-shutdown"}
        )
        service.boot.wait_for_outcome.return_value = {
            "outcome": "reset-hold", "detail": {"requested": "SYSTEM_OFF"},
        }

        result = service.dispatch("windows.shutdown", {})

        self.assertTrue(result["recovery"]["completed"])
        self.assertEqual(result["recovery"]["chainload"]["sha256"], "current")

    def test_shutdown_fault_is_an_rpc_failure_not_success(self):
        service = self.shutdown_service()
        service.windows.shutdown.return_value = {"requested": "full-shutdown"}
        service.boot.wait_for_outcome.return_value = {
            "outcome": "bugcheck", "detail": {"code": "0x144"},
        }

        with self.assertRaisesRegex(RuntimeError, "bugcheck, not clean SYSTEM_OFF"):
            service.dispatch("windows.shutdown", {})

    def test_clean_shutdown_callback_recovers_then_chainloads(self):
        service = self.shutdown_service()
        service._shutdown_requested_at = 20
        service._recover_paused_guest_for_boot = Mock()
        service._chainload_latest = Mock(return_value={"sha256": "latest"})
        service._ensure_resident_proxy_for_boot = Mock()

        service._boot_outcome("reset-hold", {
            "started_at": 10, "detail": {"requested": "SYSTEM_OFF"},
        })

        service._recover_paused_guest_for_boot.assert_called_once_with()
        service._chainload_latest.assert_called_once_with(wait=False)
        self.assertTrue(service._shutdown_recovery_event.is_set())
        self.assertEqual(
            service._shutdown_recovery_result["chainload"]["sha256"], "latest"
        )

    def test_clean_shutdown_retries_chainload_after_managed_recovery(self):
        service = self.shutdown_service()
        service._shutdown_requested_at = 20
        service._recover_paused_guest_for_boot = Mock()
        service._chainload_latest = Mock(
            side_effect=[RuntimeError("lost proxy"), {"sha256": "retried"}]
        )
        service._ensure_resident_proxy_for_boot = Mock()

        service._boot_outcome("reset-hold", {
            "started_at": 10, "detail": {"requested": "SYSTEM_OFF"},
        })

        service._ensure_resident_proxy_for_boot.assert_called_once_with()
        self.assertEqual(service._chainload_latest.call_count, 2)
        self.assertEqual(
            service._shutdown_recovery_result["chainload"]["sha256"], "retried"
        )

    def test_chainload_accepts_child_probe_failure_when_managed_proxy_reconnects(self):
        service = AuroraService.__new__(AuroraService)
        service.m1n1_builder = Mock()
        service.m1n1_builder.ensure.return_value = {"artifact": {
            "files": {"m1n1.macho": {
                "path": "/sealed/m1n1.macho", "sha256": "abc",
            }},
        }}
        service.m1n1 = Mock()
        service.m1n1.wait_connected.return_value = {"state": "connected"}
        service.events = Mock()
        service.config = SimpleNamespace(
            proxy_device="/dev/proxy", python=Path("/python"),
            m1n1=Path("/m1n1"),
        )
        completed = SimpleNamespace(
            returncode=1, stdout="loaded image\n", stderr="final nop timed out\n"
        )

        with patch("auroradbg.service.subprocess.run", return_value=completed):
            result = service._chainload_latest(wait=False)

        self.assertEqual(result["m1n1"]["state"], "connected")
        self.assertIn("new proxy reconnected", result["warning"])
        service.m1n1.wait_connected.assert_called_once_with(5)
        service.m1n1.resume.assert_called_once_with()

    def test_exact_boot_artifacts_must_be_pinned_as_a_pair(self):
        with self.assertRaisesRegex(ValueError, "requires both"):
            AuroraService._requested_boot_artifacts({
                "m1n1_artifacts": "/sealed/m1n1", "mu_artifacts": None,
            })

    @staticmethod
    def reload_service(boot_status, guard=None):
        service = AuroraService.__new__(AuroraService)
        service.source_revision = "loaded"
        service.shutdown_requested = False
        service.boot = Mock()
        service.boot.status.return_value = boot_status
        service.events = Mock()
        service.reload_guard = guard or guard_returning(ImportSweep(imported=("a",)))
        return service

    def test_stale_idle_daemon_requests_a_safe_reload(self):
        service = self.reload_service({"state": "idle"})

        with patch(
            "auroradbg.service.package_source_revision", return_value="current"
        ), self.assertRaises(DaemonReloadRequired):
            service._require_current_source("boot.run")

        self.assertTrue(service.shutdown_requested)
        service.events.publish.assert_called_once()

    def test_stale_daemon_never_reloads_under_a_live_guest(self):
        service = self.reload_service({"state": "running", "pid": 42})
        service._prepare_boot = Mock()

        with patch(
            "auroradbg.service.package_source_revision", return_value="current"
        ), self.assertRaisesRegex(BusyError, "managed guest is live"):
            service.dispatch("boot.run", {})

        service._prepare_boot.assert_not_called()
        self.assertFalse(service.shutdown_requested)
        service.events.publish.assert_not_called()

    def test_stale_daemon_recovers_clean_system_off_then_reloads(self):
        service = self.reload_service({
            "state": "paused", "pid": 42, "outcome": "reset-hold",
            "detail": {"requested": "SYSTEM_OFF"},
        })
        service._recover_paused_guest_for_boot = Mock()

        with patch(
            "auroradbg.service.package_source_revision", return_value="current"
        ), self.assertRaises(DaemonReloadRequired):
            service._require_current_source("boot.run")

        service._recover_paused_guest_for_boot.assert_called_once_with()
        self.assertTrue(service.shutdown_requested)
        self.assertEqual(
            [call.args[0] for call in service.events.publish.call_args_list],
            ["service.reload.clean-boundary", "service.reload.requested"],
        )

    def test_stale_daemon_never_treats_system_reset_as_clean_reload_boundary(self):
        for method in ("boot.run", "boot.start"):
            with self.subTest(method=method):
                service = self.reload_service({
                    "state": "paused", "pid": 42, "outcome": "reset-hold",
                    "detail": {"requested": "SYSTEM_RESET"},
                })
                service.boot.matching_active_start.return_value = None
                service._safe_profile = Mock(return_value="windows")
                service._requested_boot_artifacts = Mock(return_value=(None, None))
                service._requested_winpe_image = Mock(return_value=(None, None))
                service._prepare_boot = Mock()
                service._recover_paused_guest_for_boot = Mock()

                with patch(
                    "auroradbg.service.package_source_revision", return_value="current"
                ), self.assertRaises(BusyError):
                    service.dispatch(method, {})

                service._prepare_boot.assert_not_called()
                service._recover_paused_guest_for_boot.assert_not_called()
                service.boot.start.assert_not_called()
                self.assertFalse(service.shutdown_requested)
                service.events.publish.assert_not_called()

    def test_stale_daemon_defers_reload_for_non_boot_methods_under_live_guest(self):
        for boot_state in ("running", "paused"):
            for method in ("boot.prepare", "mu.build", "m1n1.build", "windbg.start"):
                with self.subTest(boot_state=boot_state, method=method):
                    service = self.reload_service({"state": boot_state, "pid": 42})

                    with patch(
                        "auroradbg.service.package_source_revision", return_value="current"
                    ):
                        service._require_current_source(method)

                    self.assertFalse(service.shutdown_requested)
                    service.events.publish.assert_called_once_with(
                        "service.reload.deferred",
                        {
                            "method": method,
                            "loaded_source": "loaded",
                            "current_source": "current",
                            "boot_state": boot_state,
                        },
                        level="info",
                    )

    def test_a_candidate_that_cannot_import_never_retires_the_daemon(self):
        """The outage case: a broken shared file must fail the call, not the
        daemon.  Retiring here drops the only owner of the target's proxy and
        vUART, and with a paused guest there is then nothing left to resume
        it."""
        service = self.reload_service(
            {"state": "idle"}, guard_returning(BROKEN_CANDIDATE)
        )

        with patch(
            "auroradbg.service.package_source_revision", return_value="current"
        ), self.assertRaisesRegex(ReloadRefused, r"service\.py:936"):
            service._require_current_source("boot.run")

        self.assertFalse(service.shutdown_requested)
        self.assertEqual(
            [call.args[0] for call in service.events.publish.call_args_list],
            ["service.reload.refused"],
        )

    def test_a_refused_reload_never_disturbs_a_paused_guest(self):
        """Refusal is decided before the guest is even consulted: no reload can
        happen with broken source, so tearing a guest down for one is pure
        loss."""
        service = self.reload_service(
            {
                "state": "paused", "pid": 42, "outcome": "reset-hold",
                "detail": {"requested": "SYSTEM_OFF"},
            },
            guard_returning(BROKEN_CANDIDATE),
        )
        service._recover_paused_guest_for_boot = Mock()

        with patch(
            "auroradbg.service.package_source_revision", return_value="current"
        ), self.assertRaises(ReloadRefused):
            service._require_current_source("boot.run")

        service._recover_paused_guest_for_boot.assert_not_called()
        service.boot.status.assert_not_called()
        self.assertFalse(service.shutdown_requested)

    def test_an_unchanged_source_is_never_probed(self):
        probes = []

        def sweep(*args):
            probes.append(args)
            return ImportSweep(imported=("a",))

        service = self.reload_service({"state": "idle"}, ReloadGuard(sweep=sweep))

        with patch(
            "auroradbg.service.package_source_revision", return_value="loaded"
        ):
            service._require_current_source("boot.run")

        self.assertEqual(probes, [])

    def status_service(self, guard):
        service = AuroraService.__new__(AuroraService)
        service.started_at = 0.0
        service.source_revision = "loaded"
        service.config = Mock()
        service.hv = Mock()
        service.hv.status.return_value = {"state": "unmanaged"}
        service.serial = Mock()
        service.serial.status.return_value = {}
        service.boot = Mock()
        service.boot.status.return_value = {"state": "idle"}
        service.events = Mock()
        service.m1n1 = Mock()
        service.vdm = Mock()
        service.reload_guard = guard
        return service

    def test_status_distinguishes_stale_because_refused_from_unchanged(self):
        guard = guard_returning(BROKEN_CANDIDATE)
        guard.verify("current")
        service = self.status_service(guard)

        with patch(
            "auroradbg.service.package_source_revision", return_value="current"
        ):
            refused = service.status()["service"]

        self.assertTrue(refused["reload_pending"])
        self.assertEqual(refused["reload_refused"]["file"], "/src/auroradbg/service.py")
        self.assertEqual(refused["reload_refused"]["line"], 936)
        self.assertIn("TypeError", refused["reload_refused"]["reason"])

        with patch(
            "auroradbg.service.package_source_revision", return_value="loaded"
        ):
            unchanged = service.status()["service"]

        self.assertFalse(unchanged["reload_pending"])
        self.assertIsNone(unchanged["reload_refused"])

    def test_service_stop_refuses_to_orphan_a_live_hypervisor(self):
        service = AuroraService.__new__(AuroraService)
        service.boot = Mock()
        service.boot.status.return_value = {
            "state": "running", "pid": 4242, "outcome": "windows"
        }
        service.shutdown_requested = False

        with self.assertRaisesRegex(BusyError, "managed run_guest is live"):
            service.dispatch("system.shutdown", {})

        self.assertFalse(service.shutdown_requested)

    def test_ping_and_agent_info_are_single_short_probes(self):
        service = AuroraService.__new__(AuroraService)
        service.serial = Mock()
        service.serial.call.return_value = "ready"

        self.assertEqual(
            service.dispatch("windows.ping", {}), {"output": "ready"}
        )
        service.serial.call.assert_called_once_with(
            "PING", wait=5, idle=3, attempts=1
        )

        service.serial.reset_mock()
        service.dispatch("windows.agent", {})
        service.serial.call.assert_called_once_with(
            "INFO", wait=5, idle=3, attempts=1
        )

    def test_final_windows_stop_code_is_read_from_x21_not_x20(self):
        lines = [
            "  x20-x23 = 0000000000000000 000000000000007b "
            "0000000000000000 0000000000000001",
        ]

        self.assertEqual(_last_register_value(lines, 20), 0)
        self.assertEqual(_last_register_value(lines, 21), 0x7B)

    def test_register_parser_prefers_final_context(self):
        lines = [
            "  x20-x23 = 0000000000000000 0000000000000144 "
            "0000000000000000 0000000000000000",
            "  x20-x23 = 0000000000000000 000000000000007b "
            "0000000000000000 0000000000000001",
        ]

        self.assertEqual(_last_register_value(lines, 21), 0x7B)

    def test_fault_artifact_classifies_actual_x21_log_shape(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            log = root / "boot.log"
            log.write_text(
                "TTY> PSCI SMC DEBUG: handling PSCI request 0x84000009\n"
                "  x20-x23 = 0000000000000000 000000000000007b "
                "0000000000000000 0000000000000001\n",
                encoding="utf-8",
            )
            service = AuroraService.__new__(AuroraService)
            service.config = SimpleNamespace(state_dir=root)
            service.events = Mock()
            service.windows = Mock()
            service.windows.diagnose.return_value = {"value": {}}
            service._fault_lock = threading.Lock()
            service._fault_runs = set()

            service._collect_fault_evidence(
                "unexpected-reset",
                {
                    "pid": 42,
                    "log": str(log),
                    "detail": {"requested": "SYSTEM_RESET"},
                },
            )

            artifact = next((root / "logs").glob("fault-unexpected-reset-*.json"))
            evidence = json.loads(artifact.read_text(encoding="utf-8"))
            self.assertEqual(evidence["suspected_bugcheck"]["code"], 0x7B)
            self.assertEqual(
                evidence["suspected_bugcheck"]["name"],
                "INACCESSIBLE_BOOT_DEVICE",
            )
            self.assertEqual(evidence["suspected_bugcheck"]["register"], "x21")
            self.assertEqual(
                [call.args[0] for call in service.windows.diagnose.call_args_list[:6]],
                ["bugcheck", "snapshot", "framebuffer", "storage", "xhc2", "usb3"],
            )
            framebuffer = service.windows.diagnose.call_args_list[2]
            self.assertEqual(
                framebuffer.args,
                ("framebuffer", ["unexpected-reset-reset-hold"], {}),
            )

    def test_unmapped_ipa_exception_fields_use_final_context(self):
        lines = [
            "TTY> HV: Unmapped IPA 0x1800000",
            "[cpu1] Guest exception: EXCEPTION_LOWER/SYNC",
            "  ELR    = 0xfffff80386240550 (0x103cc8be550)",
            "  ESR    = 0x92000046 (EC=0x24(DABORT_LOWER))",
            "  FAR    = 0xfffffa012ba00000",
        ]

        self.assertEqual(_last_hex_field(lines, r"Unmapped IPA\s+0x([0-9a-f]+)"), 0x1800000)
        self.assertEqual(_last_hex_field(lines, r"\bESR\s*=\s*0x([0-9a-f]+)"), 0x92000046)
        self.assertEqual(
            _last_hex_field(lines, r"\[cpu([0-9a-f]+)\]\s+Guest exception"), 1
        )

    def test_guest_exception_artifact_names_memory_translation_violation(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            log = root / "boot.log"
            log.write_text(
                "TTY> HV: Unmapped IPA 0x1800000\n"
                "[cpu1] Guest exception: EXCEPTION_LOWER/SYNC\n"
                "  ELR    = 0xfffff80386240550\n"
                "  ESR    = 0x92000046\n"
                "  FAR    = 0xfffffa012ba00000\n",
                encoding="utf-8",
            )
            service = AuroraService.__new__(AuroraService)
            service.config = SimpleNamespace(state_dir=root)
            service.events = Mock()
            service.windows = Mock()
            service.windows.diagnose.return_value = {"value": {}}
            service._fault_lock = threading.Lock()
            service._fault_runs = set()

            service._collect_fault_evidence(
                "guest-exception", {"pid": 43, "log": str(log)}
            )

            artifact = next((root / "logs").glob("fault-guest-exception-*.json"))
            evidence = json.loads(artifact.read_text(encoding="utf-8"))
            self.assertEqual(
                evidence["exception"]["classification"],
                "memory-translation-violation",
            )
            self.assertEqual(evidence["exception"]["ipa"], 0x1800000)
            self.assertEqual(evidence["exception"]["cpu"], 1)

    def service(self):
        service = AuroraService.__new__(AuroraService)
        service.boot = Mock()
        service.boot.status.return_value = {
            "state": "paused", "outcome": "unexpected-reset"
        }
        service.hv = Mock()
        service.hv.reboot.return_value = {"state": "rebooting"}
        service.m1n1 = Mock()
        service.m1n1.wait_connected.return_value = {"state": "connected"}
        service.vdm = Mock()
        service.vdm.status.return_value = {"installed": False}
        service.events = Mock()
        return service

    def test_paused_guest_uses_normal_hv_recovery_without_vdm(self):
        service = self.service()

        service._recover_paused_guest_for_boot()

        service.hv.reboot.assert_called_once_with()
        service.boot.wait_finished.assert_called_once_with(5)
        service.m1n1.wait_connected.assert_called_once_with(5)
        service.m1n1.probe.assert_called_once_with()
        service.vdm.request.assert_not_called()

    def test_integrated_vdm_is_internal_fallback_only(self):
        service = self.service()
        service.hv.reboot.side_effect = RuntimeError("proxy lost")
        service.vdm.status.return_value = {
            "installed": True, "backend": "integrated"
        }

        service._recover_paused_guest_for_boot()

        service.vdm.request.assert_called_once_with("recover-reboot")
        service.m1n1.wait_connected.assert_called_once_with(5)
        service.m1n1.probe.assert_called_once_with()

    def test_legacy_vdm_fallback_remains_normal_reboot_only(self):
        service = self.service()
        service.hv.reboot.side_effect = RuntimeError("proxy lost")
        service.vdm.status.return_value = {
            "installed": True, "backend": "legacy-migration"
        }

        service._recover_paused_guest_for_boot()

        service.vdm.request.assert_called_once_with("reboot")
        service.m1n1.probe.assert_called_once_with()

    def test_missing_integrated_vdm_reports_abg_recovery_failure(self):
        service = self.service()
        service.hv.reboot.side_effect = RuntimeError("proxy lost")

        with self.assertRaisesRegex(RuntimeError, "integrated VDM helper"):
            service._recover_paused_guest_for_boot()

    def test_unresponsive_idle_proxy_recovers_through_abg_vdm(self):
        service = AuroraService.__new__(AuroraService)
        service.m1n1 = Mock()
        service.m1n1.status.return_value = {
            "state": "disconnected",
            "device_present": True,
            "external_owners": [],
            "last_error": "UartTimeout: Expected 1 bytes, got 0 bytes",
        }
        service.m1n1.wait_connected.return_value = {"state": "connected"}
        service.vdm = Mock()
        service.vdm.status.return_value = {
            "installed": True, "backend": "integrated"
        }
        service.vdm.request.return_value = {
            "command": "recover-reboot", "backend": "integrated"
        }
        service.events = Mock()

        service._ensure_resident_proxy_for_boot()

        service.vdm.request.assert_called_once_with("recover-reboot")
        service.m1n1.wait_connected.assert_called_once_with(5)
        service.m1n1.probe.assert_called_once_with()
        self.assertEqual(
            [call.args[0] for call in service.events.publish.call_args_list],
            ["boot.recovery.vdm", "boot.recovery.completed"],
        )

    def test_unresponsive_proxy_uses_second_bounded_vdm_cycle(self):
        service = AuroraService.__new__(AuroraService)
        service.m1n1 = Mock()
        service.m1n1.status.side_effect = [
            {
                "state": "disconnected",
                "external_owners": [],
                "last_error": "UartTimeout: Expected 1 bytes, got 0 bytes",
            },
            {
                "state": "disconnected",
                "external_owners": [],
                "last_error": "UartTimeout: Expected 1 bytes, got 0 bytes",
            },
        ]
        service.m1n1.wait_connected.side_effect = [
            TimeoutError("m1n1 did not reconnect within 5s"),
            TimeoutError("m1n1 did not reconnect within 5s"),
            TimeoutError("m1n1 did not reconnect within 5s"),
            {"state": "connected"},
        ]
        service.m1n1.probe.return_value = {"state": "connected"}
        service.vdm = Mock()
        service.vdm.status.return_value = {
            "installed": True, "backend": "integrated"
        }
        service.vdm.request.side_effect = [
            {"command": "recover-reboot", "cycle": 1},
            {"command": "reboot", "cycle": 2},
        ]
        service.events = Mock()

        service._ensure_resident_proxy_for_boot()

        self.assertEqual(service.vdm.request.call_count, 2)
        service.m1n1.probe.assert_called_once_with()
        self.assertEqual(
            [call.args for call in service.m1n1.wait_connected.call_args_list],
            [(5,), (5,), (5,), (5,)],
        )
        self.assertEqual(
            [call.args[0] for call in service.vdm.request.call_args_list],
            ["recover-reboot", "reboot"],
        )
        self.assertEqual(
            [call.args[0] for call in service.events.publish.call_args_list],
            [
                "boot.recovery.vdm",
                "boot.recovery.vdm-retry",
                "boot.recovery.vdm",
                "boot.recovery.completed",
            ],
        )
        completed = service.events.publish.call_args_list[-1].args[1]
        self.assertEqual(completed["attempt"], 2)
        self.assertEqual(len(completed["vdm_attempts"]), 2)

    def test_unresponsive_proxy_recovery_is_terminal_after_two_cycles(self):
        service = AuroraService.__new__(AuroraService)
        service.m1n1 = Mock()
        service.m1n1.status.return_value = {
            "state": "disconnected",
            "external_owners": [],
            "last_error": "UartTimeout",
        }
        service.m1n1.wait_connected.side_effect = TimeoutError("no protocol")
        service.vdm = Mock()
        service.vdm.status.return_value = {
            "installed": True, "backend": "integrated"
        }
        service.vdm.request.return_value = {"command": "reboot"}
        service.events = Mock()

        with self.assertRaisesRegex(
            RuntimeError, "after 2 bounded VDM recovery attempts"
        ):
            service._ensure_resident_proxy_for_boot()

        self.assertEqual(service.vdm.request.call_count, 2)
        self.assertEqual(service.m1n1.wait_connected.call_count, 6)

    def test_connected_resident_proxy_never_uses_vdm(self):
        service = AuroraService.__new__(AuroraService)
        service.m1n1 = Mock()
        service.m1n1.status.return_value = {"state": "connected"}
        service.m1n1.probe.return_value = {"state": "connected"}
        service.vdm = Mock()

        service._ensure_resident_proxy_for_boot()

        service.m1n1.probe.assert_called_once_with()
        service.vdm.assert_not_called()

    def test_idle_stale_suspension_resumes_without_vdm_reboot(self):
        service = AuroraService.__new__(AuroraService)
        service.m1n1 = Mock()
        service.m1n1.status.return_value = {
            "state": "suspended", "external_owners": [],
            "last_error": None,
        }
        service.m1n1.wait_connected.return_value = {"state": "connected"}
        service.m1n1.probe.return_value = {"state": "connected"}
        service.boot = Mock()
        service.boot.status.return_value = {"state": "finished"}
        service.vdm = Mock()
        service.events = Mock()

        service._ensure_resident_proxy_for_boot()

        service.m1n1.resume.assert_called_once_with()
        service.m1n1.wait_connected.assert_called_once_with(5)
        service.m1n1.probe.assert_called_once_with()
        service.vdm.assert_not_called()

    def test_stale_cached_connection_is_not_accepted_as_boot_ready(self):
        service = AuroraService.__new__(AuroraService)
        service.m1n1 = Mock()
        service.m1n1.status.side_effect = [
            {"state": "connected", "connected_at": 10},
            {
                "state": "disconnected", "external_owners": [],
                "last_error": "UartTimeout",
            },
        ]
        service.m1n1.probe.side_effect = [
            RuntimeError("stale descriptor"),
            {"state": "connected"},
        ]
        service.m1n1.wait_connected.return_value = {"state": "connected"}
        service.vdm = Mock()
        service.vdm.status.return_value = {
            "installed": True, "backend": "integrated"
        }
        service.vdm.request.return_value = {"command": "reboot"}
        service.events = Mock()

        service._ensure_resident_proxy_for_boot()

        self.assertEqual(service.m1n1.probe.call_count, 2)
        service.vdm.request.assert_called_once_with("recover-reboot")
        self.assertEqual(
            [call.args[0] for call in service.events.publish.call_args_list],
            [
                "boot.recovery.protocol-stale",
                "boot.recovery.vdm",
                "boot.recovery.completed",
            ],
        )

    def test_newly_connected_endpoint_must_pass_protocol_probe(self):
        service = AuroraService.__new__(AuroraService)
        service.m1n1 = Mock()
        service.m1n1.status.side_effect = [
            {
                "state": "disconnected", "external_owners": [],
                "last_error": None,
            },
            {
                "state": "disconnected", "external_owners": [],
                "last_error": "UartTimeout",
            },
        ]
        service.m1n1.wait_connected.side_effect = [
            {"state": "connected"},
            {"state": "connected"},
        ]
        service.m1n1.probe.side_effect = [
            RuntimeError("new node not framed yet"),
            {"state": "connected"},
        ]
        service.vdm = Mock()
        service.vdm.status.return_value = {
            "installed": True, "backend": "integrated"
        }
        service.vdm.request.return_value = {"command": "reboot"}
        service.events = Mock()

        service._ensure_resident_proxy_for_boot()

        self.assertEqual(
            [call.args for call in service.m1n1.wait_connected.call_args_list],
            [(5,), (5,)],
        )
        self.assertEqual(service.m1n1.probe.call_count, 2)
        service.vdm.request.assert_called_once_with("recover-reboot")

    def test_vdm_finalization_error_is_nonfatal_when_m1n1_reconnects(self):
        service = AuroraService.__new__(AuroraService)
        service.m1n1 = Mock()
        service.m1n1.status.return_value = {
            "state": "disconnected",
            "external_owners": [],
            "last_error": "UartTimeout",
        }
        service.m1n1.wait_connected.return_value = {"state": "connected"}
        service.m1n1.probe.return_value = {"state": "connected"}
        service.vdm = Mock()
        service.vdm.status.return_value = {
            "installed": True, "backend": "integrated"
        }
        service.vdm.request.side_effect = RuntimeError(
            "macvdmtool exited with status 1: exiting DBMa mode failed"
        )
        service.events = Mock()

        service._ensure_resident_proxy_for_boot()

        service.m1n1.wait_connected.assert_called_once_with(5)
        calls = service.events.publish.call_args_list
        self.assertEqual(
            [call.args[0] for call in calls],
            [
                "boot.recovery.vdm",
                "boot.recovery.vdm-warning",
                "boot.recovery.completed",
            ],
        )
        self.assertEqual(calls[-1].args[1]["m1n1"], {"state": "connected"})

    def test_hv_call_resumes_guest_only_when_it_was_running(self):
        service = AuroraService.__new__(AuroraService)
        service.hv = Mock()
        service.hv.status.return_value = {"state": "running"}
        service.hv.call.return_value = {"value": {"ok": True}}

        result = service.dispatch(
            "hv.call", {"scope": "storage", "method": "status"}
        )

        self.assertEqual(result, {"value": {"ok": True}})
        service.hv.continue_guest.assert_called_once_with()

    def test_hv_call_preserves_an_existing_fault_pause(self):
        service = AuroraService.__new__(AuroraService)
        service.hv = Mock()
        service.hv.status.return_value = {"state": "paused"}
        service.hv.call.return_value = {"value": {"ok": True}}

        service.dispatch("hv.call", {"scope": "storage", "method": "status"})

        service.hv.continue_guest.assert_not_called()

    def test_prepare_preserves_right_usb3_isolation_for_validation(self):
        service = AuroraService.__new__(AuroraService)
        service.mu = Mock()
        service.mu.ensure.return_value = {
            "reused": True,
            "artifact": {"path": "/tmp/mu"},
        }
        service.m1n1_builder = Mock()
        service.m1n1_builder.ensure.return_value = {
            "reused": True,
            "artifact": {"path": "/tmp/m1n1"},
        }
        service.boot = Mock()
        service.boot.validate.return_value = {"valid": True}
        service.events = Mock()

        service._prepare_boot(
            "ans-gpu-wireless", usb3_right=False, usb3_left=True
        )

        # `usb4_left` is forwarded unconditionally: the dual-port profile is
        # selected by the *value*, so a call site that omitted the parameter
        # would silently drop the feature rather than fail.  Validation must
        # see the same three port decisions the launcher environment will.
        service.boot.validate.assert_called_once_with(
            "ans-gpu-wireless",
            m1n1_artifacts=Path("/tmp/m1n1"),
            mu_artifacts=Path("/tmp/mu"),
            usb3_right=False,
            usb3_left=True,
            usb4_left=False,
            gpu_initdata=False,
        )

    def test_the_default_boot_path_resolves_a_profile(self):
        """Regression: `_safe_profile` forwards `usb4_left` to a real
        `MuBuilder`, so a signature that does not accept it makes every
        `boot.validate/prepare/start/run` and `mu.build` without an explicit
        `--profile` raise TypeError -- at RPC time, not at import time."""
        service = AuroraService.__new__(AuroraService)
        service.mu = MuBuilder(Config.defaults())

        self.assertEqual(service._safe_profile({}), "internal-storage")
        self.assertEqual(
            service._safe_profile({"usb4_left": True}), "internal-storage"
        )
        # Mu v1 derives the USB3 mask from xhc2 only (0x4 visible, 0x2
        # hidden); left-only USB3 therefore requires hidden XHC2.
        with self.assertRaisesRegex(ValueError, "dual-port 0x6"):
            service._safe_profile({"usb3_left": True})
        self.assertEqual(
            service._safe_profile({"usb3_left": True, "xhc2": False}),
            "ans-gpu-wireless-no-xhc2",
        )

    def test_prepare_forwards_the_left_usb4_profile_to_validation(self):
        service = AuroraService.__new__(AuroraService)
        service.mu = Mock()
        service.mu.ensure.return_value = {
            "reused": True, "artifact": {"path": "/tmp/mu"},
        }
        service.m1n1_builder = Mock()
        service.m1n1_builder.ensure.return_value = {
            "reused": True, "artifact": {"path": "/tmp/m1n1"},
        }
        service.boot = Mock()
        service.boot.validate.return_value = {"valid": True}
        service.events = Mock()

        service._prepare_boot("ans-gpu-wireless", usb4_left=True)

        self.assertIs(
            service.boot.validate.call_args.kwargs["usb4_left"], True
        )

    def test_prepare_forwards_gpu_initdata_to_validation(self):
        service = AuroraService.__new__(AuroraService)
        service.mu = Mock()
        service.mu.ensure.return_value = {
            "reused": True, "artifact": {"path": "/tmp/mu"},
        }
        service.m1n1_builder = Mock()
        service.m1n1_builder.ensure.return_value = {
            "reused": True, "artifact": {"path": "/tmp/m1n1"},
        }
        service.boot = Mock()
        service.boot.validate.return_value = {"valid": True}
        service.events = Mock()

        service._prepare_boot("internal-storage", gpu_initdata=True)

        self.assertIs(
            service.boot.validate.call_args.kwargs["gpu_initdata"], True
        )


if __name__ == "__main__":
    unittest.main()
