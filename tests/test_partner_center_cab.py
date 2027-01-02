#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Contract, binary-format, and E2E tests for Partner Center CAB packager & release CI.

Covers every failure mode documented in
tools/internal/driver/FAILURE-MODES-partner-center-cab.md (CAB1-CAB8,
VAL1-VAL8, PE1-PE6, MAN1-MAN5).
"""

from __future__ import annotations

import hashlib
import importlib.util
import json
from pathlib import Path
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import zipfile
import zlib


REPO = Path(__file__).resolve().parents[1]
TOOL_PATH = REPO / "tools" / "internal" / "driver" / "build-partner-center-cab.py"
WORKFLOW_PATH = REPO / ".github" / "workflows" / "release-drivers-arm64.yml"
GUIDE_PATH = REPO / "docs" / "ossign-and-whql-submission-guide.md"
FM_PATH = REPO / "tools" / "internal" / "driver" / "FAILURE-MODES-partner-center-cab.md"


def load_tool():
    spec = importlib.util.spec_from_file_location("aurora_partner_center_cab", TOOL_PATH)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = mod
    spec.loader.exec_module(mod)
    return mod


MOD = load_tool()


def make_arm64_pe(
    *,
    machine: int = 0xAA64,
    section_alignment: int = 0x1000,
    dll_characteristics: int = 0x4160,  # GUARD_CF | NX_COMPAT | DYNAMIC_BASE | HIGH_ENTROPY_VA
    subsystem: int = 1,  # NATIVE
    section_chars: int = 0x60000020,  # CODE | EXECUTE | READ
    append_oem_test_cert: bool = False,
    append_overlay_after_cert: bool = False,
    extra_code_bytes: bytes = b"",
) -> bytes:
    """Build a valid minimal ARM64 PE32+ image with tunable HVCI/signature fields."""
    dos_stub = bytearray(0x80)
    dos_stub[0:2] = b"MZ"
    struct.pack_into("<I", dos_stub, 0x3C, 0x80)

    pe_sig = b"PE\x00\x00"
    opt_size = 0xF0
    coff = struct.pack("<HHIIIHH", machine, 1, 0, 0, 0, opt_size, 0x2022)

    code_raw = (struct.pack("<I", 0xD65F03C0) + extra_code_bytes)
    raw_padded_len = ((len(code_raw) + 0x1FF) // 0x200) * 0x200
    code_section = code_raw.ljust(raw_padded_len, b"\x00")

    opt = bytearray(opt_size)
    struct.pack_into("<H", opt, 0, 0x020B)  # PE32+
    opt[2] = 14
    struct.pack_into("<I", opt, 4, raw_padded_len)
    struct.pack_into("<I", opt, 16, 0x1000)  # EntryPoint
    struct.pack_into("<I", opt, 20, 0x1000)  # BaseOfCode
    struct.pack_into("<Q", opt, 24, 0x140000000)
    struct.pack_into("<I", opt, 32, section_alignment)
    struct.pack_into("<I", opt, 36, 0x200)  # FileAlignment
    struct.pack_into("<H", opt, 40, 10)  # OS major
    struct.pack_into("<H", opt, 48, 10)  # Subsystem major
    struct.pack_into("<I", opt, 56, 0x1000 + ((raw_padded_len + 0xFFF) & ~0xFFF))
    struct.pack_into("<I", opt, 60, 0x200)  # SizeOfHeaders
    struct.pack_into("<H", opt, 68, subsystem)
    struct.pack_into("<H", opt, 70, dll_characteristics)
    struct.pack_into("<Q", opt, 72, 0x40000)
    struct.pack_into("<Q", opt, 80, 0x1000)
    struct.pack_into("<Q", opt, 88, 0x100000)
    struct.pack_into("<Q", opt, 96, 0x1000)
    struct.pack_into("<I", opt, 108, 16)

    sec = bytearray(40)
    sec[0:5] = b".text"
    struct.pack_into("<I", sec, 8, len(code_raw))
    struct.pack_into("<I", sec, 12, 0x1000)
    struct.pack_into("<I", sec, 16, raw_padded_len)
    struct.pack_into("<I", sec, 20, 0x200)
    struct.pack_into("<I", sec, 36, section_chars)

    headers = (bytes(dos_stub) + pe_sig + coff + bytes(opt) + bytes(sec)).ljust(0x200, b"\x00")
    image = bytearray(headers + code_section)

    opt_off = 0x80 + 24
    checksum_off = opt_off + 64
    sec_dd_off = opt_off + 112 + 4 * 8

    if append_oem_test_cert:
        cert_offset = len(image)
        body = b"CN=Windows OEM Test Cert 2017 (TEST ONLY) synthetic WIN_CERTIFICATE payload"
        cert_len = ((8 + len(body) + 7) // 8) * 8
        win_cert = struct.pack("<IHH", cert_len, 0x0200, 0x0002) + body.ljust(cert_len - 8, b"\x00")
        image.extend(win_cert)
        struct.pack_into("<II", image, sec_dd_off, cert_offset, cert_len)
        if append_overlay_after_cert:
            image.extend(b"OVERLAY!")

    csum = MOD.compute_pe_checksum(image, checksum_off)
    struct.pack_into("<I", image, checksum_off, csum)
    return bytes(image)


def write_driver_package(
    root: Path,
    name: str,
    *,
    driver_ver: str = "01/01/2027,1.2.3.4",
    pnp_lockdown: str | None = "1",
    catalog_file: str | None = None,
    extra_source_files: list[str] | None = None,
    pe_bytes: bytes | None = None,
    primitive: bool = False,
    encoding: str = "utf-8",
    hwid: str = r"ACPI\AURA9999",
    extra_disk_files: dict[str, bytes] | None = None,
) -> Path:
    pkg_dir = root / name
    pkg_dir.mkdir(parents=True, exist_ok=True)
    cat = f"{name}.cat" if catalog_file is None else catalog_file
    sys_name = f"{name}.sys"

    ver_lines = [
        "[Version]",
        'Signature = "$WINDOWS NT$"',
        "Class = System",
        "ClassGuid = {4D36E97D-E325-11CE-BFC1-08002BE10318}",
        "Provider = %ProviderName%",
        f"DriverVer = {driver_ver}",
    ]
    if cat:
        ver_lines.append(f"CatalogFile = {cat}")
    if pnp_lockdown is not None:
        ver_lines.append(f"PnpLockdown = {pnp_lockdown}")

    sdf_lines = ["[SourceDisksFiles]", f"{sys_name} = 1,,"]
    for extra in extra_source_files or []:
        sdf_lines.append(f"{extra} = 1,,")

    if primitive:
        body_lines = [
            "[DefaultInstall.NTarm64]",
            "CopyFiles = DriverCopyFiles",
            "[DriverCopyFiles]",
            sys_name,
        ]
    else:
        body_lines = [
            "[Manufacturer]",
            "%Mfg% = Models,NTarm64.10.0...26100",
            "[Models.NTarm64.10.0...26100]",
            f"%Desc% = Install_Sec, {hwid}",
            "[Install_Sec.NT]",
            "CopyFiles = DriverCopyFiles",
            "[DriverCopyFiles]",
            sys_name,
        ]

    inf_text = "\n".join([
        "; Synthetic INF for Partner Center CAB testing",
        *ver_lines,
        "",
        "[DestinationDirs]",
        "DefaultDestDir = 13",
        "",
        "[SourceDisksNames]",
        '1 = %DiskName%,,,""',
        "",
        *sdf_lines,
        "",
        *body_lines,
        "",
        "[Strings]",
        'ProviderName = "Aurora Silicon"',
        'Mfg = "Aurora Silicon; Test"',
        f'DiskName = "Aurora {name} Disk"',
        f'Desc = "Aurora {name} Device"',
        "",
    ])

    inf_path = pkg_dir / f"{name}.inf"
    if encoding == "utf-16":
        inf_path.write_bytes(inf_text.encode("utf-16"))
    elif encoding == "utf-8-sig":
        inf_path.write_bytes(inf_text.encode("utf-8-sig"))
    else:
        inf_path.write_text(inf_text, encoding=encoding)

    (pkg_dir / sys_name).write_bytes(pe_bytes if pe_bytes is not None else make_arm64_pe())
    for fname, content in (extra_disk_files or {}).items():
        fpath = pkg_dir / fname
        fpath.parent.mkdir(parents=True, exist_ok=True)
        fpath.write_bytes(content)
    return pkg_dir


class TestMsCabBinaryFormat(unittest.TestCase):
    """CAB1-CAB8: MS-CAB v1.3 binary format, CSUMCompute, MSZIP/NONE, determinism, DDF."""

    def test_csum_compute_all_trailing_moduli(self) -> None:
        """CAB2: verify [MS-CAB] 2.2.4 little-endian dwords + big-endian trailing bytes."""
        # Known-answer checks for lengths 0, 1, 2, 3, 4, 5, 6, 7.
        self.assertEqual(MOD.csum_compute(b"", 0), 0)
        self.assertEqual(MOD.csum_compute(b"\x12", 0), 0x00000012)
        self.assertEqual(MOD.csum_compute(b"\x12\x34", 0), 0x00001234)
        self.assertEqual(MOD.csum_compute(b"\x12\x34\x56", 0), 0x00123456)
        self.assertEqual(MOD.csum_compute(b"\x12\x34\x56\x78", 0), 0x78563412)
        self.assertEqual(
            MOD.csum_compute(b"\x12\x34\x56\x78\xAB", 0),
            0x78563412 ^ 0x000000AB,
        )
        self.assertEqual(
            MOD.csum_compute(b"\x12\x34\x56\x78\xAB\xCD", 0),
            0x78563412 ^ 0x0000ABCD,
        )
        self.assertEqual(
            MOD.csum_compute(b"\x12\x34\x56\x78\xAB\xCD\xEF", 0),
            0x78563412 ^ 0x00ABCDEF,
        )

    def test_cab_round_trip_none_and_mszip_multi_chunk_and_incompressible(self) -> None:
        """CAB1/CAB2/CAB4/CAB6: round-trip NONE & MSZIP including >64 KiB incompressible data."""
        rng = random.Random(20270101)
        incompressible = bytes(rng.getrandbits(8) for _ in range(40000))
        compressible = (b"AuroraSiliconGlassARM64" * 2000) + b"tail123"
        small_odd = b"abc"  # 3 bytes -> tests rem==3 checksum path

        entries = [
            MOD.CabInputFile(r"PkgA\compressible.bin", compressible),
            MOD.CabInputFile(r"PkgA\small_odd.txt", small_odd),
            MOD.CabInputFile(r"PkgB\random.bin", incompressible),
        ]
        dos_date, dos_time, _ = MOD.parse_dos_timestamp("2027-01-01T00:00:00Z")

        for comp in ("none", "mszip"):
            with self.subTest(compression=comp):
                cab = MOD.build_cab_bytes(entries, compression=comp, dos_date=dos_date, dos_time=dos_time)
                self.assertEqual(cab[:4], b"MSCF")
                parsed = MOD.parse_and_verify_cab_bytes(cab)
                self.assertEqual(parsed["version"], "1.3")
                self.assertEqual(parsed["file_count"], 3)
                self.assertGreaterEqual(parsed["cfdata_blocks_verified"], 3)
                self.assertEqual(parsed["extracted"][r"PkgA\compressible.bin"], compressible)
                self.assertEqual(parsed["extracted"][r"PkgA\small_odd.txt"], small_odd)
                self.assertEqual(parsed["extracted"][r"PkgB\random.bin"], incompressible)

                # Independently verify with 7z when available on PATH.
                if shutil.which("7z"):
                    with tempfile.TemporaryDirectory() as td:
                        cab_p = Path(td) / f"test-{comp}.cab"
                        cab_p.write_bytes(cab)
                        proc = subprocess.run(["7z", "t", str(cab_p)], capture_output=True, text=True)
                        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                        ext = Path(td) / "out"
                        proc2 = subprocess.run(["7z", "x", "-y", f"-o{ext}", str(cab_p)], capture_output=True, text=True)
                        self.assertEqual(proc2.returncode, 0, proc2.stdout + proc2.stderr)
                        self.assertEqual((ext / "PkgA" / "compressible.bin").read_bytes(), compressible)
                        self.assertEqual((ext / "PkgA" / "small_odd.txt").read_bytes(), small_odd)
                        self.assertEqual((ext / "PkgB" / "random.bin").read_bytes(), incompressible)

    def test_cab_verify_detects_single_bit_corruption(self) -> None:
        """CAB3: flipping any bit in CFDATA header or payload MUST fail verification."""
        dos_date, dos_time, _ = MOD.parse_dos_timestamp("2027-01-01T00:00:00Z")
        entries = [MOD.CabInputFile(r"AppleTest\payload.bin", b"A" * 1024 + b"B" * 517)]
        for comp in ("none", "mszip"):
            cab = MOD.build_cab_bytes(entries, compression=comp, dos_date=dos_date, dos_time=dos_time)
            coff_cab_start = struct.unpack_from("<I", cab, 36)[0]
            # Flip 1 bit in csum, cbData, cbUncomp, and payload byte.
            for label, offset in (
                ("cfdata_csum", coff_cab_start + 0),
                ("cfdata_cbData", coff_cab_start + 4),
                ("cfdata_cbUncomp", coff_cab_start + 6),
                ("cfdata_payload", coff_cab_start + 10),
            ):
                with self.subTest(comp=comp, field=label):
                    corrupted = bytearray(cab)
                    corrupted[offset] ^= 0x01
                    with self.assertRaises(MOD.PartnerCenterCabError):
                        MOD.parse_and_verify_cab_bytes(bytes(corrupted))

    def test_cab_verify_handles_reserve_present_and_cross_block_zdict(self) -> None:
        """CAB4: verify decoder supports RESERVE_PRESENT (EV-signed CABs) and MSZIP cross-block zdict."""
        # Two chunks sharing repeated pattern so block 2 references block 1 via zdict.
        block1 = (b"AppleSiliconDriverBlockDictionaryPattern!" * 800)[:32768]
        block2 = block1[:4096]
        c1 = zlib.compressobj(9, zlib.DEFLATED, -15)
        p1 = b"CK" + c1.compress(block1) + c1.flush()
        c2 = zlib.compressobj(9, zlib.DEFLATED, -15, zdict=block1)
        p2 = b"CK" + c2.compress(block2) + c2.flush()

        cfdata_reserve = b"\xAA\xBB"
        d1 = struct.pack("<IHH", MOD.cfdata_checksum(p1, len(block1), cfdata_reserve), len(p1), len(block1)) + cfdata_reserve + p1
        d2 = struct.pack("<IHH", MOD.cfdata_checksum(p2, len(block2), cfdata_reserve), len(p2), len(block2)) + cfdata_reserve + p2

        hdr_reserve = b"\x00" * 20
        folder_reserve = b"\xCC" * 4
        name = b"AppleDict\\data.bin\x00"
        cffile = struct.pack("<IIHHHH", len(block1) + len(block2), 0, 0, 0x5E21, 0, 0x0020) + name

        coff_files = 36 + 4 + len(hdr_reserve) + 8 + len(folder_reserve)
        coff_cab_start = coff_files + len(cffile)
        cb_cabinet = coff_cab_start + len(d1) + len(d2)

        cfheader = struct.pack(
            "<4sIIIIIBBHHHHH",
            b"MSCF", 0, cb_cabinet, 0, coff_files, 0, 3, 1, 1, 1,
            MOD.CAB_FLAG_RESERVE_PRESENT, 0x1234, 0,
        )
        res_hdr = struct.pack("<HBB", len(hdr_reserve), len(folder_reserve), len(cfdata_reserve)) + hdr_reserve
        cffolder = struct.pack("<IHH", coff_cab_start, 2, MOD.TCOMP_TYPE_MSZIP) + folder_reserve

        cab = cfheader + res_hdr + cffile[:0] + cffolder + cffile + d1 + d2
        parsed = MOD.parse_and_verify_cab_bytes(cab)
        self.assertEqual(parsed["extracted"][r"AppleDict\data.bin"], block1 + block2)
        self.assertFalse(parsed["authenticode_signed"])

    def test_cab_verify_accepts_authenticode_signed_trailer_and_rejects_garbage(self) -> None:
        """CAB9: accept valid 20-byte abReserve + PKCS#7 trailer; reject arbitrary trailing bytes."""
        dos_date, dos_time, _ = MOD.parse_dos_timestamp("2027-01-01T00:00:00Z")
        payload = b"AppleSignedCabPayload" * 50
        base_cab = MOD.build_cab_bytes(
            [MOD.CabInputFile(r"AppleTest\AppleTest.inf", payload)],
            compression="mszip",
            dos_date=dos_date,
            dos_time=dos_time,
        )

        # Arbitrary trailing bytes without RESERVE_PRESENT MUST fail closed.
        with self.assertRaisesRegex(MOD.PartnerCenterCabError, "trailing bytes"):
            MOD.parse_and_verify_cab_bytes(base_cab + b"\x30\x82\x00\x10" + b"\x00" * 16)

        # Synthesize a valid Authenticode-signed CAB layout (flags=0x0004, cbCFHeader=20,
        # abReserve=[0x100000, cbCabinet, sig_size, 0, 0], trailing sig_size bytes at cbCabinet).
        sig_blob = b"\x30\x82\x00\x3c" + b"\xAA" * 60
        delta = 4 + 20  # reserve lengths (4) + abReserve (20)
        sig, r1, cb_cab, r2, coff_files, r3, vmin, vmaj, cf, cfl, _fl, sid, icab = struct.unpack_from(
            "<4sIIIIIBBHHHHH", base_cab, 0
        )
        old_coff_cab_start, c_cfdata, tcomp = struct.unpack_from("<IHH", base_cab, 36)
        new_cb_cab = cb_cab + delta
        new_coff_files = coff_files + delta
        new_coff_cab_start = old_coff_cab_start + delta
        new_cfheader = struct.pack(
            "<4sIIIIIBBHHHHH",
            sig, r1, new_cb_cab, r2, new_coff_files, r3, vmin, vmaj, cf, cfl,
            MOD.CAB_FLAG_RESERVE_PRESENT, sid, icab,
        )
        res_hdr = struct.pack("<HBB", 20, 0, 0) + struct.pack(
            "<5I", 0x00100000, new_cb_cab, len(sig_blob), 0, 0
        )
        new_cffolder = struct.pack("<IHH", new_coff_cab_start, c_cfdata, tcomp)
        rest = base_cab[44:]
        signed_cab = new_cfheader + res_hdr + new_cffolder + rest + sig_blob

        parsed = MOD.parse_and_verify_cab_bytes(signed_cab)
        self.assertTrue(parsed["authenticode_signed"])
        self.assertEqual(parsed["signature_offset"], new_cb_cab)
        self.assertEqual(parsed["signature_size"], len(sig_blob))
        self.assertEqual(parsed["extracted"][r"AppleTest\AppleTest.inf"], payload)

        # Extra byte appended past sig_off + sig_size MUST fail closed.
        with self.assertRaisesRegex(MOD.PartnerCenterCabError, "invalid Authenticode CAB"):
            MOD.parse_and_verify_cab_bytes(signed_cab + b"\x00")

        # Tampered sig_off != cbCabinet MUST fail closed.
        bad_off = bytearray(signed_cab)
        struct.pack_into("<I", bad_off, 40 + 4, new_cb_cab - 4)
        with self.assertRaisesRegex(MOD.PartnerCenterCabError, "invalid Authenticode CAB"):
            MOD.parse_and_verify_cab_bytes(bytes(bad_off))

        # Tampered sig_size == 0 MUST fail closed.
        bad_sz = bytearray(signed_cab)
        struct.pack_into("<I", bad_sz, 40 + 8, 0)
        with self.assertRaisesRegex(MOD.PartnerCenterCabError, "invalid Authenticode CAB"):
            MOD.parse_and_verify_cab_bytes(bytes(bad_sz))

        # Real osslsigncode Authenticode CAB sign round-trip when osslsigncode + openssl exist.
        if shutil.which("osslsigncode") and shutil.which("openssl"):
            with tempfile.TemporaryDirectory() as td:
                td_p = Path(td)
                in_cab = td_p / "unsigned.cab"
                out_cab = td_p / "signed.cab"
                key_p = td_p / "ev.key"
                crt_p = td_p / "ev.crt"
                in_cab.write_bytes(base_cab)
                subprocess.run(
                    [
                        "openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
                        "-keyout", str(key_p), "-out", str(crt_p),
                        "-days", "1", "-subj", "/CN=GlassTestEV",
                    ],
                    check=True,
                    capture_output=True,
                )
                subprocess.run(
                    [
                        "osslsigncode", "sign", "-certs", str(crt_p), "-key", str(key_p),
                        "-h", "sha256", "-in", str(in_cab), "-out", str(out_cab),
                    ],
                    check=True,
                    capture_output=True,
                )
                rep = MOD.verify_partner_center_cab(out_cab, check_manifest=False)
                self.assertTrue(rep["verified"])
                self.assertTrue(rep["authenticode_signed"])
                self.assertGreater(rep["signature_size"], 0)
                self.assertEqual(rep["file_count"], 1)

    def test_cab_rejects_multivolume_folder_sentinels(self) -> None:
        """CAB1: reject cFolders > 0xFFFC and iFolder >= 0xFFFD multi-volume sentinels."""
        dos_date, dos_time, _ = MOD.parse_dos_timestamp("2027-01-01T00:00:00Z")
        cab = MOD.build_cab_bytes(
            [MOD.CabInputFile(r"AppleTest\a.bin", b"hello")],
            compression="none",
            dos_date=dos_date,
            dos_time=dos_time,
        )
        # Corrupt cFolders to 0xFFFD -> must fail closed.
        bad_cf = bytearray(cab)
        struct.pack_into("<H", bad_cf, 26, 0xFFFD)
        with self.assertRaisesRegex(MOD.PartnerCenterCabError, "invalid CAB folder/file count"):
            MOD.parse_and_verify_cab_bytes(bytes(bad_cf))

        # Corrupt CFFILE.iFolder to 0xFFFD (ifoldCONTINUED_FROM_PREV) -> must fail closed.
        coff_files = struct.unpack_from("<I", cab, 16)[0]
        bad_if = bytearray(cab)
        struct.pack_into("<H", bad_if, coff_files + 8, 0xFFFD)
        with self.assertRaisesRegex(MOD.PartnerCenterCabError, "reserved multi-volume sentinel"):
            MOD.parse_and_verify_cab_bytes(bytes(bad_if))

    def test_cab_rejects_bad_paths_and_case_duplicates(self) -> None:
        """CAB5: forward slashes, traversal, drive letters, and case collisions rejected."""
        dos_date, dos_time, _ = MOD.parse_dos_timestamp("2027-01-01T00:00:00Z")
        for bad in ("Pkg/file.sys", r"\Pkg\file.sys", r"C:\Pkg\file.sys", r"Pkg\..\evil.sys", ""):
            with self.subTest(bad=bad):
                with self.assertRaises(MOD.PartnerCenterCabError):
                    MOD.build_cab_bytes(
                        [MOD.CabInputFile(bad, b"x")],
                        compression="none",
                        dos_date=dos_date,
                        dos_time=dos_time,
                    )
        with self.assertRaises(MOD.PartnerCenterCabError):
            MOD.build_cab_bytes(
                [MOD.CabInputFile(r"Pkg\Foo.sys", b"a"), MOD.CabInputFile(r"pkg\foo.sys", b"b")],
                compression="none",
                dos_date=dos_date,
                dos_time=dos_time,
            )

    def test_deterministic_reproducible_output_and_ddf(self) -> None:
        """CAB7/CAB8/MAN4: identical inputs in any order yield byte-identical CAB, DDF, and manifest."""
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            p1 = write_driver_package(root / "src", "AppleAlpha")
            p2 = write_driver_package(root / "src", "AppleBeta", primitive=True)

            out1 = root / "out1"
            out2 = root / "out2"
            MOD.package_partner_center_cab(
                package_dirs=[(None, p1), (None, p2)],
                out_cab=out1 / "bundle.cab",
                ddf_path=out1 / "bundle.ddf",
                dos_timestamp="2027-01-01T00:00:00Z",
            )
            MOD.package_partner_center_cab(
                package_dirs=[(None, p2), (None, p1)],
                out_cab=out2 / "bundle.cab",
                ddf_path=out2 / "bundle.ddf",
                dos_timestamp="2027-01-01T00:00:00Z",
            )

            self.assertEqual((out1 / "bundle.cab").read_bytes(), (out2 / "bundle.cab").read_bytes())
            self.assertEqual((out1 / "bundle.ddf").read_bytes(), (out2 / "bundle.ddf").read_bytes())
            self.assertEqual(
                (out1 / "SUBMISSION-MANIFEST.json").read_bytes(),
                (out2 / "SUBMISSION-MANIFEST.json").read_bytes(),
            )
            self.assertEqual((out1 / "SHA256SUMS.txt").read_bytes(), (out2 / "SHA256SUMS.txt").read_bytes())

            ddf_text = (out1 / "bundle.ddf").read_text(encoding="utf-8")
            self.assertIn(".OPTION EXPLICIT", ddf_text)
            self.assertIn(".Set CompressionType=MSZIP", ddf_text)
            self.assertIn('.Set DestinationDir="AppleAlpha"', ddf_text)
            self.assertIn('"AppleAlpha\\AppleAlpha.inf"', ddf_text)
            self.assertNotIn(str(root), ddf_text)
            self.assertNotIn(str(root), (out1 / "SUBMISSION-MANIFEST.json").read_text(encoding="utf-8"))


