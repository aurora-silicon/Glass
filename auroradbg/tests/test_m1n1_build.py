# SPDX-License-Identifier: MIT
import hashlib
import json
import subprocess
import tempfile
import unittest
from pathlib import Path

from auroradbg.config import Config
from auroradbg.m1n1_build import M1N1Builder
from auroradbg.source_state import SourceState
from unittest.mock import patch


class M1N1BuildTests(unittest.TestCase):
    def test_ensure_reuses_artifact_when_source_is_unchanged(self):
        builder = M1N1Builder(Config.defaults())
        artifact = {"ready": True, "source": {"clean": True}}
        with patch("auroradbg.m1n1_build.git_source_state", return_value=SourceState(
            "fingerprint", True, 0
        )), patch.object(builder, "artifact", return_value=artifact), patch.object(
            builder, "build"
        ) as build:
            result = builder.ensure()
        self.assertTrue(result["reused"])
        build.assert_not_called()

    def test_ensure_preserves_no_init_when_a_rebuild_is_needed(self):
        builder = M1N1Builder(Config.defaults())
        with patch(
            "auroradbg.m1n1_build.git_source_state",
            return_value=SourceState("changed", False, 1),
        ), patch.object(
            builder, "artifact", return_value={
                "ready": True, "source": {"fingerprint": "old"},
            }
        ), patch.object(
            builder, "build", return_value={"reused": False}
        ) as build:
            builder.ensure(initialize=False)
        build.assert_called_once_with(jobs=None, initialize=False)

    def test_artifact_verifies_current_head_and_hashes(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            m1n1 = root / "m1n1"
            drivers = root / "drivers"
            m1n1.mkdir()
            subprocess.run(["git", "init", "-q", "-b", "staging"], cwd=m1n1, check=True)
            subprocess.run(["git", "config", "user.email", "test@example.invalid"], cwd=m1n1, check=True)
            subprocess.run(["git", "config", "user.name", "Test"], cwd=m1n1, check=True)
            (m1n1 / "tracked").write_text("source", encoding="utf-8")
            subprocess.run(["git", "add", "tracked"], cwd=m1n1, check=True)
            subprocess.run(["git", "commit", "-q", "-m", "source"], cwd=m1n1, check=True)
            commit = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=m1n1, text=True).strip()
            source = SourceState("f" * 64, True, 0)
            artifacts = (
                drivers / "build" / "m1n1-unified" / commit /
                source.fingerprint / "artifacts"
            )
            artifacts.mkdir(parents=True)
            files = {}
            for name in ("m1n1.macho", "m1n1.elf", "m1n1.bin"):
                payload = name.encode()
                (artifacts / name).write_bytes(payload)
                files[name] = {"size": len(payload), "sha256": hashlib.sha256(payload).hexdigest()}
            (artifacts / "manifest.json").write_text(json.dumps({
                "schema": "ntasi.j414s.m1n1-unified.v1",
                "source": {
                    "branch": "staging", "commit": commit,
                    "fingerprint": source.fingerprint,
                },
                "files": files,
            }), encoding="utf-8")
            config = Config.defaults()
            config.m1n1 = m1n1
            config.drivers = drivers
            target = drivers / "targets" / "j414s" / "target.json"
            target.parent.mkdir(parents=True)
            target.write_text(json.dumps({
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
            with patch(
                "auroradbg.m1n1_build.git_source_state", return_value=source,
            ):
                result = M1N1Builder(config).artifact()
            self.assertTrue(result["ready"])
            self.assertEqual(result["commit"], commit)

    def test_dirty_source_variants_have_distinct_artifact_paths(self):
        builder = M1N1Builder(Config.defaults())
        commit = "a" * 40
        first = SourceState("1" * 64, False, 1)
        second = SourceState("2" * 64, False, 1)
        with patch.object(builder, "_git", return_value=commit):
            with patch("auroradbg.m1n1_build.git_source_state", return_value=first):
                first_path = builder.artifact()["path"]
            with patch("auroradbg.m1n1_build.git_source_state", return_value=second):
                second_path = builder.artifact()["path"]
        self.assertNotEqual(first_path, second_path)
        self.assertIn(first.fingerprint, first_path)
        self.assertIn(second.fingerprint, second_path)


if __name__ == "__main__":
    unittest.main()
