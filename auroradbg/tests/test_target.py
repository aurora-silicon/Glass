# SPDX-License-Identifier: MIT
import json
import tempfile
import unittest
from pathlib import Path

from auroradbg.config import Config
from auroradbg.target import TargetSpec


class TargetSpecTests(unittest.TestCase):
    def test_v2_target_loads_without_j414_conventions(self):
        with tempfile.TemporaryDirectory() as temporary:
            workspace = Path(temporary)
            manifest = workspace / "AuroraSilicon/targets/machine-a/target.json"
            manifest.parent.mkdir(parents=True)
            manifest.write_text(
                json.dumps({
                    "schema": "aurora.target.v2",
                    "name": "machine-a",
                    "description": "Synthetic target",
                    "boot_runner": "targets/machine-a/launch.sh",
                    "mu_build_script": "Tools/mu-build",
                    "mu_firmware_name": "MACHINE-A_EFI.fd",
                    "m1n1_build_script": "tools/build-windows-unified.py",
                    "mu_output": "build/machine-a",
                    "m1n1_output": "build/m1n1-machine-a",
                    "default_profile": "baseline",
                    "required_features": ["native-aic"],
                    "hardware": {
                        "usb": {
                            "left_port": 4,
                            "right_port": 7,
                            "xhci_aliases": [{
                                "label": "boot",
                                "guest": "0x1000",
                                "physical": "0x2000",
                                "size": "0x100",
                            }],
                            "mtp_staging_alias": {
                                "guest": "0x3000",
                                "physical": "0x4000",
                                "size": "0x200",
                            },
                        },
                        "usb4": {
                            "ports": [4, 7],
                            "down_adapter": 9,
                            "lane_adapters": [5, 6],
                        },
                    },
                }) + "\n",
                encoding="utf-8",
            )

            target = TargetSpec.load(
                Config.defaults(target="machine-a", workspace=workspace)
            )

        self.assertEqual(target.name, "machine-a")
        self.assertEqual((target.usb_left_port, target.usb_right_port), (4, 7))
        self.assertEqual(target.usb_xhci_aliases, (("boot", 0x1000, 0x2000, 0x100),))
        self.assertEqual(target.mtp_staging_alias, (0x3000, 0x4000, 0x200))
        self.assertEqual(target.usb4_down_adapter, 9)
        self.assertEqual(target.usb4_lane_adapters, (5, 6))
        self.assertEqual(target.usb4_ports, (4, 7))
        self.assertEqual(target.m1n1_build_script.name, "build-windows-unified.py")
        self.assertEqual(target.mu_build_script.name, "mu-build")
        self.assertEqual(target.mu_firmware_name, "MACHINE-A_EFI.fd")
        self.assertFalse(hasattr(target, "mu_profile_manifest"))
        self.assertFalse(hasattr(target, "mu_firmware"))


if __name__ == "__main__":
    unittest.main()