class TestPreSubmissionValidation(unittest.TestCase):
    """VAL1-VAL8 & PE1-PE6: strict pre-submission validation gates."""

    def test_rejects_missing_sourcedisksfiles_member(self) -> None:
        """VAL1: missing [SourceDisksFiles] file must fail closed."""
        with tempfile.TemporaryDirectory() as td:
            pkg = write_driver_package(
                Path(td),
                "AppleGpu",
                extra_source_files=["MissingUmd.dll"],
            )
            with self.assertRaisesRegex(MOD.PartnerCenterCabError, "MissingUmd.dll"):
                MOD.validate_package_dir(pkg)

    def test_rejects_private_keys_anywhere_in_package_dir(self) -> None:
        """VAL2: private keys anywhere in package dir fail closed even if unreferenced."""
        for suffix in (".pfx", ".p12", ".key", ".pem"):
            with self.subTest(suffix=suffix):
                with tempfile.TemporaryDirectory() as td:
                    pkg = write_driver_package(
                        Path(td),
                        "AppleKeyTest",
                        extra_disk_files={f"nested/secret{suffix}": b"PRIVATE KEY"},
                    )
                    with self.assertRaisesRegex(MOD.PartnerCenterCabError, "private-key"):
                        MOD.validate_package_dir(pkg)

    def test_excludes_build_junk_and_packs_pdbs_only_in_symbols_zip(self) -> None:
        """VAL3: .pdb/.obj/.tmp/.cat never enter CAB; .pdb goes only to optional symbols zip."""
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            pkg = write_driver_package(
                root / "src",
                "AppleClean",
                extra_disk_files={
                    "AppleClean.pdb": b"PDB-DEBUG-SYMBOLS",
                    "AppleClean.obj": b"OBJ-JUNK",
                    "scratch.tmp": b"TMP-JUNK",
                    "AppleClean.cat": b"STALE-OEM-CAT",
                    "SHA256SUMS.txt": b"checksums",
                },
            )
            cab_path = root / "out" / "clean.cab"
            sym_zip = root / "out" / "clean-symbols.zip"
            MOD.package_partner_center_cab(
                package_dirs=[(None, pkg)],
                out_cab=cab_path,
                symbols_zip_path=sym_zip,
            )
            rep = MOD.verify_partner_center_cab(cab_path)
            self.assertEqual(
                sorted(rep["files"].keys()),
                [r"AppleClean\AppleClean.inf", r"AppleClean\AppleClean.sys"],
            )
            with zipfile.ZipFile(sym_zip, "r") as zf:
                self.assertEqual(zf.namelist(), ["AppleClean/AppleClean.pdb"])

            # Referencing a .pdb inside [SourceDisksFiles] must hard-fail.
            bad_pkg = write_driver_package(
                root / "bad",
                "AppleBadPdb",
                extra_source_files=["AppleBadPdb.pdb"],
                extra_disk_files={"AppleBadPdb.pdb": b"PDB"},
            )
            with self.assertRaisesRegex(MOD.PartnerCenterCabError, "forbidden build/catalog artifact"):
                MOD.validate_package_dir(bad_pkg)

    def test_rejects_missing_or_disabled_pnplockdown(self) -> None:
        """VAL4: PnpLockdown must be 1."""
        for val in (None, "0", "2"):
            with self.subTest(pnp_lockdown=val):
                with tempfile.TemporaryDirectory() as td:
                    pkg = write_driver_package(Path(td), "AppleLock", pnp_lockdown=val)
                    with self.assertRaisesRegex(MOD.PartnerCenterCabError, "PnpLockdown"):
                        MOD.validate_package_dir(pkg)

    def test_rejects_invalid_or_unstamped_driverver(self) -> None:
        """VAL5: bad calendar dates, bad version tuples, or $DRIVERVER$ fail closed."""
        for bad_ver in (
            "02/30/2027,1.0.0.0",
            "01/01/2027,1.0.0",
            "01/01/2027,1.0.70000.0",
            "$DRIVERVER$",
            "not-a-date",
        ):
            with self.subTest(driver_ver=bad_ver):
                with tempfile.TemporaryDirectory() as td:
                    pkg = write_driver_package(Path(td), "AppleVer", driver_ver=bad_ver)
                    with self.assertRaises(MOD.PartnerCenterCabError):
                        MOD.validate_package_dir(pkg)

    def test_inf_encodings_and_primitive_inf_supported(self) -> None:
        """VAL7: UTF-16 LE, UTF-8 BOM, quoted semicolons, and Primitive INFs parse cleanly."""
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            p_u16 = write_driver_package(root, "AppleUtf16", encoding="utf-16", hwid=r"ACPI\AURA1234")
            p_prim = write_driver_package(root, "ApplePrim", encoding="utf-8-sig", primitive=True)
            v1 = MOD.validate_package_dir(p_u16)
            v2 = MOD.validate_package_dir(p_prim)
            self.assertEqual(v1.inf.inf_type, "pnp")
            self.assertEqual(v1.inf.hardware_ids, (r"ACPI\AURA1234",))
            self.assertEqual(v2.inf.inf_type, "primitive")
            self.assertEqual(v2.inf.hardware_ids, ())

    def test_rejects_non_arm64_and_hvci_pe_violations(self) -> None:
        """PE1/PE2/PE3: reject misaligned e_lfanew, x64, missing NX/DYNAMIC_BASE, align<0x1000, RWX, TSAWARE."""
        misaligned_pe = bytearray(make_arm64_pe())
        # Shift PE header by +2 bytes (0x82, misaligned modulo 4) while keeping PE\0\0 valid there.
        pe_blob = bytes(misaligned_pe[0x80:0x1FE])
        misaligned_pe[0x80:0x82] = b"\x00\x00"
        misaligned_pe[0x82:0x82 + len(pe_blob)] = pe_blob
        struct.pack_into("<I", misaligned_pe, 0x3C, 0x82)

        cases = [
            ("misaligned_e_lfanew", bytes(misaligned_pe), "misaligned or out of bounds"),
            ("x64_machine", make_arm64_pe(machine=0x8664), "IMAGE_FILE_MACHINE_ARM64"),
            ("no_nx_compat", make_arm64_pe(dll_characteristics=0x0060), "NX_COMPAT"),
            ("no_dynamic_base", make_arm64_pe(dll_characteristics=0x0120), "DYNAMIC_BASE"),
            ("bad_section_align", make_arm64_pe(section_alignment=0x200), "SectionAlignment"),
            ("rwx_section", make_arm64_pe(section_chars=0xE0000020), "RWX"),
            ("native_tsaware", make_arm64_pe(dll_characteristics=0x8160, subsystem=1), "TERMINAL_SERVER_AWARE"),
        ]
        for label, pe_bytes, pattern in cases:
            with self.subTest(case=label):
                with tempfile.TemporaryDirectory() as td:
                    pkg = write_driver_package(Path(td), "AppleBadPe", pe_bytes=pe_bytes)
                    with self.assertRaisesRegex(MOD.PartnerCenterCabError, pattern):
                        MOD.validate_package_dir(pkg)

    def test_multi_inf_companion_selection_and_ambiguity_rejection(self) -> None:
        """VAL8: select primary <Canonical>.inf alongside companion INF; reject ambiguous multi-INF dirs."""
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            # Simulate AppleBcmBluetooth + companion AppleBcmBtHfpAudio.inf.
            pkg = write_driver_package(
                root,
                "AppleBcmBluetooth",
                extra_disk_files={
                    "AppleBcmBtHfpAudio.inf": (
                        '[Version]\nSignature="$WINDOWS NT$"\nClass=MEDIA\n'
                        'ClassGuid={4D36E96C-E325-11CE-BFC1-08002BE10318}\n'
                        'Provider="Aurora Silicon"\nDriverVer=01/01/2027,0.37.4.0\n'
                        'CatalogFile=AppleBcmBtHfpAudio.cat\nPnpLockdown=1\n'
                    ).encode("utf-8"),
                },
            )
            vp = MOD.validate_package_dir(pkg, canonical_name="AppleBcmBluetooth")
            self.assertEqual(vp.inf.inf_name, "AppleBcmBluetooth.inf")
            self.assertEqual(vp.companion_infs_skipped, ["AppleBcmBtHfpAudio.inf"])

            res = MOD.package_partner_center_cab(
                package_dirs=[("AppleBcmBluetooth", pkg)],
                out_cab=root / "out" / "bt.cab",
            )
            self.assertEqual(
                res["manifest"]["packages"][0]["companion_infs_skipped"],
                ["AppleBcmBtHfpAudio.inf"],
            )

            # Ambiguous directory with two unrelated INFs MUST still fail closed.
            ambig = write_driver_package(
                root,
                "AmbiguousDir",
                extra_disk_files={"OtherDriver.inf": b"[Version]\n"},
            )
            (ambig / "AmbiguousDir.inf").rename(ambig / "FirstDriver.inf")
            with self.assertRaisesRegex(MOD.PartnerCenterCabError, "multiple .inf files"):
                MOD.validate_package_dir(ambig)

    def test_test_sig_rejected_by_default_and_stripped_cleanly_in_pure_python(self) -> None:
        """PE4/PE5/PE6: OEM test sig fails by default; --strip-test-sigs strips without mutating input."""
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            signed_pe = make_arm64_pe(append_oem_test_cert=True)
            pkg = write_driver_package(root / "src", "AppleSigned", pe_bytes=signed_pe)
            orig_path = pkg / "AppleSigned.sys"
            orig_sha = hashlib.sha256(orig_path.read_bytes()).hexdigest()

            # Default mode: fail closed!
            with self.assertRaisesRegex(MOD.PartnerCenterCabError, "OEM test certificate"):
                MOD.validate_package_dir(pkg, strip_test_sigs=False)

            # Pure-Python fallback strip mode: succeeds, does NOT mutate source, updates checksum.
            res = MOD.package_partner_center_cab(
                package_dirs=[(None, pkg)],
                out_cab=root / "out" / "stripped.cab",
                strip_test_sigs=True,
                prefer_osslsigncode=False,
            )
            self.assertEqual(hashlib.sha256(orig_path.read_bytes()).hexdigest(), orig_sha)
            sys_entry = [
                f for f in res["manifest"]["packages"][0]["files"] if f["kind"] == "pe"
            ][0]
            self.assertTrue(sys_entry["stripped_embedded_signature"])
            self.assertEqual(sys_entry["strip_method"], "python-pe-strip")
            self.assertEqual(sys_entry["original_sha256"], orig_sha)
            self.assertNotEqual(sys_entry["sha256"], orig_sha)
            self.assertFalse(sys_entry["pe"]["has_embedded_signature"])

            # Verify stripped CAB extracts clean unsigned PE with valid PE CheckSum.
            rep = MOD.verify_partner_center_cab(root / "out" / "stripped.cab")
            self.assertTrue(rep["manifest_verified"])

            # Non-EOF overlay after cert must fail closed in pure-Python stripper.
            overlay_pe = make_arm64_pe(append_oem_test_cert=True, append_overlay_after_cert=True)
            overlay_pkg = write_driver_package(root / "src2", "AppleOverlay", pe_bytes=overlay_pe)
            with self.assertRaisesRegex(MOD.PartnerCenterCabError, "trailing overlay"):
                MOD.validate_package_dir(overlay_pkg, strip_test_sigs=True, prefer_osslsigncode=False)


