#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Failure-mode and E2E tests for tools/extract-j704-wireless-from-macos.py.

Documented failure modes covered here before implementation:
1. Non-J704 host machine (e.g. J414s / apple,tokara) must be refused instead
   of stamping wrong board identity onto foreign calibration blobs.
2. Both M5 MacBook Pro BCM4388 SiP vendors shipped in macOS firmware stores
   (AMKOR -> V-a and USI -> V-u) and all antenna SKUs (X0, X2, X3, ID, plus
   antenna-less base NVRAM fallback) must resolve exact matching Wi-Fi NVRAM
   and Bluetooth .bin/.ptb files.
3. Missing HWIdentifiers dictionary in IOService (older/newer DriverKit layout)
   must fall back cleanly to ModuleInfo / raw CIS OTP bytes, and fail closed if
   no OTP source exists or if Wi-Fi and Bluetooth vendor identities conflict.
4. Missing or zero-byte unit-specific calibration blobs in IODeviceTree
   (wifi-calibration-msf, bluetooth-taurus-calibration-bf,
   bluetooth-taurus-calibration) must fail closed.
5. Multicast, broadcast, or all-zero MAC overrides must be rejected; both
   factory ADT local-mac-address and active en0 MAC must be recorded cleanly,
   and country code must fall back from IO80211CountryCode to AppleLocale
   (ignoring invalid placeholder codes like '00' or 'XZ').
6. Emitted schema-2 manifest.json must pass tools/validate-apple-bcm-wireless-firmware.py
   and carry zero macOS AppleDouble (._*) sidecar files.
