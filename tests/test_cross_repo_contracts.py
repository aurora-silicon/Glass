#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Contract tests for tests/check-cross-repo-contracts.py.

Failure modes verified:
  FM-CI-1: Zero third-party imports (stdlib only).
  FM-CI-2: Missing tools/driver registration or broken .inx/PE-only packaging
           in families.json is rejected.
  FM-CI-3: Malformed .inx [Manufacturer]/HWID syntax, duplicate HWIDs,
           conflicting ACPI claims across .inx files, and legacy typo HWIDs
           (NTAS2032) are rejected.
  FM-CI-4: Missing Ultra/T6051 SoC cases in AppleAdtMapBytesForChip(), values
           exceeding Aura's 0xB8000 ADT_EL2_WINDOW_SIZE ceiling, or missing
           kArmIoChips[] entries are rejected.
  FM-CI-5: New hardcoded 0x8142/T8142 single-SoC lockouts (including any
           regression in AppleSmcGpio.c) fail; comments/strings and multi-SoC
           switch cases are allowed.
  FM-CI-6: Standalone CI skips cross-repo checks gracefully when MU_ROOT /
           AURA_ROOT are absent, and fails fast if explicitly set to bad paths.
  FM-CI-7: Optional Mu <-> Glass _HID/_CID and Aura <-> Glass/Mu HV_AURA_CAP_*
           + /chosen/aura,* checks report exact mismatches (NTAS2032, AURA8181,
           AURA8183, HV_AURA_CAP_STANDBY_SLEEP, bit-index collisions, and
           retired aura,windows-cppc-v1).
  FM-CI-8: --strict-repos / --require-sibling-repos fails closed when MU_ROOT
           or AURA_ROOT is missing instead of silently printing [SKIP], while
           default single-repo invocation remains backward-compatible.
  FM-CI-9: Dead legacy ACPI\\NTAS0041 is removed from AppleTypeC.inx (with
           DriverVer bumped) and rejected if reintroduced without a Mu
           publisher.
  FM-CI-10: Diagnostic-only ACPI\\NTAS0032 in AppleSmc.inx (mutually exclusive
            with AppleSmcGpio NTAS0052) emits zero false-positive warnings,
            while any other .inx claiming NTAS0032 fails closed.
  FM-CI-11: Primitive boot-start INFs (such as AppleCpuFreqPep.inx using
            [DefaultInstall.NT$ARCH$] + .Services) validate cleanly without
            requiring [Manufacturer], while malformed Primitive INFs
            ([DefaultUninstall], missing .Services, or mixed [Manufacturer])
            are rejected.