class TestManifestTiersAndCiHygiene(unittest.TestCase):
    """MAN1-MAN5: manifest verification, extraction containment, SKU tiers, CI hygiene."""

    def test_verify_detects_manifest_tampering_and_extracts_safely(self) -> None:
        """MAN1/MAN3: manifest hash/file-set tampering fails closed; extraction succeeds safely."""
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            pkg = write_driver_package(root / "src", "AppleVerify")
            out_dir = root / "out"
            cab_path = out_dir / "verify.cab"
            MOD.package_partner_center_cab(package_dirs=[(None, pkg)], out_cab=cab_path)
            manifest_path = out_dir / "SUBMISSION-MANIFEST.json"

            # Valid verify + extraction.
            extract_dir = root / "extracted"
            rep = MOD.verify_partner_center_cab(cab_path, manifest_path=manifest_path, extract_dir=extract_dir)
            self.assertTrue(rep["manifest_verified"])
            self.assertTrue((extract_dir / "AppleVerify" / "AppleVerify.inf").is_file())
            self.assertTrue((extract_dir / "AppleVerify" / "AppleVerify.sys").is_file())

            # Tamper per-file SHA-256 in manifest -> must fail closed.
            orig_manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
            bad_m1 = json.loads(json.dumps(orig_manifest))
            bad_m1["packages"][0]["files"][0]["sha256"] = "0" * 64
            m1_path = out_dir / "bad1.json"
            m1_path.write_text(json.dumps(bad_m1), encoding="utf-8")
            with self.assertRaisesRegex(MOD.PartnerCenterCabError, "manifest hash/size mismatch"):
                MOD.verify_partner_center_cab(cab_path, manifest_path=m1_path)

            # Drop a file from manifest -> CAB has unmanifested extra file -> must fail closed.
            bad_m2 = json.loads(json.dumps(orig_manifest))
            bad_m2["packages"][0]["files"].pop()
            m2_path = out_dir / "bad2.json"
            m2_path.write_text(json.dumps(bad_m2), encoding="utf-8")
            with self.assertRaisesRegex(MOD.PartnerCenterCabError, "unmanifested extra file"):
                MOD.verify_partner_center_cab(cab_path, manifest_path=m2_path)

            # Tamper CAB SHA-256 in manifest -> must fail closed.
            bad_m3 = json.loads(json.dumps(orig_manifest))
            bad_m3["cab_sha256"] = "f" * 64
            m3_path = out_dir / "bad3.json"
            m3_path.write_text(json.dumps(bad_m3), encoding="utf-8")
            with self.assertRaisesRegex(MOD.PartnerCenterCabError, "CAB SHA-256 mismatch"):
                MOD.verify_partner_center_cab(cab_path, manifest_path=m3_path)

    def test_tier1_and_sku_resolution_via_sku_profiles(self) -> None:
        """MAN2: Tier-1 matches Glass#284 12 drivers; SKU resolution uses sku_profiles.py."""
        t1 = MOD.resolve_tier_packages(tier="tier1")
        self.assertEqual(len(t1["packages"]), 12)
        self.assertEqual(
            t1["packages"],
            [
                "AppleNvme",
                "AppleMtpHid",
                "AppleCpuFreqPep",
                "AppleAgxWddm",
                "AppleCentauriBus",
                "AppleCentauriWifi",
                "AppleCentauriBluetooth",
                "AppleSmcGpio",
                "AppleSmcBattery",
                "AppleSmcSensors",
                "AppleSmcButtons",
                "AppleAopAudio",
            ],
        )

        t1_j813 = MOD.resolve_tier_packages(tier="tier1", sku="j813")
        self.assertEqual(t1_j813["sku"], "j813")
        self.assertEqual(len(t1_j813["packages"]), 12)

        all_j813 = MOD.resolve_tier_packages(tier="all", sku="j813")
        self.assertGreater(len(all_j813["packages"]), 25)
        self.assertIn("AppleNvme", all_j813["packages"])
        self.assertIn("AppleTypeC", all_j813["packages"])

        # Partial --packages-root must fail closed without --allow-missing-packages.
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            write_driver_package(root / "pkgs", "AppleCpuFreqPep", primitive=True)
            proc_fail = subprocess.run(
                [
                    sys.executable, str(TOOL_PATH),
                    "--packages-root", str(root / "pkgs"),
                    "--tier", "tier1",
                    "--out", str(root / "out.cab"),
                ],
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(proc_fail.returncode, 0)
            self.assertIn("missing required tier1 package", proc_fail.stderr)

            # With --allow-missing-packages, packs partial subset and records skipped_packages.
            proc_ok = subprocess.run(
                [
                    sys.executable, str(TOOL_PATH),
                    "--packages-root", str(root / "pkgs"),
                    "--tier", "tier1",
                    "--allow-missing-packages",
                    "--out", str(root / "out.cab"),
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(proc_ok.returncode, 0, proc_ok.stderr)
            manifest = json.loads((root / "SUBMISSION-MANIFEST.json").read_text(encoding="utf-8"))
            self.assertEqual(manifest["package_count"], 1)
            self.assertEqual(len(manifest["skipped_packages"]), 11)

    def test_find_package_dir_resolves_all_tier1_and_tier2_cli_build_slugs(self) -> None:
        """MAN2: every Tier-1 and Tier-2 package staged under its CLI build slug MUST be discovered."""
        drivers_map, _ = MOD._load_repo_driver_maps()
        pkg_to_slug = {
            canon: slug
            for slug, canon in drivers_map.items()
            if slug not in ("centauri-wireless", "centauri-platform")
        }
        all_info = MOD.resolve_tier_packages(tier="all")
        centauri_trio = {"AppleCentauriBus", "AppleCentauriWifi", "AppleCentauriBluetooth"}

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            expected_paths: dict[str, Path] = {}
            for pkg_name in all_info["packages"]:
                if pkg_name in centauri_trio:
                    stage_dir = root / "centauri-wireless" / pkg_name
                else:
                    slug = pkg_to_slug[pkg_name]
                    stage_dir = root / slug
                stage_dir.mkdir(parents=True, exist_ok=True)
                inf_name = (
                    "HalExtAppleInterruptController.inf"
                    if pkg_name == "AicHal"
                    else f"{pkg_name}.inf"
                )
                (stage_dir / inf_name).write_text("[Version]\n", encoding="utf-8")
                expected_paths[pkg_name] = stage_dir

            # Spot-check non-kebab slugs explicitly (regression for cpufreq-pep, prores, sdhost, etc.).
            for critical in (
                "AppleCpuFreqPep",
                "AppleProRes",
                "AppleSdHost",
                "AppleSpi3Diag",
                "AppleTypeC",
                "AppleUsb4",
                "AppleUsb4Net",
                "AicHal",
                "AppleCentauriBus",
                "AppleCentauriWifi",
                "AppleCentauriBluetooth",
            ):
                self.assertIn(critical, expected_paths)

            for pkg_name, exp_path in expected_paths.items():
                with self.subTest(package=pkg_name):
                    found = MOD._find_package_dir_under_root(root, pkg_name, drivers_map=drivers_map)
                    self.assertEqual(found, exp_path)

            # Fallback INF filename scan when staged under an arbitrary directory name.
            arb = root / "custom-out-dir"
            arb.mkdir()
            (arb / "AppleCustomOnly.inf").write_text("[Version]\n", encoding="utf-8")
            self.assertEqual(
                MOD._find_package_dir_under_root(root, "AppleCustomOnly", drivers_map=drivers_map),
                arb,
            )

    def test_release_workflow_yaml_and_security_hygiene(self) -> None:
        """MAN5: validate release-drivers-arm64.yml syntax, pinning, provenance, and injection hygiene."""
        self.assertTrue(WORKFLOW_PATH.is_file())
        self.assertTrue(GUIDE_PATH.is_file())
        self.assertTrue(FM_PATH.is_file())
        wf_text = WORKFLOW_PATH.read_text(encoding="utf-8")

        # Validate YAML syntax when PyYAML is available.
        try:
            import yaml
        except ImportError:
            yaml = None
        if yaml is not None:
            doc = yaml.safe_load(wf_text)
            self.assertIsInstance(doc, dict)
            triggers = doc.get("on", doc.get(True))
            self.assertIn("workflow_dispatch", triggers)
            self.assertIn("push", triggers)
            self.assertIn("v*", triggers["push"]["tags"])
            inputs = triggers["workflow_dispatch"]["inputs"]
            self.assertEqual(inputs["tier"]["options"], ["tier1", "all"])
            self.assertIn("sku", inputs)
            self.assertEqual(doc["permissions"], {"contents": "read"})
            jobs = doc["jobs"]
            self.assertIn("build-and-package-arm64", jobs)
            self.assertEqual(jobs["build-and-package-arm64"]["runs-on"], "windows-latest")

            # Verify zero direct ${{ inputs.* }} interpolation inside run: scripts (script injection).
            for job_name, job in jobs.items():
                for step in job.get("steps", []):
                    run_cmd = step.get("run", "")
                    self.assertNotRegex(
                        run_cmd,
                        r"\$\{\{\s*(github\.event\.)?inputs\.",
                        f"unsafe direct input interpolation in {job_name} step {step.get('name')!r}",
                    )

        # Verify required OSSign / Partner Center / SLSA pipeline primitives.
        for needle in (
            "10.0.26100.6584",
            "choco install llvm",
            "AURORA_ASAHI_WORKSPACE",
            "MSYS2_ARG_CONV_EXCL",
            'zsh "$script_rel"',
            "nvme_boot_sart",
            "infverif.exe",
            "/u /w",
            "build-partner-center-cab.py",
            "expand.exe",
            "actions/attest-build-provenance@v2",
            "SUBMISSION-MANIFEST.json",
        ):
            self.assertIn(needle, wf_text, f"workflow missing required element: {needle}")
        # Never invoke shell build scripts through Windows Python tools/driver build (WinError 193).
        self.assertNotIn("tools/driver build", wf_text)

        # Verify zero private/personal filesystem paths across all deliverables.
        private_re = re.compile(
            "("
            + "/Users/[a-zA-Z0-9._-]+/"
            + "|"
            + "/Volumes/[A-Za-z0-9._-]+/"
            + "|"
            + r"C:\\Users\\[A-Za-z0-9._-]+\\"
            + "|"
            + r"\.codex" + "/worktrees"
            + ")"
        )
        for owned in (TOOL_PATH, WORKFLOW_PATH, GUIDE_PATH, FM_PATH, Path(__file__)):
            self.assertIsNone(
                private_re.search(owned.read_text(encoding="utf-8")),
                f"private local path leaked into {owned.name}",
            )


if __name__ == "__main__":
    unittest.main()
