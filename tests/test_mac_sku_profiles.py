#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Pre-implementation contract & CLI tests for declarative Mac SKU build profiles.

Failure modes guarded (written before implementation):
  FM1: macOS-buildable drivers under drivers/*/build-macos.sh missing from tools/driver.
  FM2: SKU profile referencing an unknown or non-macOS-buildable driver.
  FM3: Duplicate SKU IDs, alias collisions, or case-sensitivity resolution bugs.
  FM4: Schema corruption (bad family, form_factor, status, traits, duplicate drivers).
  FM5: Hardware misconfiguration on verified/bring-up/desktop/iMac/override SKUs
       (e.g. j704 BCM4388 vs j813 N1, j700 MediaTek/no-USB4, desktop vs laptop,
       M1 SPI3 vs M2-M6 MTP, SDXC presence, mutually exclusive AppleSmc).
  FM6: Missing Apple Silicon Mac SKU coverage across M1-M6 + A18 Pro generations.
  FM7: Regression when tools/driver is copied standalone into a minimal fixture
       (as done by tests/e2e/centauri-build.py without tools/profiles/).
  FM8: profile build CLI errors (--dry-run requiring WDK, missing workspace not
       failing fast, centauri-wireless missing --out, invalid --jobs / --only).
  FM9: Non-JSON stdout pollution under --json flags.
  FM10: Missing WINDOWS=1 (or family-required WINDOWS_AUDIO=1 / WINDOWS_TOUCHID=1
        / FILE_LIMIT=0x200000) in aura_hint / aura_make_flags (P0-5).
  FM11: Missing or wrong per-family NVMe boot storage metadata
        (nvme_storage_service, nvme_storage_id, nvme_boot_sart) (P2-1).
  FM12: Missing, overlapping, or incomplete installer driver stage routing
        (installer_storage_drivers, installer_halext_drivers, installer_oobe_drivers,
        installer_post_setup_drivers) across resolved SKU profiles (P2-1).
"""

from __future__ import annotations

import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[1]
DRIVER_CLI = REPO / "tools" / "driver"
PROFILES_DIR = REPO / "tools" / "profiles"
FAMILIES_PATH = PROFILES_DIR / "families.json"
SKUS_PATH = PROFILES_DIR / "skus.json"

VALID_FORM_FACTORS = {"laptop", "desktop", "imac"}
VALID_STATUSES = {"verified", "bringup", "untested"}


def run_cli(*args: str, env: dict[str, str] | None = None, cli: Path = DRIVER_CLI) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(cli), *args],
        cwd=REPO,
        env=env,
        text=True,
        capture_output=True,
    )


def parse_driver_list() -> dict[str, dict[str, bool]]:
    result = run_cli("list")
    if result.returncode != 0:
        raise AssertionError(f"tools/driver list failed: {result.stderr}")
    rows: dict[str, dict[str, bool]] = {}
    lines = [line for line in result.stdout.splitlines() if line.strip()]
    header = lines[0].split("\t")
    if header != ["driver", "build", "package", "verify", "test"]:
        raise AssertionError(f"unexpected tools/driver list header: {header!r}")
    for line in lines[1:]:
        parts = line.split("\t")
        name = parts[0]
        rows[name] = {
            "build": parts[1] == "yes",
            "package": parts[2] == "yes",
            "verify": parts[3] == "yes",
            "test": parts[4] == "yes",
        }
    return rows


class MacSkuProfilesContractTests(unittest.TestCase):
    def test_fm1_all_macos_buildable_drivers_wired_in_tools_driver(self) -> None:
        listed = parse_driver_list()
        # Four previously missing macOS-buildable drivers must be present & buildable.
        for expected in ("centauri-hfp-audio", "dp-audio", "usb4-net", "uasp"):
            self.assertIn(expected, listed, f"missing driver key: {expected}")
            self.assertTrue(listed[expected]["build"], f"{expected} should have build=yes")

        # Every drivers/*/build-macos.sh directory must be reachable via tools/driver.
        driver_src = DRIVER_CLI.read_text(encoding="utf-8")
        build_dirs = sorted(p.parent.name for p in (REPO / "drivers").glob("*/build-macos.sh"))
        for dirname in build_dirs:
            self.assertIn(
                f'"{dirname}"',
                driver_src,
                f"drivers/{dirname}/build-macos.sh is not registered in tools/driver",
            )

    def test_fm2_fm3_fm4_schema_uniqueness_and_buildability(self) -> None:
        self.assertTrue(FAMILIES_PATH.is_file(), f"missing {FAMILIES_PATH}")
        self.assertTrue(SKUS_PATH.is_file(), f"missing {SKUS_PATH}")

        families_data = json.loads(FAMILIES_PATH.read_text(encoding="utf-8"))
        skus_data = json.loads(SKUS_PATH.read_text(encoding="utf-8"))
        self.assertEqual(families_data.get("schema_version"), 1)
        self.assertEqual(skus_data.get("schema_version"), 1)

        listed = parse_driver_list()
        buildable = {name for name, flags in listed.items() if flags["build"]}

        res = run_cli("profile", "list", "--json")
        self.assertEqual(res.returncode, 0, res.stderr)
        payload = json.loads(res.stdout)
        profiles = payload["profiles"]
        self.assertEqual(payload["count"], len(profiles))
        self.assertGreaterEqual(len(profiles), 55, "expected full Apple Silicon Mac SKU coverage (>=55)")

        seen_skus: set[str] = set()
        seen_keys: dict[str, str] = {}
        generations: set[str] = set()
        form_factors: set[str] = set()

        for entry in profiles:
            sku = entry["sku"]
            self.assertEqual(sku, sku.lower(), f"SKU must be lowercase: {sku}")
            self.assertNotIn(sku, seen_skus, f"duplicate SKU: {sku}")
            seen_skus.add(sku)
            self.assertNotIn(sku, seen_keys, f"SKU {sku} collides with alias of {seen_keys.get(sku)}")
            seen_keys[sku] = sku

            for alias in entry.get("aliases", []):
                al = alias.lower()
                self.assertEqual(alias, al, f"alias must be lowercase: {alias}")
                self.assertNotIn(al, seen_keys, f"alias {al} for {sku} collides with {seen_keys.get(al)}")
                seen_keys[al] = sku

            self.assertIn(entry["form_factor"], VALID_FORM_FACTORS)
            self.assertIn(entry["status"], VALID_STATUSES)
            self.assertTrue(entry["name"])
            self.assertTrue(entry["soc"])
            self.assertTrue(entry["marketing_chip"])
            self.assertTrue(entry["aura_hint"])
            generations.add(entry["generation"])
            form_factors.add(entry["form_factor"])

            drivers = entry["drivers"]
            self.assertEqual(len(drivers), len(set(drivers)), f"duplicate drivers in {sku}: {drivers}")
            self.assertEqual(entry["driver_count"], len(drivers))
            self.assertNotIn("smc", drivers, f"{sku} must not include mutually-exclusive diagnostic 'smc'")
            self.assertIn("smc-gpio", drivers, f"{sku} must include canonical 'smc-gpio'")

            for drv in drivers:
                self.assertIn(drv, listed, f"{sku} references unknown driver: {drv}")
                self.assertIn(drv, buildable, f"{sku} references non-macOS-buildable driver: {drv}")

        # FM6: Coverage across M1-M6 + A18 and all 3 form factors.
        for gen in ("M1", "M2", "M3", "M4", "M5", "M6", "A18"):
            self.assertIn(gen, generations, f"missing silicon generation {gen}")
        self.assertEqual(form_factors, VALID_FORM_FACTORS)

    def test_fm5_hardware_accuracy_for_key_skus(self) -> None:
        def show(sku: str) -> dict:
            res = run_cli("profile", "show", sku, "--json")
            self.assertEqual(res.returncode, 0, f"show {sku} failed: {res.stderr}")
            return json.loads(res.stdout)

        # Verified primary M3 Max MBP 16"
        j516c = show("j516c")
        self.assertEqual(j516c["soc"], "T6031")
        self.assertEqual(j516c["form_factor"], "laptop")
        self.assertEqual(j516c["status"], "verified")
        self.assertEqual(j516c["mu_target"], "j516c")
        j516c_d = set(j516c["drivers"])
        for req in ("aic-hal", "nvme", "agx-wddm", "pmp", "cpufreq-pep", "tso",
                    "smc-gpio", "smc-battery", "kbd-backlight", "mesa-bio", "mtp-hid",
                    "mca-audio", "aop-audio", "bcm-wifi", "bcm-bluetooth", "dart",
                    "sdhost", "typec", "usb4", "usb4-net", "uasp",
                    "display-ext", "display-ext-idd", "dp-audio", "isp", "aop-sensors",
                    "ane", "avd", "ave", "sep-attest"):
            self.assertIn(req, j516c_d, f"j516c missing {req}")
        self.assertNotIn("centauri-wireless", j516c_d)
        self.assertNotIn("spi3-diag", j516c_d)

        # Verified primary M5 MBA 13" / 15" (Centauri N1, no SDXC)
        for air in ("j813", "j815"):
            p = show(air)
            self.assertEqual(p["soc"], "T8142")
            self.assertEqual(p["status"], "verified")
            d = set(p["drivers"])
            for req in ("centauri-wireless", "centauri-hfp-audio", "aop-audio", "mtp-hid",
                        "smc-battery", "kbd-backlight", "mesa-bio", "typec", "usb4",
                        "usb4-net", "uasp", "dp-audio", "display-ext", "display-ext-idd"):
                self.assertIn(req, d, f"{air} missing {req}")
            for absent in ("bcm-wifi", "bcm-bluetooth", "sdhost", "mca-audio", "spi3-diag"):
                self.assertNotIn(absent, d, f"{air} should not include {absent}")

        # Same T8142 SoC as j813, but M5 MBP 14" (j704) uses Broadcom BCM4388 + SDXC!
        j704 = show("j704")
        self.assertEqual(j704["soc"], "T8142")
        j704_d = set(j704["drivers"])
        for req in ("bcm-wifi", "bcm-bluetooth", "dart", "sdhost", "aop-audio"):
            self.assertIn(req, j704_d, f"j704 missing {req}")
        for absent in ("centauri-wireless", "centauri-hfp-audio"):
            self.assertNotIn(absent, j704_d, f"j704 should not include {absent}")

        # M6 MBP 14" (j804): T8152, Centauri N1, AOP audio, SDXC
        j804 = show("j804")
        self.assertEqual(j804["soc"], "T8152")
        self.assertEqual(j804["status"], "bringup")
        j804_d = set(j804["drivers"])
        for req in ("centauri-wireless", "centauri-hfp-audio", "aop-audio", "sdhost", "mtp-hid", "mesa-bio"):
            self.assertIn(req, j804_d, f"j804 missing {req}")
        self.assertNotIn("bcm-wifi", j804_d)

        # M1 MBA 13" (j313): SPI3 input, BCM Wi-Fi, MCA audio, no MTP, no SDXC
        j313 = show("j313")
        self.assertEqual(j313["soc"], "T8103")
        j313_d = set(j313["drivers"])
        for req in ("spi3-diag", "bcm-wifi", "bcm-bluetooth", "dart", "mca-audio", "smc-battery", "mesa-bio"):
            self.assertIn(req, j313_d, f"j313 missing {req}")
        for absent in ("mtp-hid", "sdhost", "centauri-wireless", "usb4"):
            self.assertNotIn(absent, j313_d, f"j313 should not include {absent}")

        # M2 13" MBP (j493, T8112): SPI3 input override (NOT MTP), while sibling
        # M2 Airs (j413/j415) retain MTP and M2 Mac mini (j473) has neither.
        j493 = show("j493")
        self.assertEqual(j493["soc"], "T8112")
        self.assertEqual(j493["form_factor"], "laptop")
        self.assertIn("input-spi3", j493["traits"])
        self.assertNotIn("input-mtp", j493["traits"])
        j493_d = set(j493["drivers"])
        for req in ("spi3-diag", "bcm-wifi", "bcm-bluetooth", "dart", "mca-audio",
                    "aop-audio", "usb4", "smc-battery", "kbd-backlight", "mesa-bio"):
            self.assertIn(req, j493_d, f"j493 missing {req}")
        self.assertNotIn("mtp-hid", j493_d, "j493 uses SPI3 HID, not MTP")
        self.assertIn("spi3-diag", j493["installer_oobe_drivers"])
        self.assertNotIn("mtp-hid", j493["installer_oobe_drivers"])

        for m2_air in ("j413", "j415"):
            p = show(m2_air)
            self.assertEqual(p["soc"], "T8112")
            self.assertIn("input-mtp", p["traits"])
            self.assertIn("mtp-hid", p["drivers"])
            self.assertNotIn("spi3-diag", p["drivers"])

        j473 = show("j473")
        self.assertEqual(j473["soc"], "T8112")
        self.assertEqual(j473["form_factor"], "desktop")
        self.assertNotIn("mtp-hid", j473["drivers"])
        self.assertNotIn("spi3-diag", j473["drivers"])

        # M2 Pro MBP 14" (j414s) & M3 Pro MBP 14" (j514s) & M4 Max MBP 16" (j616c)
        j414s = show("j414s")
        self.assertEqual(j414s["soc"], "T6020")
        self.assertIn("sdhost", j414s["drivers"])
        self.assertIn("bcm-wifi", j414s["drivers"])

        j514s = show("j514s")
        self.assertEqual(j514s["soc"], "T6030")
        self.assertEqual(j514s["status"], "verified")
        self.assertIn("sdhost", j514s["drivers"])

        j616c = show("j616c")
        self.assertEqual(j616c["soc"], "T6041")
        self.assertIn("aop-audio", j616c["drivers"])
        self.assertIn("bcm-wifi", j616c["drivers"])
        self.assertIn("sdhost", j616c["drivers"])

        # M4 Mac mini (j773g): desktop -> no battery/keyboard/touchpad/TouchID/SDXC/ISP
        j773g = show("j773g")
        self.assertEqual(j773g["soc"], "T8132")
        self.assertEqual(j773g["form_factor"], "desktop")
        j773g_d = set(j773g["drivers"])
        for absent in ("smc-battery", "kbd-backlight", "mesa-bio", "mtp-hid", "spi3-diag", "sdhost", "isp", "aop-sensors"):
            self.assertNotIn(absent, j773g_d, f"desktop j773g must not include {absent}")
        for req in ("aop-audio", "bcm-wifi", "bcm-bluetooth", "usb4", "dp-audio"):
            self.assertIn(req, j773g_d, f"j773g missing {req}")

        # Mac Studio (j575d / j775d): desktop WITH SDXC
        j575d = show("j575d")
        self.assertEqual(j575d["form_factor"], "desktop")
        self.assertIn("sdhost", j575d["drivers"])
        self.assertNotIn("smc-battery", j575d["drivers"])

        j775d = show("j775d")
        self.assertEqual(j775d["form_factor"], "desktop")
        self.assertIn("sdhost", j775d["drivers"])
        self.assertIn("centauri-wireless", j775d["drivers"])

        # Mac Pro (j180d): desktop WITHOUT SDXC
        j180d = show("j180d")
        self.assertEqual(j180d["form_factor"], "desktop")
        self.assertNotIn("sdhost", j180d["drivers"])

        # MacBook Neo (j700, A18 Pro): no BCM, no Centauri, no SDXC, no USB4, no kbd-backlight
        j700 = show("j700")
        self.assertEqual(j700["soc"], "T8140")
        j700_d = set(j700["drivers"])
        for req in ("aic-hal", "nvme", "agx-wddm", "aop-audio", "mtp-hid", "smc-battery", "mesa-bio", "dp-audio"):
            self.assertIn(req, j700_d, f"j700 missing {req}")
        for absent in ("bcm-wifi", "bcm-bluetooth", "centauri-wireless", "centauri-hfp-audio",
                       "sdhost", "usb4", "usb4-net", "kbd-backlight"):
            self.assertNotIn(absent, j700_d, f"j700 should not include {absent}")

        # iMac (j624): imac -> camera & sensors, no battery/keyboard/trackpad/TouchID/SDXC
        j624 = show("j624")
        self.assertEqual(j624["form_factor"], "imac")
        j624_d = set(j624["drivers"])
        self.assertIn("isp", j624_d)
        self.assertIn("aop-sensors", j624_d)
        for absent in ("smc-battery", "kbd-backlight", "mesa-bio", "mtp-hid", "sdhost"):
            self.assertNotIn(absent, j624_d, f"imac j624 must not include {absent}")

    def test_fm3_fm9_case_insensitive_alias_and_filters(self) -> None:
        upper = run_cli("profile", "show", "J516C", "--json")
        self.assertEqual(upper.returncode, 0, upper.stderr)
        alias = run_cli("profile", "show", "MBP16-M3MAX", "--json")
        self.assertEqual(alias.returncode, 0, alias.stderr)
        self.assertEqual(json.loads(upper.stdout)["sku"], "j516c")
        self.assertEqual(json.loads(alias.stdout)["sku"], "j516c")

        # Alias j873 resolves to j873g
        mini_m6 = run_cli("profile", "show", "j873", "--json")
        self.assertEqual(mini_m6.returncode, 0, mini_m6.stderr)
        self.assertEqual(json.loads(mini_m6.stdout)["sku"], "j873g")

        # --soc filter supports exact SoC and generation (case-insensitive)
        t6031 = run_cli("profile", "list", "--soc", "t6031", "--json")
        self.assertEqual(t6031.returncode, 0, t6031.stderr)
        t6031_skus = {p["sku"] for p in json.loads(t6031.stdout)["profiles"]}
        self.assertEqual(t6031_skus, {"j514c", "j516c"})

        m5 = run_cli("profile", "list", "--soc", "m5", "--json")
        self.assertEqual(m5.returncode, 0, m5.stderr)
        m5_skus = {p["sku"] for p in json.loads(m5.stdout)["profiles"]}
        self.assertTrue({"j704", "j813", "j815", "j714s", "j716c"}.issubset(m5_skus))

        # Unknown SKU exits non-zero
        bad = run_cli("profile", "show", "j999z")
        self.assertNotEqual(bad.returncode, 0)
        self.assertIn("unknown", bad.stderr.lower())

    def test_fm7_standalone_tools_driver_fixture_compat(self) -> None:
        # Mimics tests/e2e/centauri-build.py copying only tools/driver without tools/profiles/.
        with tempfile.TemporaryDirectory() as tmp:
            fixture_cli = Path(tmp) / "tools" / "driver"
            fixture_cli.parent.mkdir(parents=True)
            shutil.copy2(DRIVER_CLI, fixture_cli)
            res = subprocess.run(
                [sys.executable, str(fixture_cli), "list"],
                cwd=tmp,
                text=True,
                capture_output=True,
            )
            self.assertEqual(res.returncode, 0, f"standalone tools/driver list failed: {res.stderr}")
            self.assertIn("centauri-wireless", res.stdout)

    def test_fm8_profile_build_dry_run_and_error_guards(self) -> None:
        clean_env = {
            k: v for k, v in os.environ.items()
            if k not in ("AURORA_ASAHI_WORKSPACE", "WDK_ROOT", "SDK_ROOT")
        }
        with tempfile.TemporaryDirectory() as tmp:
            out_dir = Path(tmp) / "plan-out"

            # Dry run works without AURORA_ASAHI_WORKSPACE and does not create output dir.
            dry = run_cli(
                "profile", "build", "j516c",
                "--jobs", "4", "--dry-run", "--out", str(out_dir), "--json",
                env=clean_env,
            )
            self.assertEqual(dry.returncode, 0, dry.stderr)
            plan = json.loads(dry.stdout)
            self.assertTrue(plan["dry_run"])
            self.assertEqual(plan["sku"], "j516c")
            self.assertEqual(plan["jobs"], 4)
            self.assertFalse(out_dir.exists(), "--dry-run must not write output directory")
            # Each planned driver has a distinct isolated output directory.
            out_dirs = [step["out_dir"] for step in plan["steps"]]
            self.assertEqual(len(out_dirs), len(set(out_dirs)))

            # N1 SKU dry-run must pass --out to centauri-wireless.
            dry_n1 = run_cli(
                "profile", "build", "j813", "--dry-run", "--out", str(out_dir), "--json",
                env=clean_env,
            )
            self.assertEqual(dry_n1.returncode, 0, dry_n1.stderr)
            n1_steps = {s["driver"]: s for s in json.loads(dry_n1.stdout)["steps"]}
            self.assertIn("centauri-wireless", n1_steps)
            self.assertIn("--out", n1_steps["centauri-wireless"]["command"])

            # Internal-boot NVMe steps must automatically set internal-boot & per-SoC SART env vars.
            for sku, expected_sart in (("j516c", "sart3"), ("j313", "sart2"), ("j804", "sart4")):
                dry_nvme = run_cli(
                    "profile", "build", sku, "--only", "nvme", "--dry-run",
                    "--out", str(out_dir), "--json",
                    env=clean_env,
                )
                self.assertEqual(dry_nvme.returncode, 0, dry_nvme.stderr)
                nvme_steps = json.loads(dry_nvme.stdout)["steps"]
                self.assertEqual(len(nvme_steps), 1)
                nvme_env = nvme_steps[0]["env_overrides"]
                self.assertEqual(nvme_env.get("NTASI_APPLE_NVME_INTERNAL_BOOT"), "1", sku)
                self.assertEqual(nvme_env.get("NTASI_APPLE_NVME_BOOT_SART"), expected_sart, sku)

            # Real build without workspace/WDK fails fast cleanly before spawning.
            no_ws = run_cli("profile", "build", "j516c", "--out", str(out_dir), env=clean_env)
            self.assertNotEqual(no_ws.returncode, 0)
            self.assertIn("AURORA_ASAHI_WORKSPACE", no_ws.stderr)

            # Invalid --jobs fails cleanly.
            bad_jobs = run_cli("profile", "build", "j516c", "--jobs", "0", "--dry-run", env=clean_env)
            self.assertNotEqual(bad_jobs.returncode, 0)

            # Invalid --only driver (not in SKU profile) fails cleanly.
            bad_only = run_cli("profile", "build", "j813", "--only", "sdhost", "--dry-run", env=clean_env)
            self.assertNotEqual(bad_only.returncode, 0)
            self.assertIn("sdhost", bad_only.stderr)

    def test_fm10_fm11_fm12_aura_windows_flags_and_installer_routing_metadata(self) -> None:
        families_data = json.loads(FAMILIES_PATH.read_text(encoding="utf-8"))
        stages = families_data.get("installer_driver_stages")
        self.assertIsInstance(stages, dict, "families.json must define installer_driver_stages")
        self.assertEqual(set(stages.keys()), {"storage", "halext", "oobe", "post_setup"})
        self.assertEqual(stages["storage"], ["nvme"])

        expected_sart = {
            "t8103": ("AppleNvmeSart2", "NTAS2002", "sart2"),
            "t6000": ("AppleNvmeSart3", "NTAS2003", "sart3"),
            "t6001": ("AppleNvmeSart3", "NTAS2003", "sart3"),
            "t6002": ("AppleNvmeSart3", "NTAS2003", "sart3"),
            "t8112": ("AppleNvmeSart3", "NTAS2003", "sart3"),
            "t6020": ("AppleNvmeSart3", "NTAS2003", "sart3"),
            "t6021": ("AppleNvmeSart3", "NTAS2003", "sart3"),
            "t6022": ("AppleNvmeSart3", "NTAS2003", "sart3"),
            "t8122": ("AppleNvmeSart3", "NTAS2003", "sart3"),
            "t6030": ("AppleNvmeSart3", "NTAS2003", "sart3"),
            "t6031": ("AppleNvmeSart3", "NTAS2003", "sart3"),
            "t6034": ("AppleNvmeSart3", "NTAS2003", "sart3"),
            "t6032": ("AppleNvmeSart3", "NTAS2003", "sart3"),
            "t8132": ("AppleNvmeSart3", "NTAS2003", "sart3"),
            "t6040": ("AppleNvmeSart3", "NTAS2003", "sart3"),
            "t6041": ("AppleNvmeSart3", "NTAS2003", "sart3"),
            "t8140": ("AppleNvmeSart3", "NTAS2003", "sart3"),
            "t8142": ("AppleNvmeSart3", "NTAS2003", "sart3"),
            "t6050": ("AppleNvmeSart4", "NTAS2004", "sart4"),
            "t6051": ("AppleNvmeSart4", "NTAS2004", "sart4"),
            "t8152": ("AppleNvmeSart4", "NTAS2004", "sart4"),
        }
        soc_families = families_data["soc_families"]
        self.assertEqual(set(soc_families.keys()), set(expected_sart.keys()))

        desktop_only_families = {"t6002", "t6022", "t6032"}
        for fam_id, fam in soc_families.items():
            # FM10: aura_hint and aura_make_flags must include WINDOWS=1 and family flags.
            hint = fam["aura_hint"]
            flags = fam.get("aura_make_flags")
            self.assertIsInstance(flags, list, f"{fam_id}: missing aura_make_flags list")
            for req_flag in ("USE_CLANG=1", "RELEASE=1", "CHAINLOADING=1", "ESP_STAGE2=1", "WINDOWS=1", "BUILDSTD=1"):
                self.assertIn(req_flag, flags, f"{fam_id}: missing {req_flag} in aura_make_flags")
                self.assertIn(req_flag, hint, f"{fam_id}: missing {req_flag} in aura_hint")
            if fam_id == "t8142":
                self.assertIn("WINDOWS_AUDIO=1", flags)
                self.assertIn("WINDOWS_AUDIO=1", hint)
            else:
                self.assertNotIn("WINDOWS_AUDIO=1", flags)
            if fam_id in desktop_only_families:
                self.assertNotIn("WINDOWS_TOUCHID=1", flags)
            else:
                self.assertIn("WINDOWS_TOUCHID=1", flags)
                self.assertIn("WINDOWS_TOUCHID=1", hint)
            if fam_id == "t8152":
                self.assertIn("FILE_LIMIT=0x200000", flags)
                self.assertIn("FILE_LIMIT=0x200000", hint)
            else:
                self.assertNotIn("FILE_LIMIT=0x200000", flags)

            # FM11: exact NVMe boot storage service/ID/SART metadata.
            exp_svc, exp_id, exp_sart = expected_sart[fam_id]
            self.assertEqual(fam.get("nvme_storage_service"), exp_svc, fam_id)
            self.assertEqual(fam.get("nvme_storage_id"), exp_id, fam_id)
            self.assertEqual(fam.get("nvme_boot_sart"), exp_sart, fam_id)

        # FM12: resolved CLI profiles expose complete, disjoint installer routing lists.
        res = run_cli("profile", "list", "--json")
        self.assertEqual(res.returncode, 0, res.stderr)
        for entry in json.loads(res.stdout)["profiles"]:
            sku = entry["sku"]
            fam_id = entry["family"]
            exp_svc, exp_id, exp_sart = expected_sart[fam_id]
            self.assertEqual(entry.get("nvme_storage_service"), exp_svc, sku)
            self.assertEqual(entry.get("nvme_storage_id"), exp_id, sku)
            self.assertEqual(entry.get("nvme_boot_sart"), exp_sart, sku)
            self.assertIn("WINDOWS=1", entry.get("aura_make_flags", []), sku)

            self.assertEqual(entry["installer_plan_version"], 1, sku)
            self.assertEqual(entry["installer_storage_drivers"], ["nvme"], sku)
            self.assertEqual(entry["installer_halext_drivers"], ["aic-hal"], sku)
            routed = [driver for stage in stages for driver in entry[f"installer_{stage}_drivers"]]
            self.assertCountEqual(routed, entry["drivers"], sku)
            packages = entry["installer_packages"]
            self.assertCountEqual(packages, entry["drivers"], sku)
            self.assertEqual(packages["nvme"], ["AppleNvme"], sku)
            self.assertEqual(packages["aic-hal"], ["AicHal"], sku)
            o_set = set(entry["installer_oobe_drivers"])
            p_set = set(entry["installer_post_setup_drivers"])
            self.assertIn("sep-attest", o_set, sku)
            self.assertIn("agx-wddm", p_set, f"{sku}: agx-wddm should be post_setup")
            self.assertIn("smc-gpio", o_set, f"{sku}: smc-gpio should be oobe")
            if "bcm-wifi" in entry["drivers"]:
                self.assertIn("bcm-wifi", o_set, sku)
                self.assertIn("bcm-bluetooth", o_set, sku)
                self.assertIn("dart", o_set, sku)
            if "centauri-wireless" in entry["drivers"]:
                self.assertIn("centauri-wireless", o_set, sku)
                self.assertEqual(packages["centauri-wireless"],
                                 ["AppleCentauriBus", "AppleCentauriWifi", "AppleCentauriBluetooth"], sku)
            if "centauri-hfp-audio" in entry["drivers"]:
                self.assertIn("centauri-hfp-audio", o_set, sku)
            if "mtp-hid" in entry["drivers"]:
                self.assertIn("mtp-hid", o_set, sku)
            if "spi3-diag" in entry["drivers"]:
                self.assertIn("spi3-diag", o_set, sku)


if __name__ == "__main__":
    unittest.main()