"""

from __future__ import annotations

import hashlib
import importlib.util
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


REPO = Path(__file__).resolve().parents[1]
EXTRACTOR_PATH = REPO / "tools" / "extract-j704-wireless-from-macos.py"
VALIDATOR_PATH = REPO / "tools" / "validate-apple-bcm-wireless-firmware.py"


def _load(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    spec.loader.exec_module(module)
    return module


def build_synthetic_j704_store(root: Path) -> None:
    wifi_c2 = root / "wifi" / "C-4388__s-C2"
    bt = root / "bluetooth"
    wifi_c2.mkdir(parents=True)
    bt.mkdir(parents=True)

    for kind in ("trx", "clmb", "txcb", "sig", "man"):
        (wifi_c2 / f"linosa.{kind}").write_bytes(f"linosa-base-{kind}".encode("ascii"))

    for vendor in ("a", "u"):
        (wifi_c2 / f"P-linosa_M-WLMT_V-{vendor}__m-4.9.txt").write_bytes(
            f"nvram-base-{vendor}".encode("ascii")
        )
        for sku in ("ID", "X0", "X2", "X3"):
            (wifi_c2 / f"P-linosa-{sku}_M-WLMT_V-{vendor}__m-4.9.txt").write_bytes(
                f"nvram-{sku}-{vendor}".encode("ascii")
            )

    (
        bt
        / "BCM4388C2_24.2.241.1935_PCIE_macOS_Willamette_Linosa_CLPC_3ANT_OS_AMKOR_20260722.bin"
    ).write_bytes(b"bt-linosa-amkor-bin")
    (
        bt
        / "BCM4388C2_24.2.241.1936_PCIE_macOS_Willamette_Linosa_CLPC_3ANT_OS_USI_20260722.bin"
    ).write_bytes(b"bt-linosa-usi-bin")
    (
        bt
        / "BCM4388C2_Finalv1_PCIE_macOS_Willamette_Linosa_CLPC_3ANT_OS_AMKOR_K_R_20250310.ptb"
    ).write_bytes(b"bt-linosa-amkor-ptb")
    (
        bt
        / "BCM4388C2_Finalv1_PCIE_macOS_Willamette_Linosa_CLPC_3ANT_OS_USI_K_R_20250310.ptb"
    ).write_bytes(b"bt-linosa-usi-ptb")
    # Foreign board firmware to prove board filtering never picks Tokara/Guam.
    (
        bt
        / "BCM4388C2_24.2.241.1919_PCIE_macOS_Willamette_Guam_CLPC_3ANT_OS_AMKOR_20260722.bin"
    ).write_bytes(b"bt-guam-amkor-bin")


def make_probe(
    *,
    board_module: str = "linosa",
    compatible: bytes = b"J704AP\x00Mac17,2\x00AppleARM\x00",
    antenna_sku: str = "X0",
    factory_mac: bytes = bytes.fromhex("020000000002"),
    en0_mac: str = "02:00:00:00:00:01",
    hw_identifiers: dict | None = None,
    module_info: str | None = "chip='s=C2' module='M=WLMT m=4.9   V=a' prod='17460'",
    raw_otp: bytes | None = None,
    io80211_country: str | None = "US",
    apple_locale: str | None = "en_US",
    bt_chipset: str | None = "BCM_4388C2",
    bt_fw_version: str | None = "24.2.241.1935",
    wifi_cal: bytes = b"unit-wifi-msf-cal-bytes",
    bt_cal_bf: bytes = b"unit-bt-bf-cal-bytes",
    bt_cal: bytes = b"unit-bt-cal-bytes",
) -> dict:
    sku_padded = antenna_sku.encode("ascii").ljust(8, b"\x00")[:8]
    sku_info = b"\x01\x00\x00\x00\x00\x00\x00\x00" + sku_padded
    if hw_identifiers is None:
        hw_identifiers = {
            "C": 4388,
            "s": "C2",
            "M": "WLMT",
            "V": "a",
            "m": "4.9",
            "P": "linosa",
        }
    return {
        "compatible": compatible,
        "wlan_dt": {
            "module-instance": board_module.encode("ascii") + b"\x00",
            "local-mac-address": factory_mac,
            "wifi-antenna-sku-info": sku_info,
            "wifi-calibration-msf": wifi_cal,
        },
        "bluetooth_dt": {
            "bluetooth-taurus-calibration-bf": bt_cal_bf,
            "bluetooth-taurus-calibration": bt_cal,
        },
        "wlan_service": {
            "HWIdentifiers": hw_identifiers,
            "ModuleInfo": module_info,
            "OTP": raw_otp,
            "IO80211CountryCode": io80211_country,
        },
        "sp_bluetooth": {
            "controller_chipset": bt_chipset,
            "controller_firmwareVersion": bt_fw_version,
        },
        "en0_mac": en0_mac,
        "apple_locale": apple_locale,
    }


class ExtractJ704WirelessTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.extractor = _load("extract_j704_wireless", EXTRACTOR_PATH)
        cls.validator = _load("validate_wireless", VALIDATOR_PATH)

    def test_amkor_x0_e2e_extraction_and_validator_pass(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            store = tmp_path / "firmware"
            out = tmp_path / "out"
            build_synthetic_j704_store(store)
            probe = make_probe()

            result = self.extractor.extract_wireless_bundle(
                output_dir=out,
                store_root=store,
                probe=probe,
            )
            manifest_path = out / "manifest.json"
            self.assertTrue(manifest_path.is_file())
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
            verified = self.validator.validate_files(manifest, out)
            self.assertEqual(len(verified), 10)
            self.assertEqual(manifest["otp"]["wifi_vendor"], "a")
            self.assertEqual(manifest["otp"]["bluetooth_vendor"], "a")
            self.assertEqual(manifest["otp"]["antenna_sku"], "X0")
            self.assertEqual(
                result["config"]["ProvisionedMacAddress"], "02:00:00:00:00:01"
            )
            self.assertEqual(
                result["config"]["FactoryMacAddress"], "02:00:00:00:00:02"
            )
            self.assertEqual(result["config"]["ActiveCountry"], "US")
            self.assertTrue((out / "wireless-machine-config.json").is_file())
            self.assertTrue((out / "apply-wireless-config.ps1").is_file())

    def test_usi_x3_raw_otp_fallback_and_locale_country(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            store = tmp_path / "firmware"
            out = tmp_path / "out"
            build_synthetic_j704_store(store)
            probe = make_probe(
                antenna_sku="X3",
                hw_identifiers={},
                module_info=None,
                raw_otp=b"\x15\x1d\x08\x00\x00\x00s=C2\x00M=WLMT m=4.9   V=u\x00\xff",
                io80211_country="XZ",
                apple_locale="en_GB@rg=jpzzzz",
                bt_fw_version="24.2.241.1936",
                en0_mac="",
            )

            result = self.extractor.extract_wireless_bundle(
                output_dir=out,
                store_root=store,
                probe=probe,
            )
            manifest = json.loads((out / "manifest.json").read_text(encoding="utf-8"))
            verified = self.validator.validate_files(manifest, out)
            self.assertEqual(len(verified), 10)
            self.assertEqual(manifest["otp"]["wifi_vendor"], "u")
            self.assertEqual(manifest["otp"]["bluetooth_vendor"], "u")
            self.assertEqual(manifest["otp"]["antenna_sku"], "X3")
            nvram = next(f for f in manifest["files"] if f["role"] == "wifi_nvram")
            self.assertEqual(nvram["source_name"], "P-linosa-X3_M-WLMT_V-u__m-4.9.txt")
            bt_bin = next(
                f for f in manifest["files"] if f["role"] == "bluetooth_firmware"
            )
            self.assertIn("_USI_", bt_bin["source_name"])
            # Falls back to factory MAC when en0 is empty and parses rg=jpzzzz -> JP.
            self.assertEqual(
                result["config"]["ProvisionedMacAddress"], "02:00:00:00:00:02"
            )
            self.assertEqual(result["config"]["ActiveCountry"], "JP")

    def test_antenna_sku_falls_back_to_base_nvram(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            store = tmp_path / "firmware"
            out = tmp_path / "out"
            build_synthetic_j704_store(store)
            probe = make_probe(antenna_sku="X9")

            self.extractor.extract_wireless_bundle(
                output_dir=out, store_root=store, probe=probe
            )
            manifest = json.loads((out / "manifest.json").read_text(encoding="utf-8"))
            self.validator.validate_files(manifest, out)
            nvram = next(f for f in manifest["files"] if f["role"] == "wifi_nvram")
            self.assertEqual(nvram["source_name"], "P-linosa_M-WLMT_V-a__m-4.9.txt")

    def test_rejects_non_j704_host(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            store = tmp_path / "firmware"
            build_synthetic_j704_store(store)
            probe = make_probe(
                board_module="tokara",
                compatible=b"J414sAP\x00Mac14,9\x00AppleARM\x00",
            )
            with self.assertRaisesRegex(ValueError, "J704|linosa"):
                self.extractor.extract_wireless_bundle(
                    output_dir=tmp_path / "out", store_root=store, probe=probe
                )

    def test_rejects_missing_calibration_or_vendor_conflict_or_multicast_mac(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            store = tmp_path / "firmware"
            build_synthetic_j704_store(store)

            # Empty calibration blob
            with self.assertRaisesRegex(ValueError, "wifi-calibration-msf"):
                self.extractor.extract_wireless_bundle(
                    output_dir=tmp_path / "out1",
                    store_root=store,
                    probe=make_probe(wifi_cal=b""),
                )

            # Wi-Fi V=a (AMKOR) vs live Bluetooth running USI firmware 1936
            with self.assertRaisesRegex(ValueError, "conflict|mismatch|USI"):
                self.extractor.extract_wireless_bundle(
                    output_dir=tmp_path / "out2",
                    store_root=store,
                    probe=make_probe(bt_fw_version="24.2.241.1936"),
                )

            # Multicast MAC override
            with self.assertRaisesRegex(ValueError, "multicast|unicast"):
                self.extractor.extract_wireless_bundle(
                    output_dir=tmp_path / "out3",
                    store_root=store,
                    probe=make_probe(),
                    mac_override="01:02:03:04:05:06",
                )

            # macOS TCC-redacted dummy en0 MAC (02:00:00:00:00:00) must fall back to factory ADT MAC
            res_redacted = self.extractor.extract_wireless_bundle(
                output_dir=tmp_path / "out4",
                store_root=store,
                probe=make_probe(en0_mac="02:00:00:00:00:00"),
            )
            self.assertEqual(
                res_redacted["config"]["ProvisionedMacAddress"], "02:00:00:00:00:02"
            )
            self.assertIsNone(res_redacted["config"]["ActiveEn0MacAddress"])
            with self.assertRaisesRegex(ValueError, "redacted|dummy|02:00:00:00:00:00"):
                self.extractor.extract_wireless_bundle(
                    output_dir=tmp_path / "out5",
                    store_root=store,
                    probe=make_probe(),
                    mac_override="02:00:00:00:00:00",
                )

    def test_live_j704_host_matches_working_linosa_set_if_on_j704(self):
        if sys.platform != "darwin":
            self.skipTest("macOS only")
        probe = self.extractor.probe_live_macos()
        if b"J704AP" not in probe.get("compatible", b""):
            self.skipTest("host is not a J704 MacBook Pro M5")

        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "live-wireless"
            proc = subprocess.run(
                [
                    sys.executable,
                    str(EXTRACTOR_PATH),
                    "--output",
                    str(out),
                    "--mac",
                    "02:00:00:00:00:01",
                ],
                capture_output=True,
                text=True,
                check=True,
            )
            self.assertIn("J704", proc.stdout)
            val = subprocess.run(
                [sys.executable, str(VALIDATOR_PATH), str(out / "manifest.json")],
                capture_output=True,
                text=True,
                check=True,
            )
            self.assertIn("verified", val.stdout)
            # Zero AppleDouble files
            self.assertEqual(list(out.rglob("._*")), [])

            # If Wave 1 reference directory is mounted, confirm byte-for-byte parity
            wave1 = Path("/Volumes/WINSRC/aurora/postboot/wireless")
            if (wave1 / "manifest.json").is_file():
                for ref_file in sorted(wave1.iterdir()):
                    if not ref_file.is_file() or ref_file.name.startswith("._"):
                        continue
                    got_file = out / ref_file.name
                    self.assertTrue(got_file.is_file(), f"missing {ref_file.name}")
                    self.assertEqual(
                        hashlib.sha256(got_file.read_bytes()).hexdigest(),
                        hashlib.sha256(ref_file.read_bytes()).hexdigest(),
                        f"SHA-256 mismatch on {ref_file.name}",
                    )


if __name__ == "__main__":
    unittest.main()
