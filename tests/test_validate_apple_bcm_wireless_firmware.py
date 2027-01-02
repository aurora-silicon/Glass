#!/usr/bin/env python3
# SPDX-License-Identifier: MIT

import hashlib
import importlib.util
import json
import tempfile
import unittest
from pathlib import Path


REPO = Path(__file__).resolve().parents[1]
SCRIPT = REPO / "tools" / "validate-apple-bcm-wireless-firmware.py"
SPEC = importlib.util.spec_from_file_location("wireless_validator", SCRIPT)
MODULE = importlib.util.module_from_spec(SPEC)
assert SPEC.loader is not None
SPEC.loader.exec_module(MODULE)


SOURCES = {
    "wifi_firmware": "tokara.trx",
    "wifi_nvram": "P-tokara-X3_M-WLMT_V-u__m-4.1.txt",
    "wifi_clm": "tokara.clmb",
    "wifi_txcap": "tokara.txcb",
    "wifi_calibration_msf": "wifi-calibration-msf.bin",
    "bluetooth_firmware": (
        "BCM4388C0_24.1.584.4702_PCIE_macOS_Willamette_Tokara_"
        "CLPC_3ANT_OS_USI_20260506.bin"
    ),
    "bluetooth_ptb": (
        "BCM4388C0_FinalV3_PCIE_macOS_Willamette_Tokara_CLPC_3ANT_"
        "OS_USI_K_R_20230707.ptb"
    ),
    "bluetooth_taurus_bf_calibration":
        "bluetooth-taurus-calibration-bf.bin",
    "bluetooth_taurus_calibration": "bluetooth-taurus-calibration.bin",
    "wifi_signature": "tokara.sig",
}


def valid_manifest(root: Path, *, include_signature=True):
    roles = list(MODULE.REQUIRED_ROLES)
    if include_signature:
        roles.append("wifi_signature")
    files = []
    for role in sorted(roles):
        path = f"payload/{role}.blob"
        content = (role + "\n").encode("ascii")
        destination = root / path
        destination.parent.mkdir(parents=True, exist_ok=True)
        destination.write_bytes(content)
        files.append(
            {
                "role": role,
                "path": path,
                "source_name": SOURCES[role],
                "sha256": hashlib.sha256(content).hexdigest(),
            }
        )
    return {
        "schema_version": 2,
        "machine": {
            "target": "J414s",
            "compatible": "apple,j414s",
            "board_type": "apple,tokara",
        },
        "pci": {
            "wifi": "14e4:4434",
            "bluetooth": "14e4:5f72",
            "chip": "BCM4388",
        },
        "otp": {
            "wifi_chip_revision": "B0",
            "wifi_module": "WLMT",
            "wifi_vendor": "u",
            "wifi_version": "4.1",
            "antenna_sku": "X3",
            "bluetooth_stepping": "c0",
            "bluetooth_vendor": "u",
        },
        "firmware_source": {"wifi_family": "C-4388__s-B0"},
        "files": files,
    }


def by_role(manifest, role):
    return next(entry for entry in manifest["files"] if entry["role"] == role)


def valid_j704_manifest(
    root: Path,
    *,
    vendor_code: str = "a",
    vendor_token: str = "AMKOR",
    device_root: str = r"\??\C:\NTASI\wireless",
):
    j704_sources = {
        "wifi_firmware": "linosa.trx",
        "wifi_nvram": f"P-linosa-X0_M-WLMT_V-{vendor_code}__m-4.9.txt",
        "wifi_clm": "linosa.clmb",
        "wifi_txcap": "linosa.txcb",
        "wifi_calibration_msf": "wifi-calibration-msf.bin",
        "wifi_signature": "linosa.sig",
        "bluetooth_firmware": (
            f"BCM4388C2_24.2.241.1935_PCIE_macOS_Willamette_Linosa_"
            f"CLPC_3ANT_OS_{vendor_token}_20260722.bin"
        ),
        "bluetooth_ptb": (
            f"BCM4388C2_Finalv1_PCIE_macOS_Willamette_Linosa_CLPC_3ANT_"
            f"OS_{vendor_token}_K_R_20250310.ptb"
        ),
        "bluetooth_taurus_bf_calibration": "bluetooth-taurus-calibration-bf.bin",
        "bluetooth_taurus_calibration": "bluetooth-taurus-calibration.bin",
    }
    prefix = device_root.rstrip("\\")
    files = []
    for role, src_name in j704_sources.items():
        leaf = f"{role}.bin"
        content = f"j704-{vendor_code}-{role}".encode("ascii")
        (root / leaf).write_bytes(content)
        files.append(
            {
                "role": role,
                "path": f"{prefix}\\{leaf}",
                "source_name": src_name,
                "sha256": hashlib.sha256(content).hexdigest(),
            }
        )
    return {
        "schema_version": 2,
        "machine": {
            "target": "J704",
            "compatible": "apple,j704",
            "board_type": "apple,linosa",
        },
        "pci": {
            "wifi": "14e4:4434",
            "bluetooth": "14e4:5f72",
            "chip": "BCM4388",
        },
        "otp": {
            "wifi_chip_revision": "C2",
            "wifi_module": "WLMT",
            "wifi_vendor": vendor_code,
            "wifi_version": "4.9",
            "antenna_sku": "X0",
            "bluetooth_stepping": "c2",
            "bluetooth_vendor": vendor_code,
        },
        "firmware_source": {"wifi_family": "C-4388__s-C2"},
        "files": files,
    }


