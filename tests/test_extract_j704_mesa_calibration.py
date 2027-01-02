#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Failure-mode and E2E tests for tools/extract-j704-mesa-calibration.py.

[INPUT]: depends on tools/extract-j704-mesa-calibration.py via importlib
[OUTPUT]: verifies FDR3 comb { fdrd, secb } DER wire format and fail-closed checks
[POS]: host unit test suite in Glass/tests guarding J704 Touch ID factory extraction

Documented failure modes covered here before implementation:
1. Standalone IMG4 factory records (MSRk-00003356-* and FSC2-00003356-*) are NOT
   accepted raw by SEP SBIO (0x86 SENSOR_ROOT_KEY, 0x5B LOAD_CALIBRATION src=6);
   they must be rebuilt into definite-length minimal DER:
     comb { fdrd: OCTET_STRING(IMG4 { IM4P, [0] seal }), secb: OCTET_STRING(trust) }
   matching linux/drivers/soc/apple/sensor_factory.rs byte-for-byte.
2. Already-combined calibration records (FSCl-* / pre-combined FSC2-*) must be
   structurally validated and emitted unchanged without double-wrapping.
3. Missing trustobject-current must fall back cleanly when a single named
   trustobject-<SHA256> exists and matches its filename digest, and fail closed
   when multiple trust bundles exist without trustobject-current or on digest mismatch.
4. Non-J704 host machines, missing biosensor,mesa IODeviceTree nodes, failed
   MesaSelfTest, or sensor-id prefix mismatches against factory filenames must
   fail closed.
5. Mismatched sensor suffixes between MSRk-* and FSC2-*, missing or duplicate
   MSRk/FSC2/seal records, wrong inner IM4P fourcc, unsealed IM4P (SHA-384/SHA-256
   absent from seal IM4M), or non-minimal DER lengths must fail closed.
6. Output directory must reject pre-existing symlinks on output_dir and output
   files, write pure bytes atomically via 0600 temp files opened with
   O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW (tolerating FAT32/ExFAT fchmod limits
   and cleaning up temp files on error), leave zero AppleDouble (._*) sidecars,
   and emit a per-Mac non-sharing warning in CLI output.
7. Pre-combined comb calibration records must verify that secb is a valid
   non-empty minimal DER SEQUENCE, that the inner IM4P digest is sealed by the
   inner [0] IM4M manifest, and that the inner IM4P fourcc matches the source
   filename prefix (FSCl vs FSC2).
8. Factory-dir reads must bound I/O to RECORD_MAX + 1 directly on the open fd
   without unbounded read_bytes(), reject symlinks on factory entries (while
   allowing trustobject-current symlinks only when they resolve to a regular
   file strictly inside factory_dir), enforce strict 64-char ASCII hex on
   trustobject-* names, and require a non-empty suffix on seal-*.
9. Live macOS ioreg probing must invoke /usr/sbin/ioreg with an explicit timeout
   and validate plist list structure, and CLI main() must catch OSError,
   CalledProcessError, TimeoutExpired, and InvalidFileException cleanly without
   printing a Python traceback.
