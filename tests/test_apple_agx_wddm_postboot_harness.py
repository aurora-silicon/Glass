#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host-only contracts for the current read-only post-boot harness."""

from __future__ import annotations

import json
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
PARSER = ROOT / "tools/internal/driver/parse-apple-agx-wddm-postboot.py"
DRIVER_STORE = (
    "C:\\Windows\\System32\\DriverStore\\FileRepository\\"
    "appleagxwddm.inf_arm64_235\\"
)


STATE = f"""\
STATE_DEVICE_COUNT=1
STATE_DEVICE_STATUS=OK
STATE_DEVICE_PROBLEM=0
STATE_DEVICE_VERSION=0.1.307.0
STATE_DEVICE_SERVICE=AppleAgxWddm
STATE_SERVICE_STATUS=Running
STATE_SYSTEM_DRIVER_STATUS=Running
STATE_UMD_COUNT=3
STATE_UMD_UNIQUE_COUNT=1
STATE_UMD_BASENAME=AuroraD3D11.dll
STATE_UMD_PATH={DRIVER_STORE}AuroraD3D11.dll
STATE_INSTALLED_DISPLAY_DRIVERS_OK=1
STATE_UMD_FILES_OK=1
STATE_VULKAN_PATH={DRIVER_STORE}asahi_d3dkmt_icd.json
STATE_VULKAN_MANIFEST_OK=1
STATE_VULKAN_MACHINE_REGISTRATION_OK=1
"""

QDC = r"""
BUFFER flags=0x00000002 rc=0 paths=1 modes=2
QUERY flags=0x00000002 rc=0 paths=1 modes=2
PATH[0] flags=0x00000001 src=00000000:00000001/0 mode=0 status=0x00000001 tgt=00000000:00000001/0 mode=1 avail=1 rotation=1 scaling=3 refresh=60000/1000 scan=1 output=2147483648
  SOURCE rc=0 gdi=\\.\DISPLAY1
  TARGET rc=0 flags=0x00000001 tech=2147483648 connector=0 monitor=Internal Display path=\\?\DISPLAY#APP1414
MODE[0] SOURCE adapter=00000000:00000001 id=0 3024x1964 format=4 position=0,0
MODE[1] TARGET adapter=00000000:00000001 id=0 active=3024x1964 total=3200x2048 v=60000/1000 h=1/1 pixel=1 standard=0 scan=1
BUFFER flags=0x00000001 rc=0 paths=1 modes=2
QUERY flags=0x00000001 rc=0 paths=1 modes=2
AGXW_POSTBOOT_PROCESS_TIMED_OUT=0
AGXW_POSTBOOT_PROCESS_EXIT=0
"""

PAGING = """\
PAGING_DIAG magic=0x57584741 version=52 size=7896 failure=0/0x00000000/0 poison=0 aperture=1 shadows=1 uat=1 fence=7 legacy=0 timer=0 completion_poison=0 accepted=4 publishing=0 allocations=3 shadow_bound=16 shadow_dirty=0 shadow_failures=0 shadow_in=0 shadow_out=0 hw_poll=0/0/0/0
PAGING_UPDATE detail=167 flags=0x00000000 level=0 start=0 count=16 allocation=1 mode=1 pte_pagesize=2 pte_valid=1 pte_segment=0 first_va=0x0000000100000000 allocation_offset=0x0000000000000000 allocation_size=0x0000000000010000 pte_address=0x0000000000100000 driver_protection=0x0000000000000004 effective_protection=0x0000000000000000 canonicalized=1 canonical_reason=1 pte_flags=0x0000000000000000 nx=1 ro=0 zero=1 large=0
PAGING_FALLBACK capacity=128 in_use=0 high_water=1 exhaustions=0 lookup=1 generation=0x0000000000000001
BACKING_POOL leases=3 leased_pages=96 high_water=96 failures=0 cached=64/32704/32704 noncached=32/32736/32736
CREATE_ALLOCATION_FAILURE count=0 stage=0 status=0x00000000 requested=0x0000000000000000 cache_class=0
DISPLAY_SCANOUT mode=2 caps=3 completion_source=1 retirement_model=1 maps=2 presents=12/12 uncertain=0 completions=12 completed=12 abandoned=0 retirements=12
AGXW_POSTBOOT_PROCESS_TIMED_OUT=0
AGXW_POSTBOOT_PROCESS_EXIT=0
"""

