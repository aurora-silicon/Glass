# SPDX-License-Identifier: MIT
import unittest
from contextlib import redirect_stderr
from io import StringIO
from unittest.mock import Mock, patch

from auroradbg.cli import (
    _boot_exit_code,
    _log_line,
    _plain_command_output,
    build_parser,
    execute,
    main,
)


class CliDefaultsTests(unittest.TestCase):
    def test_mu_build_needs_no_profile_or_backend(self):
        args = build_parser().parse_args(["mu", "build"])
        self.assertFalse(args.no_ans)
        self.assertFalse(args.no_wireless)
        self.assertFalse(args.no_xhc2)
        self.assertFalse(args.force_build)

    def test_standalone_mu_build_is_incremental_unless_forced(self):
        client = Mock()
        with patch(
            "auroradbg.cli._request_with_progress", return_value={"reused": True}
        ) as request:
            execute(build_parser().parse_args(["mu", "build"]), client)
        self.assertFalse(request.call_args.args[2]["force_build"])

        with patch(
            "auroradbg.cli._request_with_progress", return_value={"reused": False}
        ) as request:
            execute(build_parser().parse_args([
                "mu", "build", "--force-build"
            ]), client)
        self.assertTrue(request.call_args.args[2]["force_build"])

    def test_standalone_m1n1_build_is_incremental_unless_forced(self):
        client = Mock()
        client.request.return_value = {"reused": True}
        execute(build_parser().parse_args([
            "m1n1", "build", "--no-init"
        ]), client)
        _, params = client.request.call_args.args
        self.assertFalse(params["force_build"])
        self.assertFalse(params["initialize"])

        execute(build_parser().parse_args([
            "m1n1", "build", "--force-build"
        ]), client)
        _, params = client.request.call_args.args
        self.assertTrue(params["force_build"])

    def test_boot_run_uses_feature_opt_outs(self):
        args = build_parser().parse_args(["boot", "run", "--no-ans", "--no-wireless", "--no-xhc2"])
        self.assertTrue(args.no_ans)
        self.assertTrue(args.no_wireless)
        self.assertTrue(args.no_xhc2)
        self.assertFalse(hasattr(args, "build"))

    def test_explicit_internal_storage_profile_reaches_service(self):
        args = build_parser().parse_args([
            "boot", "validate", "--profile", "internal-storage"
        ])
        client = Mock()
        client.request.return_value = {"valid": True}

        execute(args, client)

        _, params = client.request.call_args.args
        self.assertEqual(params["profile"], "internal-storage")

    def test_boot_windows_rebuild_is_explicit(self):
        normal = build_parser().parse_args(["boot", "windows"])
        forced = build_parser().parse_args(["boot", "windows", "--force-build"])
        self.assertFalse(normal.force_build)
        self.assertTrue(forced.force_build)

    def test_boot_can_isolate_right_usb3_without_hiding_xhc2(self):
        args = build_parser().parse_args(["boot", "windows", "--no-usb3-right"])
        self.assertTrue(args.no_usb3_right)
        self.assertFalse(args.no_xhc2)

    def test_boot_exposes_left_usb3_as_explicit_opt_in(self):
        normal = build_parser().parse_args(["boot", "windows", "--no-xhc2"])
        enabled = build_parser().parse_args([
            "boot", "run", "--no-xhc2", "--usb3-left"
        ])
        self.assertFalse(normal.usb3_left)
        self.assertTrue(enabled.usb3_left)

        client = Mock()
        with patch(
            "auroradbg.cli._request_with_progress",
            return_value={"prepared": True},
        ) as request:
            result = execute(enabled, client)
        self.assertEqual(result, {"prepared": True})
        method, params = request.call_args.args[1:3]
        self.assertEqual(method, "boot.run")
        self.assertTrue(params["usb3_left"])
        self.assertFalse(params["xhc2"])
        self.assertFalse(params["usb3_right"])

    def test_boot_gpu_initdata_opt_in_reaches_rpc(self):
        args = build_parser().parse_args([
            "boot", "start", "--profile", "internal-storage",
            "--gpu-initdata",
        ])
        client = Mock()
        client.request.return_value = {"state": "running"}

        execute(args, client)

        method, params = client.request.call_args.args
        self.assertEqual(method, "boot.start")
        self.assertTrue(params["gpu_initdata"])

    def test_boot_gpu_initdata_defaults_on(self):
        args = build_parser().parse_args([
            "boot", "validate", "--profile", "internal-storage",
        ])
        client = Mock()
        client.request.return_value = {"valid": True}

        execute(args, client)

        _, params = client.request.call_args.args
        self.assertTrue(params["gpu_initdata"])

    def test_hidden_xhc2_never_arms_right_usb3(self):
        args = build_parser().parse_args(["boot", "validate", "--no-xhc2"])
        client = Mock()
        client.request.return_value = {"valid": True}

        execute(args, client)

        _, params = client.request.call_args.args
        self.assertFalse(params["xhc2"])
        self.assertFalse(params["usb3_right"])

    def test_boot_tail_does_not_require_feature_flags(self):
        client = Mock()
        client.request.return_value = {"lines": ["ok"]}
        args = build_parser().parse_args(["boot", "tail", "--lines", "12"])

        self.assertEqual(execute(args, client), {"lines": ["ok"]})
        client.request.assert_called_once_with("boot.tail", {"lines": 12}, timeout=3)

    def test_hv_state_requests_all_cpu_symbolized_capture(self):
        client = Mock()
        client.request.return_value = {"value": {"cpus": []}}
        args = build_parser().parse_args([
            "hv", "state", "--all", "--symbols", "--max-frames", "32",
            "--timeout", "240",
        ])

        self.assertEqual(execute(args, client), {"value": {"cpus": []}})
        client.request.assert_called_once_with(
            "hv.call",
            {
                "scope": "debug",
                "method": "win_cpu_states",
                "args": [True, 32],
                "timeout": 240.0,
            },
            timeout=240.0,
        )

    def test_boot_exact_artifact_paths_are_rpc_strings(self):
        client = Mock()
        client.request.return_value = {"valid": True}
        args = build_parser().parse_args([
            "boot", "validate", "--profile", "internal-storage",
            "--m1n1-artifacts", "/sealed/m1n1/artifacts",
            "--mu-artifacts", "/sealed/mu/artifacts",
        ])

        execute(args, client)

        _, params = client.request.call_args.args
        self.assertEqual(params["m1n1_artifacts"], "/sealed/m1n1/artifacts")
        self.assertEqual(params["mu_artifacts"], "/sealed/mu/artifacts")

    def test_boot_gpu_initdata_opt_out_reaches_rpc(self):
        args = build_parser().parse_args([
            "boot", "run", "--no-gpu-initdata",
        ])
        client = Mock()
        with patch(
            "auroradbg.cli._request_with_progress",
            return_value={"prepared": True},
        ) as request:
            execute(args, client)

        method, params = request.call_args.args[1:3]
        self.assertEqual(method, "boot.run")
        self.assertFalse(params["gpu_initdata"])

    def test_vdm_exposes_only_plain_normal_reboot(self):
        args = build_parser().parse_args(["vdm", "reboot"])
        client = Mock()
        client.request.return_value = {"command": "reboot"}
        self.assertEqual(execute(args, client), {"command": "reboot"})
        client.request.assert_called_once_with(
            "vdm.request", {"command": "reboot"}
        )
        for mode in ("serial", "debugusb", "recovery"):
            with self.subTest(mode=mode), redirect_stderr(StringIO()), self.assertRaises(SystemExit):
                build_parser().parse_args(["vdm", "reboot", mode])

    def test_windows_run_prints_real_normalized_lines(self):
        args = build_parser().parse_args(["windows", "run", "dir"])
        self.assertEqual(
            _plain_command_output(args, {"output": "EXIT=0\r\nfile.txt\r\n"}),
            "EXIT=0\nfile.txt\n",
        )

    def test_agent_update_defaults_to_managed_source(self):
        args = build_parser().parse_args(["windows", "agent-update"])
        client = Mock()
        client.request.return_value = {"version": "current"}

        self.assertEqual(execute(args, client), {"version": "current"})
        client.request.assert_called_once_with(
            "windows.agent.update",
            {"local": None},
            timeout=900,
        )

    def test_windows_shutdown_uses_live_lifecycle_progress(self):
        args = build_parser().parse_args(["windows", "shutdown"])
        client = Mock()
        with patch(
            "auroradbg.cli._request_with_lifecycle_progress",
            return_value={"recovery": {"completed": True}},
        ) as request:
            result = execute(args, client)
        self.assertTrue(result["recovery"]["completed"])
        request.assert_called_once_with(
            client, "windows.shutdown", {}, timeout=420,
        )

    def test_recovery_failures_are_visible_in_simple_log_output(self):
        self.assertIn("VDM helper warning", _log_line({
            "kind": "boot.recovery.vdm-warning",
            "data": {"warning": "helper exited after reboot"},
        }))
        self.assertIn("chainload failed", _log_line({
            "kind": "target.chainload.failed",
            "data": {"error": "proxy timeout"},
        }))

    def test_compact_windows_run_retains_structured_json(self):
        args = build_parser().parse_args(["--compact", "windows", "run", "dir"])
        self.assertIsNone(_plain_command_output(args, {"output": "EXIT=0\r\n"}))
        hv_args = build_parser().parse_args(["--compact", "hv", "state"])
        self.assertIsNone(_plain_command_output(hv_args, {"value": {"cpus": [{}]}}))
        rec_args = build_parser().parse_args([
            "--compact", "windows", "recovery-ping", "--key-file", "k",
        ])
        self.assertIsNone(_plain_command_output(rec_args, {"stdout": "ok", "stderr": ""}))

    def test_boot_exit_code_handles_string_outcome_without_crashing(self):
        self.assertEqual(_boot_exit_code({"outcome": "windows"}), 0)
        self.assertEqual(_boot_exit_code({"outcome": "launcher-exited"}), 2)

    def test_streaming_ctrl_c_exits_without_traceback(self):
        args = build_parser().parse_args(["events", "--follow"])
        client = Mock()
        client.request.side_effect = KeyboardInterrupt
        with (
            patch("auroradbg.cli.build_parser") as parser,
            patch("auroradbg.cli.Config.load"),
            patch("auroradbg.cli.Client", return_value=client),
        ):
            parser.return_value.parse_args.return_value = args
            self.assertEqual(main([]), 130)


if __name__ == "__main__":
    unittest.main()