"""

from __future__ import annotations

import contextlib
import errno
import hashlib
import importlib.util
import io
import os
import plistlib
import stat
import subprocess
import sys
import tempfile
import unittest
from unittest import mock
from pathlib import Path


REPO = Path(__file__).resolve().parents[1]
EXTRACTOR_PATH = REPO / "tools" / "extract-j704-mesa-calibration.py"

SYNTHETIC_SENSOR_SUFFIX = "00003356-00112233445566778899AABBCCDDEEFF"
SYNTHETIC_SEAL_NAME = "seal-00008142-0123456789ABCDEF"

TAG_OCTET = 0x04
TAG_IA5 = 0x16
TAG_SEQ = 0x30
TAG_CTX0 = 0xA0


def _load_extractor():
    spec = importlib.util.spec_from_file_location(
        "extract_j704_mesa_calibration", EXTRACTOR_PATH
    )
    if spec is None or spec.loader is None:
        raise RuntimeError(f"missing extractor at {EXTRACTOR_PATH}")
    module = importlib.util.module_from_spec(spec)
    # Dataclasses resolve postponed annotations through the module registry.
    sys.modules[spec.name] = module
    try:
        spec.loader.exec_module(module)
    except BaseException:
        sys.modules.pop(spec.name, None)
        raise
    return module


def der_tlv(tag: int, content: bytes) -> bytes:
    n = len(content)
    if n < 0x80:
        hdr = bytes([tag, n])
    else:
        raw_len = n.to_bytes((n.bit_length() + 7) // 8, "big")
        hdr = bytes([tag, 0x80 | len(raw_len)]) + raw_len
    return hdr + content


def der_ia5(text: bytes) -> bytes:
    return der_tlv(TAG_IA5, text)


def der_octet(data: bytes) -> bytes:
    return der_tlv(TAG_OCTET, data)


def der_seq(*items: bytes) -> bytes:
    return der_tlv(TAG_SEQ, b"".join(items))


def make_im4p(fourcc: bytes, version: bytes, payload: bytes) -> bytes:
    return der_seq(der_ia5(b"IM4P"), der_ia5(fourcc), der_ia5(version), der_octet(payload))


def make_im4m(*digests: bytes) -> bytes:
    body = [der_ia5(b"IM4M"), der_tlv(0x02, b"\x00")]
    for d in digests:
        body.append(der_octet(d))
    return der_seq(*body)


def make_standalone_img4(im4p: bytes, station_im4m: bytes) -> bytes:
    return der_seq(der_ia5(b"IMG4"), im4p, der_tlv(TAG_CTX0, station_im4m))


def make_combined_record(im4p: bytes, seal: bytes, trust: bytes) -> bytes:
    inner_img4 = der_seq(der_ia5(b"IMG4"), im4p, der_tlv(TAG_CTX0, seal))
    fdrd = der_seq(der_ia5(b"fdrd"), der_octet(inner_img4))
    secb = der_seq(der_ia5(b"secb"), der_octet(trust))
    return der_seq(der_ia5(b"comb"), fdrd, secb)


def make_probe(
    *,
    compatible: bytes = b"J704AP\x00Mac17,2\x00AppleARM\x00",
    target_type: bytes = b"J704\x00",
    mesa_compatible: bytes = b"biosensor,mesa\x00",
    sensor_id: bytes = b"V3\x00\x00",
    self_test: str | bytes | None = "OK",
) -> dict:
    mesa_dt: dict[str, object] = {
        "compatible": mesa_compatible,
        "sensor-id": sensor_id,
    }
    if self_test is not None:
        mesa_dt["MesaSelfTest"] = self_test
    return {
        "compatible": compatible,
        "target_type": target_type,
        "mesa_dt": mesa_dt,
    }


def populate_synthetic_factory_dir(
    root: Path,
    *,
    sensor_suffix: str = SYNTHETIC_SENSOR_SUFFIX,
    cal_kind: str = "FSC2",
    precombined_cal: bool = False,
    include_current: bool = True,
) -> dict[str, bytes]:
    root.mkdir(parents=True, exist_ok=True)
    msrk_im4p = make_im4p(b"MSRk", b"1.0", b"\xaa" * 64)
    cal_fourcc = cal_kind.encode("ascii")
    cal_im4p = make_im4p(cal_fourcc, b"2.0", b"\x55" * 512)
    station_im4m = make_im4m(b"\x11" * 48)
    seal = make_im4m(
        hashlib.sha384(msrk_im4p).digest(),
        hashlib.sha384(cal_im4p).digest(),
    )
    trust = der_seq(der_ia5(b"TRST"), der_octet(b"\x22" * 128))
    trust_hex = hashlib.sha256(trust).hexdigest().upper()

    msrk_file = make_standalone_img4(msrk_im4p, station_im4m)
    if precombined_cal:
        cal_file = make_combined_record(cal_im4p, seal, trust)
    else:
        cal_file = make_standalone_img4(cal_im4p, station_im4m)

    (root / f"MSRk-{sensor_suffix}").write_bytes(msrk_file)
    (root / f"{cal_kind}-{sensor_suffix}").write_bytes(cal_file)
    (root / SYNTHETIC_SEAL_NAME).write_bytes(seal)
    (root / f"trustobject-{trust_hex}").write_bytes(trust)
    if include_current:
        (root / "trustobject-current").write_bytes(trust)
    # Unrelated factory files must be ignored without tripping ambiguity checks.
    (root / "FdrInfo-00008142").write_bytes(b"unrelated")
    return {
        "msrk_im4p": msrk_im4p,
        "cal_im4p": cal_im4p,
        "seal": seal,
        "trust": trust,
        "expected_msrk": make_combined_record(msrk_im4p, seal, trust),
        "expected_cal": make_combined_record(cal_im4p, seal, trust),
    }


class ExtractJ704MesaCalibrationTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.extractor = _load_extractor()

    def test_standalone_fsc2_and_msrk_resealed_e2e(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            factory = tmp_path / "com.apple.factorydata"
            out = tmp_path / "out"
            expected = populate_synthetic_factory_dir(factory)

            result = self.extractor.extract_mesa_calibration(
                output_dir=out,
                factory_dir=factory,
                probe=make_probe(),
            )
            msrk_out = out / "msrk-j704.bin"
            cal_out = out / "mesacal-j704.bin"
            self.assertTrue(msrk_out.is_file())
            self.assertTrue(cal_out.is_file())
            self.assertEqual(
                sorted(p.name for p in out.iterdir()),
                ["mesacal-j704.bin", "msrk-j704.bin"],
            )
            self.assertEqual(msrk_out.read_bytes(), expected["expected_msrk"])
            self.assertEqual(cal_out.read_bytes(), expected["expected_cal"])
            self.assertEqual(result["board_tag"], "j704")
            self.assertEqual(result["sensor_id"], "V3")
            self.assertEqual(result["sensor_prefix"], "00003356")
            self.assertTrue(result["resealed_calibration"])
            self.assertEqual(
                result["msrk_sha256"],
                hashlib.sha256(expected["expected_msrk"]).hexdigest(),
            )
            self.assertEqual(
                result["mesacal_sha256"],
                hashlib.sha256(expected["expected_cal"]).hexdigest(),
            )

    def test_already_combined_fscl_passes_through_unchanged(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            factory = tmp_path / "com.apple.factorydata"
            out = tmp_path / "out"
            expected = populate_synthetic_factory_dir(
                factory, cal_kind="FSCl", precombined_cal=True
            )

            result = self.extractor.extract_mesa_calibration(
                output_dir=out,
                factory_dir=factory,
                probe=make_probe(),
            )
            self.assertFalse(result["resealed_calibration"])
            self.assertEqual((out / "mesacal-j704.bin").read_bytes(), expected["expected_cal"])
            self.assertEqual((out / "msrk-j704.bin").read_bytes(), expected["expected_msrk"])

    def test_fallback_to_single_named_trustobject_without_current(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            factory = tmp_path / "com.apple.factorydata"
            out = tmp_path / "out"
            expected = populate_synthetic_factory_dir(factory, include_current=False)

            self.extractor.extract_mesa_calibration(
                output_dir=out,
                factory_dir=factory,
                probe=make_probe(),
            )
            self.assertEqual((out / "msrk-j704.bin").read_bytes(), expected["expected_msrk"])

            # Adding a second named trustobject without trustobject-current is ambiguous.
            extra_trust = der_seq(der_ia5(b"TRST"), der_octet(b"\x33" * 64))
            extra_hex = hashlib.sha256(extra_trust).hexdigest().upper()
            (factory / f"trustobject-{extra_hex}").write_bytes(extra_trust)
            with self.assertRaisesRegex(ValueError, "ambiguous|trust"):
                self.extractor.extract_mesa_calibration(
                    output_dir=tmp_path / "out2",
                    factory_dir=factory,
                    probe=make_probe(),
                )

    def test_rejects_non_j704_host_or_failed_selftest_or_wrong_sensor_id(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            factory = tmp_path / "com.apple.factorydata"
            populate_synthetic_factory_dir(factory)

            with self.assertRaisesRegex(ValueError, "J704"):
                self.extractor.extract_mesa_calibration(
                    output_dir=tmp_path / "out_foreign",
                    factory_dir=factory,
                    probe=make_probe(
                        compatible=b"J414sAP\x00Mac14,9\x00AppleARM\x00",
                        target_type=b"J414s\x00",
                    ),
                )

            with self.assertRaisesRegex(ValueError, "MesaSelfTest"):
                self.extractor.extract_mesa_calibration(
                    output_dir=tmp_path / "out_selftest",
                    factory_dir=factory,
                    probe=make_probe(self_test="FAIL"),
                )

            with self.assertRaisesRegex(ValueError, "sensor-id|00003256"):
                self.extractor.extract_mesa_calibration(
                    output_dir=tmp_path / "out_sensor",
                    factory_dir=factory,
                    probe=make_probe(sensor_id=b"V2\x00\x00"),
                )

    def test_rejects_mismatched_suffixes_or_duplicate_or_missing_records(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            factory = tmp_path / "com.apple.factorydata"
            populate_synthetic_factory_dir(
                factory, sensor_suffix="00003356-AAAA"
            )
            # Replace FSC2 with a different sensor suffix.
            fsc2_a = factory / "FSC2-00003356-AAAA"
            fsc2_bytes = fsc2_a.read_bytes()
            fsc2_a.unlink()
            (factory / "FSC2-00003356-BBBB").write_bytes(fsc2_bytes)

            with self.assertRaisesRegex(ValueError, "mismatch|suffix"):
                self.extractor.extract_mesa_calibration(
                    output_dir=tmp_path / "out_mismatch",
                    factory_dir=factory,
                    probe=make_probe(),
                )

            # Duplicate calibration record must fail closed.
            (factory / "FSC2-00003356-AAAA").write_bytes(fsc2_bytes)
            with self.assertRaisesRegex(ValueError, "ambiguous|multiple"):
                self.extractor.extract_mesa_calibration(
                    output_dir=tmp_path / "out_dup",
                    factory_dir=factory,
                    probe=make_probe(),
                )

    def test_rejects_unsealed_im4p_or_trust_mismatch_or_nonminimal_der(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            factory = tmp_path / "com.apple.factorydata"
            populate_synthetic_factory_dir(factory)

            # 1) Seal manifest that does NOT cover MSRk/FSC2 IM4P digest must fail closed.
            unsealed = make_im4m(b"\x99" * 48)
            seal_path = factory / SYNTHETIC_SEAL_NAME
            good_seal = seal_path.read_bytes()
            seal_path.write_bytes(unsealed)
            with self.assertRaisesRegex(ValueError, "seal|digest"):
                self.extractor.extract_mesa_calibration(
                    output_dir=tmp_path / "out_unsealed",
                    factory_dir=factory,
                    probe=make_probe(),
                )
            seal_path.write_bytes(good_seal)

            # 2) Corrupted trustobject-current must fail closed.
            current_path = factory / "trustobject-current"
            good_trust = current_path.read_bytes()
            current_path.write_bytes(der_seq(der_ia5(b"TRST"), der_octet(b"\xff" * 32)))
            with self.assertRaisesRegex(ValueError, "trust"):
                self.extractor.extract_mesa_calibration(
                    output_dir=tmp_path / "out_bad_trust",
                    factory_dir=factory,
                    probe=make_probe(),
                )
            current_path.write_bytes(good_trust)

            # 3) Non-minimal DER length encoding (0x30 0x81 0x06 ...) must fail closed.
            bad_der = b"\x30\x81\x06" + der_ia5(b"IM4M")
            seal_path.write_bytes(bad_der)
            with self.assertRaisesRegex(ValueError, "DER|malformed"):
                self.extractor.extract_mesa_calibration(
                    output_dir=tmp_path / "out_bad_der",
                    factory_dir=factory,
                    probe=make_probe(),
                )

    def test_precombined_comb_validates_secb_im4m_digest_and_fourcc(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)

            # Valid pre-combined FSC2 passes through unchanged.
            factory_fsc2 = tmp_path / "factory_fsc2"
            expected_fsc2 = populate_synthetic_factory_dir(
                factory_fsc2, cal_kind="FSC2", precombined_cal=True
            )
            out_fsc2 = tmp_path / "out_fsc2"
            res = self.extractor.extract_mesa_calibration(
                output_dir=out_fsc2,
                factory_dir=factory_fsc2,
                probe=make_probe(),
            )
            self.assertFalse(res["resealed_calibration"])
            self.assertEqual(
                (out_fsc2 / "mesacal-j704.bin").read_bytes(),
                expected_fsc2["expected_cal"],
            )

            # Pre-combined FSCl testbed for tamper checks.
            factory = tmp_path / "factory_tamper"
            fixtures = populate_synthetic_factory_dir(
                factory, cal_kind="FSCl", precombined_cal=True
            )
            cal_path = factory / f"FSCl-{SYNTHETIC_SENSOR_SUFFIX}"

            # 1) Tampered secb (non-DER payload or trailing bytes) must fail closed.
            for bad_secb in (b"not-a-der-seq", fixtures["trust"] + b"\x00"):
                cal_path.write_bytes(
                    make_combined_record(fixtures["cal_im4p"], fixtures["seal"], bad_secb)
                )
                with self.assertRaisesRegex(ValueError, "DER|malformed"):
                    self.extractor.extract_mesa_calibration(
                        output_dir=tmp_path / "out_bad_secb",
                        factory_dir=factory,
                        probe=make_probe(),
                    )

            # 2) Tampered secb (empty DER SEQUENCE) must fail closed.
            cal_path.write_bytes(
                make_combined_record(fixtures["cal_im4p"], fixtures["seal"], b"\x30\x00")
            )
            with self.assertRaisesRegex(ValueError, "secb|empty|DER"):
                self.extractor.extract_mesa_calibration(
                    output_dir=tmp_path / "out_empty_secb",
                    factory_dir=factory,
                    probe=make_probe(),
                )

            # 3) Inner IM4P digest not sealed by inner [0] IM4M must fail closed.
            wrong_im4m = make_im4m(b"\x88" * 48)
            cal_path.write_bytes(
                make_combined_record(fixtures["cal_im4p"], wrong_im4m, fixtures["trust"])
            )
            with self.assertRaisesRegex(ValueError, "seal|digest"):
                self.extractor.extract_mesa_calibration(
                    output_dir=tmp_path / "out_unsealed_comb",
                    factory_dir=factory,
                    probe=make_probe(),
                )

            # 4) Mismatched fourcc: FSCl-* file holding comb with FSC2 IM4P must fail closed.
            fsc2_im4p = make_im4p(b"FSC2", b"2.0", b"\x66" * 256)
            fsc2_seal = make_im4m(
                hashlib.sha384(fixtures["msrk_im4p"]).digest(),
                hashlib.sha384(fsc2_im4p).digest(),
            )
            cal_path.write_bytes(
                make_combined_record(fsc2_im4p, fsc2_seal, fixtures["trust"])
            )
            with self.assertRaisesRegex(ValueError, "IM4P|malformed"):
                self.extractor.extract_mesa_calibration(
                    output_dir=tmp_path / "out_wrong_fourcc_fscl",
                    factory_dir=factory,
                    probe=make_probe(),
                )

            # 5) Mismatched fourcc in reverse: FSC2-* file holding comb with FSCl IM4P.
            cal_path.unlink()
            fsc2_path = factory / f"FSC2-{SYNTHETIC_SENSOR_SUFFIX}"
            fsc2_path.write_bytes(
                make_combined_record(
                    fixtures["cal_im4p"], fixtures["seal"], fixtures["trust"]
                )
            )
            with self.assertRaisesRegex(ValueError, "IM4P|malformed"):
                self.extractor.extract_mesa_calibration(
                    output_dir=tmp_path / "out_wrong_fourcc_fsc2",
                    factory_dir=factory,
                    probe=make_probe(),
                )

    def test_output_rejects_symlinks_sets_0600_and_cleans_up_temp_files(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            factory = tmp_path / "com.apple.factorydata"
            expected = populate_synthetic_factory_dir(factory)

            # 1) Output files must be written with 0600 permissions even when
            #    replacing a pre-existing 0644 file.
            out = tmp_path / "out"
            out.mkdir()
            preexisting = out / "msrk-j704.bin"
            preexisting.write_bytes(b"stale")
            os.chmod(preexisting, 0o644)

            self.extractor.extract_mesa_calibration(
                output_dir=out,
                factory_dir=factory,
                probe=make_probe(),
            )
            for fname in ("msrk-j704.bin", "mesacal-j704.bin"):
                mode = stat.S_IMODE(os.lstat(out / fname).st_mode)
                self.assertEqual(mode, 0o600, f"{fname} expected mode 0600, got {oct(mode)}")

            # 2) Pre-existing symlink on output_dir must fail closed.
            real_target_dir = tmp_path / "real_target_dir"
            real_target_dir.mkdir()
            out_symlink = tmp_path / "out_symlink"
            out_symlink.symlink_to(real_target_dir)
            with self.assertRaisesRegex(ValueError, "symlink"):
                self.extractor.extract_mesa_calibration(
                    output_dir=out_symlink,
                    factory_dir=factory,
                    probe=make_probe(),
                )
            self.assertEqual(list(real_target_dir.iterdir()), [])

            # 3) Pre-existing symlink on msrk-j704.bin must fail closed without clobbering target.
            sentinel = tmp_path / "sentinel.txt"
            sentinel.write_bytes(b"DO_NOT_OVERWRITE")
            out_msrk_link = tmp_path / "out_msrk_link"
            out_msrk_link.mkdir()
            (out_msrk_link / "msrk-j704.bin").symlink_to(sentinel)
            with self.assertRaisesRegex(ValueError, "symlink"):
                self.extractor.extract_mesa_calibration(
                    output_dir=out_msrk_link,
                    factory_dir=factory,
                    probe=make_probe(),
                )
            self.assertEqual(sentinel.read_bytes(), b"DO_NOT_OVERWRITE")

            # 4) Pre-existing symlink on mesacal-j704.bin must fail closed before writing either file.
            out_cal_link = tmp_path / "out_cal_link"
            out_cal_link.mkdir()
            (out_cal_link / "mesacal-j704.bin").symlink_to(sentinel)
            with self.assertRaisesRegex(ValueError, "symlink"):
                self.extractor.extract_mesa_calibration(
                    output_dir=out_cal_link,
                    factory_dir=factory,
                    probe=make_probe(),
                )
            self.assertEqual(sentinel.read_bytes(), b"DO_NOT_OVERWRITE")
            self.assertFalse((out_cal_link / "msrk-j704.bin").exists())

            # 5) Dangling symlink on output path must fail closed.
            out_dangling = tmp_path / "out_dangling"
            out_dangling.mkdir()
            (out_dangling / "msrk-j704.bin").symlink_to(tmp_path / "nonexistent_target")
            with self.assertRaisesRegex(ValueError, "symlink"):
                self.extractor.extract_mesa_calibration(
                    output_dir=out_dangling,
                    factory_dir=factory,
                    probe=make_probe(),
                )

            # 6) FAT32/ExFAT fchmod EPERM/ENOTSUP is tolerated gracefully.
            out_fat = tmp_path / "out_fat"
            with mock.patch.object(
                os, "fchmod", side_effect=OSError(errno.ENOTSUP, "Operation not supported")
            ):
                self.extractor.extract_mesa_calibration(
                    output_dir=out_fat,
                    factory_dir=factory,
                    probe=make_probe(),
                )
            self.assertEqual((out_fat / "msrk-j704.bin").read_bytes(), expected["expected_msrk"])

            # 7) Temp file is cleaned up on exception during atomic replace.
            out_err = tmp_path / "out_err"
            out_err.mkdir()
            with mock.patch.object(
                os, "replace", side_effect=OSError(errno.ENOSPC, "No space left on device")
            ):
                with self.assertRaises(OSError):
                    self.extractor.extract_mesa_calibration(
                        output_dir=out_err,
                        factory_dir=factory,
                        probe=make_probe(),
                    )
            self.assertEqual(list(out_err.iterdir()), [])

    def test_factory_dir_bounded_reads_symlinks_and_filename_hardening(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)

            # 1) Oversized file (> RECORD_MAX) is rejected without unbounded read.
            factory_big = tmp_path / "factory_big"
            populate_synthetic_factory_dir(factory_big)
            big_path = factory_big / f"FSC2-{SYNTHETIC_SENSOR_SUFFIX}"
            with open(big_path, "wb") as f:
                f.truncate(self.extractor.RECORD_MAX + 1)
            with self.assertRaisesRegex(ValueError, "size out of bounds"):
                self.extractor.extract_mesa_calibration(
                    output_dir=tmp_path / "out_big",
                    factory_dir=factory_big,
                    probe=make_probe(),
                )

            # Also verify _read_bounded_file stops at RECORD_MAX + 1 even if fstat reports 0.
            fake_stat = os.stat_result((stat.S_IFREG | 0o600, 0, 0, 1, 0, 0, 0, 0, 0, 0))
            with mock.patch.object(os, "fstat", return_value=fake_stat):
                with self.assertRaisesRegex(ValueError, "size out of bounds"):
                    self.extractor._read_bounded_file(big_path)

            # 2) Symlink on regular factory entry (MSRk-*) must fail closed.
            factory_sym = tmp_path / "factory_sym"
            populate_synthetic_factory_dir(factory_sym)
            msrk_entry = factory_sym / f"MSRk-{SYNTHETIC_SENSOR_SUFFIX}"
            outside_msrk = tmp_path / "outside_msrk"
            outside_msrk.write_bytes(msrk_entry.read_bytes())
            msrk_entry.unlink()
            msrk_entry.symlink_to(outside_msrk)
            with self.assertRaisesRegex(ValueError, "symlink"):
                self.extractor.extract_mesa_calibration(
                    output_dir=tmp_path / "out_sym",
                    factory_dir=factory_sym,
                    probe=make_probe(),
                )

            # 3) trustobject-current as a valid in-directory relative symlink succeeds.
            factory_cur_ok = tmp_path / "factory_cur_ok"
            expected = populate_synthetic_factory_dir(factory_cur_ok)
            trust_hex = hashlib.sha256(expected["trust"]).hexdigest().upper()
            cur_path = factory_cur_ok / "trustobject-current"
            cur_path.unlink()
            cur_path.symlink_to(f"trustobject-{trust_hex}")
            out_cur_ok = tmp_path / "out_cur_ok"
            self.extractor.extract_mesa_calibration(
                output_dir=out_cur_ok,
                factory_dir=factory_cur_ok,
                probe=make_probe(),
            )
            self.assertEqual(
                (out_cur_ok / "msrk-j704.bin").read_bytes(),
                expected["expected_msrk"],
            )

            # 4) trustobject-current symlink escaping factory_dir must fail closed.
            outside_trust = tmp_path / "outside_trust"
            outside_trust.write_bytes(expected["trust"])
            cur_path.unlink()
            cur_path.symlink_to(outside_trust)
            with self.assertRaisesRegex(ValueError, "escapes|symlink"):
                self.extractor.extract_mesa_calibration(
                    output_dir=tmp_path / "out_cur_escape",
                    factory_dir=factory_cur_ok,
                    probe=make_probe(),
                )

            # 5) Dangling trustobject-current symlink must fail closed.
            cur_path.unlink()
            cur_path.symlink_to("trustobject-does-not-exist")
            with self.assertRaisesRegex(ValueError, "symlink|trustobject-current"):
                self.extractor.extract_mesa_calibration(
                    output_dir=tmp_path / "out_cur_dangling",
                    factory_dir=factory_cur_ok,
                    probe=make_probe(),
                )

            # 6) trustobject-* digest filename with whitespace must fail closed.
            factory_ws = tmp_path / "factory_ws"
            populate_synthetic_factory_dir(factory_ws)
            ws_name = "trustobject-" + ("A" * 30) + "  " + ("B" * 32)
            self.assertEqual(len(ws_name) - len("trustobject-"), 64)
            (factory_ws / ws_name).write_bytes(b"irrelevant")
            with self.assertRaisesRegex(ValueError, "trustobject"):
                self.extractor.extract_mesa_calibration(
                    output_dir=tmp_path / "out_ws",
                    factory_dir=factory_ws,
                    probe=make_probe(),
                )

            # 7) Empty suffix on seal- must fail closed.
            factory_empty_seal = tmp_path / "factory_empty_seal"
            populate_synthetic_factory_dir(factory_empty_seal)
            good_seal_bytes = (factory_empty_seal / SYNTHETIC_SEAL_NAME).read_bytes()
            (factory_empty_seal / SYNTHETIC_SEAL_NAME).unlink()
            (factory_empty_seal / "seal-").write_bytes(good_seal_bytes)
            with self.assertRaisesRegex(ValueError, "seal-"):
                self.extractor.extract_mesa_calibration(
                    output_dir=tmp_path / "out_empty_seal",
                    factory_dir=factory_empty_seal,
                    probe=make_probe(),
                )

    def test_probe_live_macos_and_cli_error_handling_and_warning(self):
        # 1) probe_live_macos invokes /usr/sbin/ioreg with explicit timeout and
        #    validates that plistlib.loads returns a list.
        root_plist = plistlib.dumps(
            [{"compatible": b"J704AP\x00Mac17,2\x00", "target-type": b"J704\x00"}]
        )
        mesa_plist = plistlib.dumps(
            [{"compatible": b"biosensor,mesa\x00", "sensor-id": b"V3\x00\x00", "IOName": "mesa"}]
        )
        calls = []

        def fake_run(cmd, **kwargs):
            calls.append((cmd, kwargs))
            stdout = root_plist if "IOPlatformExpertDevice" in cmd else mesa_plist
            return subprocess.CompletedProcess(cmd, 0, stdout=stdout, stderr=b"")

        with mock.patch.object(subprocess, "run", side_effect=fake_run):
            probe = self.extractor.probe_live_macos()
        self.assertEqual(len(calls), 2)
        for cmd, kwargs in calls:
            self.assertEqual(cmd[0], "/usr/sbin/ioreg")
            self.assertEqual(kwargs.get("timeout"), 15)
        self.assertEqual(probe["target_type"], b"J704\x00")
        self.assertIn("sensor-id", probe["mesa_dt"])
        self.assertNotIn("IOName", probe["mesa_dt"])

        # Non-list plist root must fail closed.
        dict_plist = plistlib.dumps({"unexpected": "dict"})
        with mock.patch.object(
            subprocess,
            "run",
            return_value=subprocess.CompletedProcess([], 0, stdout=dict_plist, stderr=b""),
        ):
            with self.assertRaisesRegex(ValueError, "plist"):
                self.extractor.probe_live_macos()

        # 2) main() catches OSError, CalledProcessError, TimeoutExpired, and
        #    InvalidFileException cleanly without a Python traceback.
        with tempfile.TemporaryDirectory() as tmp:
            unused_out = str(Path(tmp) / "unused")
            for exc in (
                FileNotFoundError(errno.ENOENT, "No such file or directory", "/usr/sbin/ioreg"),
                subprocess.CalledProcessError(1, ["/usr/sbin/ioreg"]),
                subprocess.TimeoutExpired(["/usr/sbin/ioreg"], 15),
                plistlib.InvalidFileException("Invalid file"),
            ):
                stderr_buf = io.StringIO()
                with mock.patch.object(
                    self.extractor, "extract_mesa_calibration", side_effect=exc
                ):
                    with contextlib.redirect_stderr(stderr_buf):
                        rc = self.extractor.main(["-o", unused_out])
                self.assertEqual(rc, 2)
                err_text = stderr_buf.getvalue()
                self.assertIn("ERROR: J704 Touch ID extraction failed:", err_text)
                self.assertNotIn("Traceback", err_text)

        # 3) main() emits the per-Mac biometric non-sharing note on success.
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            factory = tmp_path / "com.apple.factorydata"
            out = tmp_path / "out"
            populate_synthetic_factory_dir(factory)
            stdout_buf = io.StringIO()
            with mock.patch.object(
                self.extractor, "probe_live_macos", return_value=make_probe()
            ):
                with contextlib.redirect_stdout(stdout_buf):
                    rc = self.extractor.main(["-o", str(out), "--factory-dir", str(factory)])
            self.assertEqual(rc, 0)
            out_text = stdout_buf.getvalue()
            self.assertIn("msrk-j704.bin", out_text)
            self.assertIn("mesacal-j704.bin", out_text)
            self.assertIn("per-Mac biometric factory records", out_text)
            self.assertIn("do not share or commit", out_text)


if __name__ == "__main__":
    unittest.main()