class WirelessFirmwareValidatorTests(unittest.TestCase):
    def test_valid_target_matched_package_and_fallback_order(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            manifest = valid_manifest(root)
            verified = MODULE.validate_files(manifest, root)
            self.assertEqual(len(verified), len(MODULE.REQUIRED_ROLES) + 1)
            self.assertEqual(
                MODULE.asahi_wifi_board_candidates(manifest["otp"]),
                [
                    "apple,tokara-WLMT-u-4.1-X3",
                    "apple,tokara-WLMT-u-4.1",
                    "apple,tokara-WLMT-u",
                    "apple,tokara-WLMT",
                    "apple,tokara-X3",
                    "apple,tokara",
                ],
            )

    def test_miyake_ptb_is_not_accepted_for_tokara(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            manifest = valid_manifest(root)
            by_role(manifest, "bluetooth_firmware")["source_name"] = (
                "BCM4388B0_20.1.168.504_PCIE_macOS_Willamette_Tokara_"
                "CLPC_3ANT_OS_ES2p6-ES3_USI_20220302.bin"
            )
            by_role(manifest, "bluetooth_ptb")["source_name"] = (
                "BCM4388B0_P1_PCIE_macOS_Willamette_Miyake_CLPC_3ANT_"
                "OS_ES2p6-ES3_USI_K_R_20211117.ptb"
            )
            manifest["otp"]["bluetooth_stepping"] = "b0"
            with self.assertRaisesRegex(ValueError, "board-matched Tokara"):
                MODULE.validate_files(manifest, root)

    def test_nvram_selectors_must_match_target_otp(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            manifest = valid_manifest(root)
            manifest["otp"]["wifi_version"] = "3.5"
            with self.assertRaisesRegex(ValueError, "wifi_nvram version"):
                MODULE.validate_files(manifest, root)

    def test_both_bluetooth_calibration_roles_are_mandatory(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            manifest = valid_manifest(root)
            manifest["files"] = [
                entry for entry in manifest["files"]
                if entry["role"] != "bluetooth_taurus_calibration"
            ]
            with self.assertRaisesRegex(
                ValueError, "missing roles: bluetooth_taurus_calibration"
            ):
                MODULE.validate_files(manifest, root)

    def test_old_hash_only_schema_is_rejected(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            manifest = valid_manifest(root)
            manifest["schema_version"] = 1
            with self.assertRaisesRegex(ValueError, "schema_version must be 2"):
                MODULE.validate_files(manifest, root)

    def test_unproven_bluetooth_vendor_mapping_is_rejected(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            manifest = valid_manifest(root)
            manifest["otp"]["bluetooth_vendor"] = "x"
            with self.assertRaisesRegex(ValueError, "no proven.*mapping"):
                MODULE.validate_files(manifest, root)

    def test_valid_j704_linosa_amkor_and_usi_with_nt_device_paths(self):
        for vendor_code, vendor_token, dev_root in (
            ("a", "AMKOR", r"\??\C:\NTASI\wireless"),
            ("u", "USI", r"\??\C:\NTASI\wireless"),
            ("a", "AMKOR", r"\Device\HarddiskVolume3\NTASI\wireless"),
        ):
            with self.subTest(vendor=vendor_code, device_root=dev_root):
                with tempfile.TemporaryDirectory() as temporary:
                    root = Path(temporary)
                    manifest = valid_j704_manifest(
                        root,
                        vendor_code=vendor_code,
                        vendor_token=vendor_token,
                        device_root=dev_root,
                    )
                    verified = MODULE.validate_files(
                        manifest, root, device_root=dev_root
                    )
                    self.assertEqual(len(verified), 10)
                    self.assertEqual(
                        MODULE.asahi_wifi_board_candidates(
                            manifest["otp"], "apple,linosa"
                        )[0],
                        f"apple,linosa-WLMT-{vendor_code}-4.9-X0",
                    )

    def test_j704_rejects_tokara_bluetooth_or_escaping_nt_path(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            manifest = valid_manifest(root)
            manifest["machine"] = {
                "target": "J704",
                "compatible": "apple,j704",
                "board_type": "apple,linosa",
            }
            for role, fixed in (
                ("wifi_firmware", "linosa.trx"),
                ("wifi_clm", "linosa.clmb"),
                ("wifi_txcap", "linosa.txcb"),
                ("wifi_signature", "linosa.sig"),
            ):
                by_role(manifest, role)["source_name"] = fixed
            by_role(manifest, "wifi_nvram")["source_name"] = (
                "P-linosa-X3_M-WLMT_V-u__m-4.1.txt"
            )
            with self.assertRaisesRegex(ValueError, "board-matched Linosa"):
                MODULE.validate_files(manifest, root)

        # Escaping NT and relative paths plus symlink escapes must fail closed.
        for bad_path, pattern in (
            (r"\??\C:\foo\..\evil.bin", "traversal"),
            (r"\??\C:\NTASI\wireless\..\wifi_firmware.bin", "traversal"),
            (r"\??\C:\NTASI\.\wireless\wifi_firmware.bin", "traversal"),
            (r"\??\C:\NTASI\wireless\..", "traversal"),
            ("../evil.bin", "traversal|escapes"),
        ):
            with self.subTest(bad_path=bad_path):
                with tempfile.TemporaryDirectory() as temporary:
                    root = Path(temporary)
                    pkg = root / "pkg"
                    pkg.mkdir()
                    (root / "evil.bin").write_bytes(b"j704-a-wifi_firmware")
                    manifest = valid_j704_manifest(pkg)
                    by_role(manifest, "wifi_firmware")["path"] = bad_path
                    with self.assertRaisesRegex(ValueError, pattern):
                        MODULE.validate_files(manifest, pkg)

        # Symlink inside package root pointing outside must fail closed.
        with tempfile.TemporaryDirectory() as temporary:
            outer = Path(temporary)
            pkg = outer / "pkg"
            pkg.mkdir()
            outside = outer / "outside.bin"
            outside.write_bytes(b"j704-a-wifi_firmware")
            manifest = valid_j704_manifest(pkg)
            target = pkg / "wifi_firmware.bin"
            target.unlink()
            target.symlink_to(outside)
            with self.assertRaisesRegex(ValueError, "symlink|escapes"):
                MODULE.validate_files(manifest, pkg)

    def test_nt_path_rejects_arbitrary_system_dirs_and_mismatched_prefixes(self):
        # Mixed Windows system directory with valid AuroraSilicon prefix.
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            manifest = valid_j704_manifest(
                root, device_root=r"\??\C:\AuroraSilicon\wireless"
            )
            by_role(manifest, "wifi_firmware")["path"] = (
                r"\??\C:\Windows\System32\wifi_firmware.bin"
            )
            with self.assertRaisesRegex(ValueError, "system directory|prefix"):
                MODULE.validate_files(manifest, root)

        # Two different non-system NT prefixes across roles must fail closed.
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            manifest = valid_j704_manifest(
                root, device_root=r"\??\C:\AuroraSilicon\wireless"
            )
            by_role(manifest, "wifi_firmware")["path"] = (
                r"\??\C:\OtherBundle\wireless\wifi_firmware.bin"
            )
            with self.assertRaisesRegex(ValueError, "prefix|does not match"):
                MODULE.validate_files(manifest, root)

        # Every role targeting a forbidden Windows system directory must still fail.
        for sys_root in (
            r"\??\C:\Windows\System32",
            r"\??\C:\WINDOWS\Temp",
            r"\Device\HarddiskVolume3\Windows\System32",
            r"\??\C:\Program Files\wireless",
        ):
            with self.subTest(sys_root=sys_root):
                with tempfile.TemporaryDirectory() as temporary:
                    root = Path(temporary)
                    manifest = valid_j704_manifest(root, device_root=sys_root)
                    with self.assertRaisesRegex(ValueError, "system directory"):
                        MODULE.validate_files(manifest, root)

        # Explicit device_root mismatch must fail closed.
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            manifest = valid_j704_manifest(
                root, device_root=r"\??\C:\AuroraSilicon\wireless"
            )
            with self.assertRaisesRegex(ValueError, "device-root|prefix"):
                MODULE.validate_files(
                    manifest, root, device_root=r"\??\C:\NTASI\wireless"
                )

        # Mixing NT paths and relative paths in the same manifest must fail closed.
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            manifest = valid_j704_manifest(root)
            by_role(manifest, "wifi_firmware")["path"] = "wifi_firmware.bin"
            with self.assertRaisesRegex(ValueError, "mixes NT|relative"):
                MODULE.validate_files(manifest, root)

        # Passing explicit device_root for a relative-path manifest must fail closed.
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            manifest = valid_manifest(root)
            with self.assertRaisesRegex(ValueError, "NT object-manager|device-root"):
                MODULE.validate_files(
                    manifest, root, device_root=r"\??\C:\NTASI\wireless"
                )

    def test_nt_path_rejects_trailing_backslash_ads_control_chars_and_malformed_paths(self):
        bad_paths = [
            ("trailing_backslash", r"\??\C:\AuroraSilicon\wireless\wifi_firmware.bin" + "\\", "trailing backslash"),
            ("ntfs_ads_leaf", r"\??\C:\AuroraSilicon\wireless\wifi_firmware.bin:stream", "NTFS ADS"),
            ("ntfs_ads_data", r"\??\C:\AuroraSilicon\wireless\wifi_firmware.bin::$DATA", "NTFS ADS"),
            ("ntfs_ads_parent", r"\??\C:\AuroraSilicon:ads\wireless\wifi_firmware.bin", "NTFS ADS"),
            ("control_nul", "\\??\\C:\\AuroraSilicon\\wireless\\wifi_firmware\x00.bin", "control characters"),
            ("control_lf", "\\??\\C:\\AuroraSilicon\\wireless\\wifi_firmware\n.bin", "control characters"),
            ("control_us", "\\??\\C:\\AuroraSilicon\\wireless\\wifi_firmware\x1f.bin", "control characters"),
            ("control_del", "\\??\\C:\\AuroraSilicon\\wireless\\wifi_firmware\x7f.bin", "control characters"),
            ("forward_slash", r"\??\C:\AuroraSilicon/wireless\wifi_firmware.bin", "uses '/'"),
            ("double_backslash", r"\??\C:\AuroraSilicon\\wireless\wifi_firmware.bin", "empty path segment"),
            ("bare_drive_root", r"\??\C:\wifi_firmware.bin", "drive and subdirectory"),
            ("bare_device_root", r"\Device\HarddiskVolume3\wifi_firmware.bin", "device object and subdirectory"),
            ("unc_root", r"\??\UNC\server\share\wifi_firmware.bin", "valid.*prefix"),
            ("trailing_dot", r"\??\C:\AuroraSilicon\wireless\wifi_firmware.bin.", "trailing space or dot"),
            ("trailing_space", r"\??\C:\AuroraSilicon\wireless\wifi_firmware.bin ", "trailing space or dot"),
            ("dos_reserved_leaf", r"\??\C:\AuroraSilicon\wireless\NUL", "reserved Windows device"),
            ("overlong_path", r"\??\C:\AuroraSilicon\wireless" + "\\" + ("a" * 240) + ".bin", "maximum NT path length"),
        ]
        for label, bad_path, pattern in bad_paths:
            with self.subTest(case=label, path=bad_path):
                with tempfile.TemporaryDirectory() as temporary:
                    root = Path(temporary)
                    manifest = valid_j704_manifest(
                        root, device_root=r"\??\C:\AuroraSilicon\wireless"
                    )
                    by_role(manifest, "wifi_firmware")["path"] = bad_path
                    with self.assertRaisesRegex(ValueError, pattern):
                        MODULE.validate_files(manifest, root)

        # Relative paths with backslashes, ADS colons, or control chars must fail.
        for label, bad_rel, pattern in (
            ("leading_backslash", r"\Windows\System32\wifi_firmware.blob", "escapes"),
            ("ads_colon", "payload/wifi_firmware.blob:stream", "NTFS ADS"),
            ("control_char", "payload/wifi_firmware\x01.blob", "control characters"),
            ("trailing_slash", "payload/wifi_firmware.blob/", "trailing slash"),
        ):
            with self.subTest(case=label, path=bad_rel):
                with tempfile.TemporaryDirectory() as temporary:
                    root = Path(temporary)
                    manifest = valid_manifest(root)
                    by_role(manifest, "wifi_firmware")["path"] = bad_rel
                    with self.assertRaisesRegex(ValueError, pattern):
                        MODULE.validate_files(manifest, root)


if __name__ == "__main__":
    unittest.main()