D3D11 = rf"""
AGXW_POSTBOOT_D3D_SIBLING_RUNTIME=0
== d3d11probe: SYSTEM D3D11 runtime + registered Aurora UMD on AGX ==
  module dxgi.dll             C:\Windows\System32\dxgi.dll
  module d3d11.dll            C:\Windows\System32\d3d11.dll
adapter 0: Apple M2 Pro GPU and Display  vendor=0x10005 device=0x0001 vram=0 MiB flags=0x0
device created, feature level 11.0
  module vulkan_asahi.dll     NOT LOADED
  module AuroraD3D11.dll {DRIVER_STORE}AuroraD3D11.dll
  module dxvk_d3d11.dll       NOT LOADED
  module dxvk_dxgi.dll        NOT LOADED
  VERIFIED Out[i] == 3i for all 64 elements
  VERIFIED all 8 sampled texels exact
J414S_D3D11_SYSTEM_UMD_PASS
AGXW_POSTBOOT_PROCESS_TIMED_OUT=0
AGXW_POSTBOOT_PROCESS_EXIT=0
"""

VULKAN = r"""
vkcompute -- SPIR-V compute execution + numerical verification
mode: full -- out[i] = in[i] * 2 + 1
loader: C:\Windows\System32\vulkan-1.dll
device: Apple M2 Pro (G14S B1) (apiVersion 1.4.0, driverVer 0x00000001)
logical device: created (1.0 ms)
PASS: all 256 elements correct (mode=full)
AGXW_POSTBOOT_PROCESS_TIMED_OUT=0
AGXW_POSTBOOT_PROCESS_EXIT=0
"""


class PostbootHarnessTests(unittest.TestCase):
    def run_parser(self, replacements: dict[str, str] | None = None):
        fixtures = {
            "state.txt": STATE,
            "qdc.txt": QDC,
            "paging.txt": PAGING,
            "post.txt": PAGING,
            "d3d11.txt": D3D11,
            "vulkan.txt": VULKAN,
        }
        if replacements:
            fixtures.update(replacements)
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for name, text in fixtures.items():
                (root / name).write_text(text, encoding="utf-8")
            completed = subprocess.run(
                [
                    "python3", str(PARSER),
                    "--state", str(root / "state.txt"),
                    "--qdc", str(root / "qdc.txt"),
                    "--paging", str(root / "paging.txt"),
                    "--post-paging", str(root / "post.txt"),
                    "--d3d11", str(root / "d3d11.txt"),
                    "--vulkan", str(root / "vulkan.txt"),
                    "--expected-version", "0.1.307.0",
                ],
                text=True, capture_output=True, check=False,
            )
        return completed, json.loads(completed.stdout)

    def test_complete_contract_passes(self) -> None:
        completed, summary = self.run_parser()
        self.assertEqual(completed.returncode, 0, completed.stdout + completed.stderr)
        self.assertTrue(summary["passed"])
        self.assertEqual(summary["state"]["driver_version"], "0.1.307.0")
        self.assertEqual(summary["paging"]["canonicalized"], 1)
        self.assertEqual(summary["paging"]["backing_pool_leased_pages"], 96)
        self.assertEqual(
            summary["paging"]["backing_pool_cached_largest_free_run"], 32704)
        self.assertEqual(summary["qdc"]["active_paths"], 1)

    def test_each_critical_regression_fails_closed(self) -> None:
        mutations = {
            "code43": {"state.txt": STATE.replace(
                "STATE_DEVICE_PROBLEM=0", "STATE_DEVICE_PROBLEM=43")},
            "raw_usc_missing": {"paging.txt": PAGING.replace(
                "driver_protection=0x0000000000000004",
                "driver_protection=0x0000000000000000")},
            "direct_scanout_missing": {"paging.txt": PAGING.replace(
                "DISPLAY_SCANOUT mode=2", "DISPLAY_SCANOUT mode=1")},
            "backing_pool_exhausted": {"paging.txt": PAGING.replace(
                "high_water=96 failures=0", "high_water=96 failures=1")},
            "allocation_failed": {"paging.txt": PAGING.replace(
                "CREATE_ALLOCATION_FAILURE count=0 stage=0 status=0x00000000",
                "CREATE_ALLOCATION_FAILURE count=1 stage=6 status=0xc000009a")},
            "umd_not_loaded": {"d3d11.txt": D3D11.replace(
                f"{DRIVER_STORE}AuroraD3D11.dll", "NOT LOADED")},
            "software_vulkan": {"vulkan.txt": VULKAN.replace(
                "Apple M2 Pro (G14S B1)", "llvmpipe")},
        }
        for name, replacement in mutations.items():
            with self.subTest(name=name):
                completed, summary = self.run_parser(replacement)
                self.assertNotEqual(completed.returncode, 0)
                self.assertFalse(summary["passed"])
                self.assertIn("error", summary)

if __name__ == "__main__":
    unittest.main()
