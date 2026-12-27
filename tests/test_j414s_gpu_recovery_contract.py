#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Execute the portable AGX recovery, carveout, and cmdstream suites."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


REPO = Path(__file__).resolve().parents[1]
CORES = REPO / "drivers" / "AppleAgxWddm" / "legacy-cores"


class HostTestExecutionTests(unittest.TestCase):
    """Run the C suites when a host compiler is available."""

    def _run_suite(self, core, sources, extra_cflags=()):
        compiler = shutil.which("cc") or shutil.which("clang")
        if compiler is None:
            self.skipTest("no C compiler available")
        core_dir = CORES / core
        with tempfile.TemporaryDirectory() as tmpdir:
            binary = Path(tmpdir) / f"test_{core}"
            cmd = [
                compiler,
                "-std=c11",
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-Wpedantic",
                *extra_cflags,
                "-I",
                str(core_dir),
                *[str(core_dir / src) for src in sources],
                "-o",
                str(binary),
            ]
            build = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(
                build.returncode,
                0,
                f"{core} host test build failed:\n{build.stdout}\n{build.stderr}",
            )
            result = subprocess.run(
                [str(binary)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(
                result.returncode,
                0,
                f"{core} host tests failed:\n{result.stdout}\n{result.stderr}",
            )
            return result.stdout

    def test_recovery_core_host_tests_pass(self):
        out = self._run_suite(
            "agx-recovery-core",
            ["agx_recovery.c", "test_agx_recovery.c"],
            extra_cflags=("-Wconversion",),
        )
        self.assertIn("passed", out)

    def test_carveout_core_host_tests_pass(self):
        out = self._run_suite(
            "agx-carveout-core",
            ["agx_carveout.c", "test_agx_carveout.c"],
            extra_cflags=("-Wconversion",),
        )
        self.assertIn("passed", out)

    def test_cmdstream_core_host_tests_pass(self):
        out = self._run_suite(
            "agx-cmdstream-core",
            [
                "agx_submission_materialize.c",
                "agx_submission_bindings.c",
                "agx_submission_memory.c",
                "agx_submit_plan.c",
                "agx_compute_work.c",
                "agx_render_work.c",
                "agx_cmdstream.c",
                "agx_event_backing.c",
                "test_agx_submission_materialize.c",
            ],
        )
        self.assertIn("passed", out)


if __name__ == "__main__":
    unittest.main()
