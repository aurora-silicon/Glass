# SPDX-License-Identifier: MIT
"""Host tests for the Windows launcher's opt-in TPM handoff wiring."""

import os
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
LAUNCHER = ROOT / "targets" / "j414s" / "launch-windows.sh"


class WindowsTpmLauncherTests(unittest.TestCase):
    def setUp(self):
        self.source = LAUNCHER.read_text(encoding="utf-8")

    def _fake_m1n1(self, flags):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        tool = Path(temp.name) / "proxyclient" / "tools" / "run_guest.py"
        tool.parent.mkdir(parents=True)
        tool.write_text("# " + " ".join(flags) + "\n", encoding="utf-8")
        return Path(temp.name)

    def _run_launcher(self, m1n1_dir, **env_overrides):
        env = os.environ.copy()
        for key in ("AURORADBG_TPM", "AURORADBG_TPM_PROFILE", "AURORADBG_TPM_CREATE"):
            env.pop(key, None)
        env["M1N1_DIR"] = str(m1n1_dir)
        env.update(env_overrides)
        return subprocess.run(
            ["bash", str(LAUNCHER), "--validate-only"],
            env=env,
            text=True,
            capture_output=True,
        )

    def test_launcher_tpm_is_off_by_default_without_m1n1_tpm_support(self):
        m1n1 = self._fake_m1n1([])
        result = self._run_launcher(m1n1)
        self.assertEqual(result.returncode, 2)
        self.assertIn("Missing required --m1n1-artifacts", result.stderr)
        self.assertNotIn("TPM handoff support", result.stderr)

    def test_launcher_enabled_tpm_requires_profile_and_supported_run_guest(self):
        m1n1 = self._fake_m1n1([])
        missing_profile = self._run_launcher(m1n1, AURORADBG_TPM="1")
        self.assertEqual(missing_profile.returncode, 2)
        self.assertIn("AURORADBG_TPM=1 requires AURORADBG_TPM_PROFILE",
                      missing_profile.stderr)

        create_without_profile = self._run_launcher(
            m1n1, AURORADBG_TPM="1", AURORADBG_TPM_CREATE="1")
        self.assertEqual(create_without_profile.returncode, 2)
        self.assertIn("AURORADBG_TPM_CREATE=1 requires AURORADBG_TPM_PROFILE",
                      create_without_profile.stderr)

        unsupported = self._run_launcher(
            m1n1, AURORADBG_TPM="1", AURORADBG_TPM_PROFILE="/tmp/tpm-profile")
        self.assertEqual(unsupported.returncode, 1)
        self.assertIn("m1n1 run_guest.py has no TPM handoff support",
                      unsupported.stderr)

        supported_m1n1 = self._fake_m1n1(
            ["--attach-tpm", "--tpm-profile", "--tpm-create"])
        supported = self._run_launcher(
            supported_m1n1,
            AURORADBG_TPM="1",
            AURORADBG_TPM_PROFILE="/tmp/tpm-profile",
            AURORADBG_TPM_CREATE="1",
        )
        self.assertEqual(supported.returncode, 2)
        self.assertIn("Missing required --m1n1-artifacts", supported.stderr)
        self.assertNotIn("TPM handoff support", supported.stderr)

    def test_launcher_rejects_tpm_settings_without_explicit_switch(self):
        m1n1 = self._fake_m1n1(["--attach-tpm", "--tpm-profile", "--tpm-create"])
        profile_only = self._run_launcher(
            m1n1, AURORADBG_TPM_PROFILE="/tmp/tpm-profile")
        self.assertEqual(profile_only.returncode, 2)
        self.assertIn("AURORADBG_TPM_PROFILE requires AURORADBG_TPM=1",
                      profile_only.stderr)

        create_only = self._run_launcher(m1n1, AURORADBG_TPM_CREATE="1")
        self.assertEqual(create_only.returncode, 2)
        self.assertIn("AURORADBG_TPM_CREATE=1 requires AURORADBG_TPM=1",
                      create_only.stderr)

        bad_switch = self._run_launcher(m1n1, AURORADBG_TPM="yes")
        self.assertEqual(bad_switch.returncode, 2)
        self.assertIn("AURORADBG_TPM must be 0 or 1", bad_switch.stderr)

        bad_create = self._run_launcher(m1n1, AURORADBG_TPM_CREATE="yes")
        self.assertEqual(bad_create.returncode, 2)
        self.assertIn("AURORADBG_TPM_CREATE must be 0 or 1", bad_create.stderr)

    def test_launcher_passes_tpm_flags_only_under_the_opt_in_switch(self):
        gate = self.source.index(
            'if [[ "$TPM_ENABLED" == "1" ]]; then\n'
            '    RUN_GUEST_ARGS+=(--attach-tpm --tpm-profile "$TPM_PROFILE")'
        )
        create = self.source.index('if [[ "$TPM_CREATE" == "1" ]]; then', gate)
        create_arg = self.source.index("RUN_GUEST_ARGS+=(--tpm-create)", create)
        invoke = self.source.index('"$PYTHON" proxyclient/tools/run_guest.py',
                                   create_arg)
        self.assertLess(gate, create)
        self.assertLess(create, create_arg)
        self.assertLess(create_arg, invoke)
        self.assertEqual(
            self.source.count(
                'RUN_GUEST_ARGS+=(--attach-tpm --tpm-profile "$TPM_PROFILE")'
            ),
            1,
        )
        self.assertIn('TPM_PROFILE="$PWD/$TPM_PROFILE"', self.source)
        self.assertIn("--abort-on-script-error", self.source)

    def test_launcher_uses_the_same_run_guest_tool_for_ramdisk_and_normal_boot(self):
        self.assertEqual(
            self.source.count(
                'RUN_GUEST_TOOL="$M1N1_DIR/proxyclient/tools/run_guest.py"'
            ),
            1,
        )
        # The final invocation stays literal: test_mu pins it after the
        # backing-pool block. It runs with M1N1_DIR as the working directory.
        self.assertEqual(
            self.source.count(
                '"$PYTHON" proxyclient/tools/run_guest.py \\'
            ),
            2,
        )

    def test_launcher_script_syntax(self):
        subprocess.run(["bash", "-n", str(LAUNCHER)], check=True)


if __name__ == "__main__":
    unittest.main()