"""

from __future__ import annotations

import ast
import importlib.util
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
CHECKER_PATH = REPO / "tests" / "check-cross-repo-contracts.py"


def _load_checker():
    spec = importlib.util.spec_from_file_location("check_cross_repo_contracts", CHECKER_PATH)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = mod
    spec.loader.exec_module(mod)
    return mod


checker = _load_checker()


def _write(path: Path, content: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8")


def _build_minimal_glass_fixture(root: Path) -> None:
    _write(
        root / "tools" / "driver",
        'DRIVERS = {\n'
        '    "nvme": "AppleNvme",\n'
        '    "smc-gpio": "AppleSmcGpio",\n'
        '    "aic-hal": "AicHal",\n'
        '    "cpufreq-pep": "AppleCpuFreqPep",\n'
        '    "tso": "AppleTso",\n'
        '}\n',
    )
    _write(
        root / "tools" / "profiles" / "families.json",
        json.dumps(
            {
                "schema_version": 1,
                "base": ["nvme", "smc-gpio", "aic-hal"],
                "installer_driver_stages": {
                    "storage": ["nvme"],
                    "halext": ["aic-hal"],
                    "oobe": ["smc-gpio"],
                    "post_setup": [],
                },
                "installer_package_groups": {},
                "form_factors": {"laptop": [], "desktop": [], "imac": []},
                "traits": {},
                "soc_families": {
                    "t8103": {"soc": "T8103", "nvme_storage_id": "NTAS2002"},
                    "t6002": {"soc": "T6002", "nvme_storage_id": "NTAS2003"},
                    "t6022": {"soc": "T6022", "nvme_storage_id": "NTAS2003"},
                    "t6032": {"soc": "T6032", "nvme_storage_id": "NTAS2003"},
                    "t6050": {"soc": "T6050", "nvme_storage_id": "NTAS2004"},
                    "t6051": {"soc": "T6051", "nvme_storage_id": "NTAS2004"},
                    "t8152": {"soc": "T8152", "nvme_storage_id": "NTAS2004"},
                },
            }
        ),
    )
    _write(root / "tools" / "profiles" / "skus.json", json.dumps({"schema_version": 1, "skus": []}))
    (root / "drivers" / "AicHal").mkdir(parents=True, exist_ok=True)
    _write(
        root / "drivers" / "AppleNvme" / "AppleNvme.inx",
        "[Version]\nSignature=\"$WINDOWS NT$\"\nClass=SCSIAdapter\n"
        "ClassGuid={4D36E97B-E325-11CE-BFC1-08002BE10318}\nProvider=%P%\nDriverVer=01/01/2027,1.0.0.0\n"
        "[Manufacturer]\n%M%=Models,NTARM64\n"
        "[Models.NTARM64]\n"
        "%D2%=Inst, ACPI\\NTAS2002\n"
        "%D3%=Inst, ACPI\\NTAS2003\n"
        "%D4%=Inst, ACPI\\NTAS2004\n",
    )
    _write(
        root / "drivers" / "AppleSmcGpio" / "AppleSmcGpio.inx",
        "[Version]\nSignature=\"$WINDOWS NT$\"\nClass=System\n"
        "ClassGuid={4D36E97D-E325-11CE-BFC1-08002BE10318}\nProvider=%P%\nDriverVer=01/01/2027,1.0.0.0\n"
        "[Manufacturer]\n%M%=Models,NTARM64\n"
        "[Models.NTARM64]\n"
        "%D%=Inst, ACPI\\NTAS0052\n",
    )
    _write(
        root / "common" / "adt" / "AppleAdtCore.h",
        "#define APPLE_ADT_MAP_BYTES_M1      0x60000u\n"
        "#define APPLE_ADT_MAP_BYTES_DEFAULT 0x7C000u\n"
        "#define APPLE_ADT_MAP_BYTES_EL2_MAX 0xB8000u\n"
        "#define APPLE_ADT_MAP_BYTES_ULTRA   APPLE_ADT_MAP_BYTES_EL2_MAX\n"
        "static __inline uint32_t AppleAdtMapBytesForChip(uint32_t chipId)\n"
        "{\n"
        "    switch (chipId) {\n"
        "    case 0x8103u: return APPLE_ADT_MAP_BYTES_M1;\n"
        "    case 0x6002u:\n"
        "    case 0x6022u:\n"
        "    case 0x6032u:\n"
        "    case 0x6050u:\n"
        "    case 0x6051u:\n"
        "    case 0x6052u:\n"
        "    case 0x8152u:\n"
        "        return APPLE_ADT_MAP_BYTES_EL2_MAX;\n"
        "    default:\n"
        "        return APPLE_ADT_MAP_BYTES_DEFAULT;\n"
        "    }\n"
        "}\n"
        'static const char *k[] = {"arm-io,t8103","arm-io,t6002","arm-io,t6022","arm-io,t6032","arm-io,t6050","arm-io,t6051","arm-io,t6052","arm-io,t8152"};\n',
    )
    _write(
        root / "drivers" / "AppleCpuFreqPep" / "AppleCpuFreqPep.c",
        "#define HV_AURA_CAP_VALID (1ULL << 63)\n"
        "#define HV_AURA_CAP_DEEP_WFI (1ULL << 0)\n"
        'static const char *kMarker = "aura,windows-secboot-v1";\n',
    )


class CrossRepoContractsTests(unittest.TestCase):
    def test_fm1_zero_third_party_imports(self) -> None:
        tree = ast.parse(CHECKER_PATH.read_text(encoding="utf-8"))
        stdlib = set(sys.stdlib_module_names)
        for node in ast.walk(tree):
            if isinstance(node, ast.Import):
                for alias in node.names:
                    self.assertIn(alias.name.split(".")[0], stdlib)
            elif isinstance(node, ast.ImportFrom) and node.module:
                self.assertIn(node.module.split(".")[0], stdlib)

    def test_live_repo_standalone_passes(self) -> None:
        clean_env = {
            k: v for k, v in os.environ.items() if k not in ("MU_ROOT", "AURA_ROOT")
        }
        res = subprocess.run(
            [sys.executable, str(CHECKER_PATH), "--json"],
            cwd=REPO,
            env=clean_env,
            text=True,
            capture_output=True,
        )
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        payload = json.loads(res.stdout)
        self.assertTrue(payload["ok"], payload)
        self.assertEqual(payload["error_count"], 0)

    def test_fm2_profile_packaging_catches_missing_driver_and_missing_inx(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _build_minimal_glass_fixture(root)
            self.assertEqual(checker.check_profile_driver_packaging(root), [])

            # Missing tools/driver registration
            fam_p = root / "tools" / "profiles" / "families.json"
            fam = json.loads(fam_p.read_text())
            fam["base"].append("ghost-drv")
            fam_p.write_text(json.dumps(fam))
            errs = checker.check_profile_driver_packaging(root)
            self.assertTrue(any("ghost-drv" in e.message for e in errs), errs)

            # Registered in tools/driver but missing .inx and not PE-only
            _write(
                root / "tools" / "driver",
                (root / "tools" / "driver").read_text().replace(
                    '"tso": "AppleTso",',
                    '"tso": "AppleTso",\n    "ghost-drv": "AppleGhost",',
                ),
            )
            (root / "drivers" / "AppleGhost").mkdir(parents=True)
            errs = checker.check_profile_driver_packaging(root)
            self.assertTrue(any("AppleGhost.inx" in e.message for e in errs), errs)

    def test_fm3_inx_syntax_and_hwid_typo_guards(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _build_minimal_glass_fixture(root)
            _, errs = checker.collect_glass_inx_acpi_hwids(root)
            self.assertEqual(errs, [])

            # Inject forbidden typo HWID NTAS2032
            _write(
                root / "drivers" / "AppleBad" / "AppleBad.inx",
                "[Version]\nSignature=\"$WINDOWS NT$\"\nClass=System\n"
                "ClassGuid={4D36E97D-E325-11CE-BFC1-08002BE10318}\nProvider=%P%\nDriverVer=01/01/2027,1.0.0.0\n"
                "[Manufacturer]\n%M%=Models,NTARM64\n"
                "[Models.NTARM64]\n"
                "%D%=Inst, ACPI\\NTAS2032\n",
            )
            _, errs = checker.collect_glass_inx_acpi_hwids(root)
            self.assertTrue(any("NTAS2032" in e.message for e in errs), errs)

            # Missing referenced model section
            _write(
                root / "drivers" / "AppleBad" / "AppleBad.inx",
                "[Version]\nSignature=\"$WINDOWS NT$\"\nClass=System\n"
                "ClassGuid={4D36E97D-E325-11CE-BFC1-08002BE10318}\nProvider=%P%\nDriverVer=01/01/2027,1.0.0.0\n"
                "[Manufacturer]\n%M%=MissingModels,NTARM64\n",
            )
            _, errs = checker.collect_glass_inx_acpi_hwids(root)
            self.assertTrue(any("missing model section" in e.message for e in errs), errs)

            # Duplicate ACPI claim across two .inx files
            _write(
                root / "drivers" / "AppleBad" / "AppleBad.inx",
                "[Version]\nSignature=\"$WINDOWS NT$\"\nClass=System\n"
                "ClassGuid={4D36E97D-E325-11CE-BFC1-08002BE10318}\nProvider=%P%\nDriverVer=01/01/2027,1.0.0.0\n"
                "[Manufacturer]\n%M%=Models,NTARM64\n"
                "[Models.NTARM64]\n"
                "%D%=Inst, ACPI\\NTAS0052\n",
            )
            _, errs = checker.collect_glass_inx_acpi_hwids(root)
            self.assertTrue(any("multiple .inx files" in e.message for e in errs), errs)

    def test_fm4_adt_map_sizes_cover_ultras_t6051_and_respect_el2_ceiling(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _build_minimal_glass_fixture(root)
            self.assertEqual(checker.check_adt_map_sizes_cover_families(root), [])

            # Drop 0x6032 Ultra case -> must fail
            hdr = root / "common" / "adt" / "AppleAdtCore.h"
            orig = hdr.read_text()
            hdr.write_text(orig.replace("case 0x6032u:\n", ""))
            errs = checker.check_adt_map_sizes_cover_families(root)
            self.assertTrue(any("0x6032" in e.message for e in errs), errs)

            # Exceed Aura ADT_EL2_WINDOW_SIZE (0xB8000) -> must fail
            hdr.write_text(orig.replace("0xB8000u", "0xC0000u"))
            errs = checker.check_adt_map_sizes_cover_families(root)
            self.assertTrue(any("ADT_EL2_WINDOW_SIZE" in e.message for e in errs), errs)

            # Truncating 0x8152 (T8152 M6, J873 ADT = 0xB48D4) below 0xB8000 -> must fail
            hdr.write_text(
                orig.replace(
                    "    case 0x8152u:\n",
                    "",
                ).replace(
                    "    case 0x8103u: return APPLE_ADT_MAP_BYTES_M1;\n",
                    "    case 0x8103u: return APPLE_ADT_MAP_BYTES_M1;\n"
                    "    case 0x8152u: return 0x98000u;\n",
                )
            )
            errs = checker.check_adt_map_sizes_cover_families(root)
            self.assertTrue(any("0x8152" in e.message for e in errs), errs)

    def test_fm5_t8142_single_soc_lockout_ratchet(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _build_minimal_glass_fixture(root)
            # Comments, strings, and switch tables are allowed.
            _write(
                root / "drivers" / "AppleClean" / "AppleClean.c",
                '/* if (chip == 0x8142u) */\n'
                'const char *s = "chip == 0x8142u";\n'
                "int pick(unsigned chip) { switch (chip) { case 0x8142u: return 1; default: return 0; } }\n",
            )
            self.assertEqual(checker.check_t8142_single_soc_lockouts(root, baseline={}), [])

            # New hardcoded == 0x8142u lockout in AppleSmcGpio.c fails immediately.
            _write(
                root / "drivers" / "AppleSmcGpio" / "AppleSmcGpio.c",
                "int bad(unsigned chip) { return chip == 0x8142u; }\n",
            )
            errs = checker.check_t8142_single_soc_lockouts(root)
            self.assertTrue(
                any("AppleSmcGpio.c" in e.message for e in errs), errs
            )

    def test_fm6_fm7_optional_cross_repo_mu_and_aura_checks(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            glass = base / "glass"
            mu = base / "mu"
            aura = base / "aura"
            _build_minimal_glass_fixture(glass)

            # Aligned Mu + Aura fixture -> zero errors and zero warnings
            _write(
                mu / "Platform" / "TestBoardPkg" / "AcpiTables" / "SMCG.asl",
                'Device (SMCG) { Name (_HID, "NTAS0052") }\n',
            )
            _write(
                mu / "Silicon" / "Apple" / "AppleSiliconPkg" / "Drivers" / "AcpiPlatformDxe" / "AcpiAnsPublisher.c",
                'AmlCodeGenNameString ("_HID", "NTAS2002", Dev, NULL);\n'
                'AmlCodeGenNameString ("_HID", "NTAS2003", Dev, NULL);\n'
                'AmlCodeGenNameString ("_HID", "NTAS2004", Dev, NULL);\n',
            )
            _write(
                aura / "src" / "hv" / "windows" / "hv.h",
                "#define HV_AURA_CAP_VALID BIT(63)\n"
                "#define HV_AURA_CAP_DEEP_WFI BIT(0)\n"
                "#define HV_AURA_CAP_SOC_SLEEP 1ULL << 2\n"
                "#define HV_AURA_CAP_STANDBY_WAKE (UINT64_C(1) << 1)\n"
                "#define HV_AURA_CAP_STANDBY_SLEEP UINT64_C(1) << 5u\n"
                '#define PROP "aura,windows-secboot-v1"\n',
            )
            _write(
                glass / "drivers" / "AppleCpuFreqPep" / "AppleCpuFreqPep.c",
                "#define HV_AURA_CAP_VALID (1ULL << 63)\n"
                "#define HV_AURA_CAP_DEEP_WFI 1ULL << 0\n"
                "#define HV_AURA_CAP_SOC_SLEEP UINT64_C(1) << 2\n"
                "#define HV_AURA_CAP_STANDBY_WAKE (UINT64_C(1) << 1)\n"
                "#define HV_AURA_CAP_STANDBY_SLEEP (1ULL << 5)\n"
                'static const char *kMarker = "aura,windows-secboot-v1";\n',
            )

            clean_rep = checker.run_all_checks(
                glass, mu_root=mu, aura_root=aura, strict_cross_repo=True
            )
            self.assertTrue(clean_rep["ok"], clean_rep)
            self.assertEqual(clean_rep["warning_count"], 0, clean_rep)

            # Inject exact drift cases: Mu typo NTAS2032, Glass-only AURA8181/AURA8183,
            # Aura unconsumed HV_AURA_CAP_STANDBY_SLEEP, cap bit collision, retired aura,windows-cppc-v1
            _write(
                mu / "Platform" / "MacMini2026Pkg" / "AcpiTables" / "DSDT.asl",
                'Device (SMC0) { Name (_HID, "NTAS2032") }\n',
            )
            _write(
                glass / "drivers" / "AppleDisplayExt" / "AppleDisplayExt.inx",
                "[Version]\nSignature=\"$WINDOWS NT$\"\nClass=System\n"
                "ClassGuid={4D36E97D-E325-11CE-BFC1-08002BE10318}\nProvider=%P%\nDriverVer=01/01/2027,1.0.0.0\n"
                "[Manufacturer]\n%M%=Models,NTARM64\n"
                "[Models.NTARM64]\n"
                "%D%=Inst, ACPI\\AURA8181\n",
            )
            _write(
                glass / "drivers" / "AppleDpAudio" / "AppleDpAudio.inx",
                "[Version]\nSignature=\"$WINDOWS NT$\"\nClass=System\n"
                "ClassGuid={4D36E97D-E325-11CE-BFC1-08002BE10318}\nProvider=%P%\nDriverVer=01/01/2027,1.0.0.0\n"
                "[Manufacturer]\n%M%=Models,NTARM64\n"
                "[Models.NTARM64]\n"
                "%D%=Inst, ACPI\\AURA8183\n",
            )
            _write(
                glass / "drivers" / "AppleCpuFreqPep" / "AppleCpuFreqPep.c",
                "#define HV_AURA_CAP_VALID (1ULL << 63)\n"
                "#define HV_AURA_CAP_DEEP_WFI UINT64_C(1) << 0\n"
                'static const char *kMarker = "aura,windows-secboot-v1";\n',
            )
            _write(
                aura / "src" / "hv" / "windows" / "hv.h",
                "#define HV_AURA_CAP_VALID BIT(63)\n"
                "#define HV_AURA_CAP_DEEP_WFI BIT(4)\n"  # bit collision vs Glass BIT(0)!
                "#define HV_AURA_CAP_STANDBY_SLEEP BIT(5)\n"
                '#define PROP "aura,windows-secboot-v1"\n',
            )
            _write(
                glass / "drivers" / "AppleCpuFreqPep" / "AppleCpuFreqCore.c",
                'static const char *kRetired = "aura,windows-cppc-v1";\n',
            )

            drift_rep = checker.run_all_checks(
                glass, mu_root=mu, aura_root=aura, strict_cross_repo=True
            )
            self.assertFalse(drift_rep["ok"])
            msgs = "\n".join(f["message"] for f in drift_rep["findings"])
            for expected in (
                "NTAS2032",
                "AURA8181",
                "AURA8183",
                "HV_AURA_CAP_STANDBY_SLEEP",
                "bit mismatch",
                "aura,windows-cppc-v1",
            ):
                self.assertIn(expected, msgs)

            # Explicit nonexistent MU_ROOT fails fast via CLI
            bad_env = {**os.environ, "MU_ROOT": str(base / "does-not-exist")}
            bad_env.pop("AURA_ROOT", None)
            bad = subprocess.run(
                [sys.executable, str(CHECKER_PATH), "--repo-root", str(glass)],
                env=bad_env,
                text=True,
                capture_output=True,
            )
            self.assertNotEqual(bad.returncode, 0)
            self.assertIn("does-not-exist", bad.stderr)

    def test_fm8_strict_repos_requires_sibling_repos(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            glass = base / "glass"
            _build_minimal_glass_fixture(glass)
            clean_env = {
                k: v for k, v in os.environ.items() if k not in ("MU_ROOT", "AURA_ROOT")
            }

            # Default invocation without sibling repos skips gracefully and exits 0.
            default_run = subprocess.run(
                [sys.executable, str(CHECKER_PATH), "--repo-root", str(glass), "--json"],
                env=clean_env,
                text=True,
                capture_output=True,
            )
            self.assertEqual(default_run.returncode, 0, default_run.stdout + default_run.stderr)
            default_payload = json.loads(default_run.stdout)
            self.assertTrue(default_payload["ok"])
            self.assertEqual(len(default_payload["skipped"]), 2)

            # Both --strict-repos and --require-sibling-repos fail closed when repos are absent.
            for flag in ("--strict-repos", "--require-sibling-repos"):
                with self.subTest(flag=flag):
                    strict_run = subprocess.run(
                        [
                            sys.executable,
                            str(CHECKER_PATH),
                            "--repo-root",
                            str(glass),
                            flag,
                            "--json",
                        ],
                        env=clean_env,
                        text=True,
                        capture_output=True,
                    )
                    self.assertNotEqual(strict_run.returncode, 0)
                    payload = json.loads(strict_run.stdout)
                    self.assertFalse(payload["ok"])
                    self.assertEqual(payload["skipped"], [], payload)
                    msgs = "\n".join(f["message"] for f in payload["findings"])
                    self.assertIn("MU_ROOT", msgs)
                    self.assertIn("AURA_ROOT", msgs)

                    # Text mode under --strict-repos must not print [SKIP] alongside [ERROR].
                    strict_txt = subprocess.run(
                        [sys.executable, str(CHECKER_PATH), "--repo-root", str(glass), flag],
                        env=clean_env,
                        text=True,
                        capture_output=True,
                    )
                    self.assertNotEqual(strict_txt.returncode, 0)
                    self.assertNotIn("[SKIP]", strict_txt.stdout + strict_txt.stderr)

            # When only Mu is present and Aura is missing, --strict-repos still fails for Aura.
            mu = base / "mu"
            _write(
                mu / "Platform" / "TestBoardPkg" / "AcpiTables" / "SMCG.asl",
                'Device (SMCG) { Name (_HID, "NTAS0052") }\n',
            )
            _write(
                mu / "Silicon" / "Apple" / "AppleSiliconPkg" / "Drivers" / "AcpiPlatformDxe" / "AcpiAnsPublisher.c",
                'AmlCodeGenNameString ("_HID", "NTAS2002", Dev, NULL);\n'
                'AmlCodeGenNameString ("_HID", "NTAS2003", Dev, NULL);\n'
                'AmlCodeGenNameString ("_HID", "NTAS2004", Dev, NULL);\n',
            )
            partial = subprocess.run(
                [
                    sys.executable,
                    str(CHECKER_PATH),
                    "--repo-root",
                    str(glass),
                    "--strict-repos",
                    "--json",
                ],
                env=clean_env,
                text=True,
                capture_output=True,
            )
            self.assertNotEqual(partial.returncode, 0)
            partial_payload = json.loads(partial.stdout)
            self.assertEqual(partial_payload["skipped"], [], partial_payload)
            msgs = "\n".join(f["message"] for f in partial_payload["findings"])
            self.assertIn("AURA_ROOT", msgs)
            self.assertNotIn("MU_ROOT", msgs)

            # When both Mu and Aura are present and aligned, --strict-repos passes cleanly.
            aura = base / "aura"
            _write(
                aura / "src" / "hv" / "windows" / "hv.h",
                "#define HV_AURA_CAP_VALID BIT(63)\n"
                "#define HV_AURA_CAP_DEEP_WFI BIT(0)\n"
                '#define PROP "aura,windows-secboot-v1"\n',
            )
            full = subprocess.run(
                [
                    sys.executable,
                    str(CHECKER_PATH),
                    "--repo-root",
                    str(glass),
                    "--strict-repos",
                    "--json",
                ],
                env=clean_env,
                text=True,
                capture_output=True,
            )
            self.assertEqual(full.returncode, 0, full.stdout + full.stderr)
            full_payload = json.loads(full.stdout)
            self.assertTrue(full_payload["ok"])
            self.assertEqual(full_payload["skipped"], [])

    def test_fm9_fm10_legacy_hid_cleanup_and_diagnostic_exemption(self) -> None:
        # FM-CI-9: Dead legacy ACPI\NTAS0041 removed from AppleTypeC.inx & DriverVer bumped.
        typec_inx = (REPO / "drivers" / "AppleTypeC" / "AppleTypeC.inx").read_text(encoding="utf-8")
        self.assertNotIn("NTAS0041", typec_inx)
        self.assertIn("ACPI\\AURAUSBC", typec_inx)
        self.assertIn("ACPI\\AURA8158", typec_inx)
        self.assertIn("ACPI\\AURA6038", typec_inx)
        self.assertNotIn("0.3.5.21", typec_inx)
        self.assertNotIn("NTAS0041", checker.KNOWN_GLASS_ONLY_HIDS)

        # FM-CI-10: AppleSmc.inx documents why NTAS0032 is retained and emits zero warnings.
        smc_inx = (REPO / "drivers" / "AppleSmc" / "AppleSmc.inx").read_text(encoding="utf-8")
        self.assertIn("ACPI\\NTAS0032", smc_inx)
        self.assertIn("NTAS0052", smc_inx)

        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            glass = base / "glass"
            mu = base / "mu"
            _build_minimal_glass_fixture(glass)
            _write(
                mu / "Platform" / "TestBoardPkg" / "AcpiTables" / "SMCG.asl",
                'Device (SMCG) { Name (_HID, "NTAS0052") }\n',
            )
            _write(
                mu / "Silicon" / "Apple" / "AppleSiliconPkg" / "Drivers" / "AcpiPlatformDxe" / "AcpiAnsPublisher.c",
                'AmlCodeGenNameString ("_HID", "NTAS2002", Dev, NULL);\n'
                'AmlCodeGenNameString ("_HID", "NTAS2003", Dev, NULL);\n'
                'AmlCodeGenNameString ("_HID", "NTAS2004", Dev, NULL);\n',
            )
            _write(
                glass / "drivers" / "AppleSmc" / "AppleSmc.inx",
                "[Version]\nSignature=\"$WINDOWS NT$\"\nClass=System\n"
                "ClassGuid={4D36E97D-E325-11CE-BFC1-08002BE10318}\nProvider=%P%\nDriverVer=01/01/2027,0.2.0.0\n"
                "[Manufacturer]\n%M%=Models,NTARM64\n"
                "[Models.NTARM64]\n"
                "%D%=Inst, ACPI\\NTAS0032\n",
            )
            # Zero errors and zero warnings even under strict=True for AppleSmc.inx NTAS0032!
            findings = checker.check_mu_glass_hwid_parity(glass, mu, strict=True)
            self.assertEqual(findings, [], findings)

            # Reintroducing NTAS0041 into AppleTypeC.inx fails closed even in default mode!
            _write(
                glass / "drivers" / "AppleTypeC" / "AppleTypeC.inx",
                "[Version]\nSignature=\"$WINDOWS NT$\"\nClass=System\n"
                "ClassGuid={4D36E97D-E325-11CE-BFC1-08002BE10318}\nProvider=%P%\nDriverVer=01/01/2027,0.3.5.22\n"
                "[Manufacturer]\n%M%=Models,NTARM64\n"
                "[Models.NTARM64]\n"
                "%D%=Inst, ACPI\\NTAS0041\n",
            )
            bad_findings = checker.check_mu_glass_hwid_parity(glass, mu, strict=False)
            self.assertTrue(
                any(f.severity == "error" and "NTAS0041" in f.message for f in bad_findings),
                bad_findings,
            )

    def test_fm11_primitive_inf_validation_and_cpufreq_pep_packaging(self) -> None:
        self.assertNotIn("cpufreq-pep", checker.PE_ONLY_PROFILE_DRIVERS)
        pep_inx = REPO / "drivers" / "AppleCpuFreqPep" / "AppleCpuFreqPep.inx"
        self.assertTrue(pep_inx.is_file(), f"missing unified INF template: {pep_inx}")
        hwids, errors = checker.extract_inx_hwids(pep_inx)
        self.assertEqual(errors, [], errors)
        self.assertEqual(hwids, [])

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            # Valid primitive INF passes
            good = root / "GoodPrim.inx"
            _write(
                good,
                "[Version]\nSignature=\"$WINDOWS NT$\"\nClass=System\n"
                "ClassGuid={4D36E97D-E325-11CE-BFC1-08002BE10318}\nProvider=%P%\nDriverVer=01/01/2027,1.0.0.0\n"
                "[DefaultInstall.NT$ARCH$]\nCopyFiles=F\n"
                "[DefaultInstall.NT$ARCH$.Services]\nAddService=Svc, 0x00000000, Svc_Inst\n",
            )
            self.assertEqual(checker.extract_inx_hwids(good)[1], [])

            # Primitive INF missing .Services fails
            no_svc = root / "NoSvc.inx"
            _write(
                no_svc,
                "[Version]\nSignature=\"$WINDOWS NT$\"\nClass=System\n"
                "ClassGuid={4D36E97D-E325-11CE-BFC1-08002BE10318}\nProvider=%P%\nDriverVer=01/01/2027,1.0.0.0\n"
                "[DefaultInstall.NT$ARCH$]\nCopyFiles=F\n",
            )
            self.assertTrue(checker.extract_inx_hwids(no_svc)[1])

            # Primitive INF with prohibited [DefaultUninstall] fails
            uninst = root / "Uninst.inx"
            _write(
                uninst,
                "[Version]\nSignature=\"$WINDOWS NT$\"\nClass=System\n"
                "ClassGuid={4D36E97D-E325-11CE-BFC1-08002BE10318}\nProvider=%P%\nDriverVer=01/01/2027,1.0.0.0\n"
                "[DefaultInstall.NT$ARCH$]\nCopyFiles=F\n"
                "[DefaultInstall.NT$ARCH$.Services]\nAddService=Svc, 0x00000000, Svc_Inst\n"
                "[DefaultUninstall.NT$ARCH$]\nDelFiles=F\n",
            )
            self.assertTrue(checker.extract_inx_hwids(uninst)[1])

            # Mixing [Manufacturer] and [DefaultInstall] fails
            mixed = root / "Mixed.inx"
            _write(
                mixed,
                "[Version]\nSignature=\"$WINDOWS NT$\"\nClass=System\n"
                "ClassGuid={4D36E97D-E325-11CE-BFC1-08002BE10318}\nProvider=%P%\nDriverVer=01/01/2027,1.0.0.0\n"
                "[Manufacturer]\n%M%=Models,NTARM64\n"
                "[Models.NTARM64]\n%D%=Inst, ACPI\\NTAS0052\n"
                "[DefaultInstall.NT$ARCH$]\nCopyFiles=F\n",
            )
            self.assertTrue(checker.extract_inx_hwids(mixed)[1])


if __name__ == "__main__":
    unittest.main()
