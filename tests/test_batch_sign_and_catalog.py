#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Pre-implementation contract & E2E tests for batch-sign-and-catalog.py.

Failure modes guarded (written before production implementation):
  FM1: Missing [SourceDisksFiles] member on disk — pnputil/MakeCat would
       reject the entire driver package; tool must fail closed before signing.
  FM2: Missing or malformed [Version] CatalogFile (absent key, path traversal,
       non-.cat suffix, or unexpanded %String%/$VAR$ token) — must fail closed.
  FM3: Wrong certificate role applied — AicHal / HalExtAppleInterruptController
       (or any INF declaring [SignatureAttributes.*] HalExt=true) MUST use
       OEM_HAL_Extension_Test_Cert_2017.pfx; all other drivers MUST use
       OEM_Test_Cert_2017.pfx; both MUST chain through
       OEM_Intermediate_Cert_2017.cer.
  FM4: Case-insensitive INF / on-disk / CDF mismatch (or ambiguous case
       collision) — staged files and generated .cdf entries must use the
       canonical filename declared in the INF.
  FM5: Partial signing, stale pre-existing .cat, or pre-signed PE with wrong
       certificate — stale .cat/.unsigned.* files must never leak from inputs
       or survive in non-empty output directories, and every PE must carry
       the verified signature of the selected role certificate.
  FM6: WinPE non-zero exit (aggregate or per-package), missing generated .cat,
       or QEMU timeout — must fail closed with diagnostics and never publish
       a partial signed tree.
  FM7: Private-key / secret leakage (.pfx, .p12, .key) into the QEMU WinPE
       stage image or output directory — macOS host signs all PEs and .cat
       files via osslsigncode, so ZERO private keys ever enter the VM or
       output tree.
  FM8: INF parser bugs across encodings (UTF-8, UTF-8 BOM, UTF-16 LE/BE,
       latin-1), semicolon comments (including ';' inside quoted strings),
       backslash line continuations, [Strings] substitution,
       [SourceDisksFiles] + [SourceDisksFiles.ARM64] / .NTARM64 merging
       (while ignoring non-ARM64 architectures), and INF-only packages.
  FM9: Non-deterministic or malformed .cdf output (missing CatalogVersion=2,
       HashAlgorithms=SHA256, CATATTR1=0x10010001:OSAttr:2:10.0_ARM64, or
       missing .inf / [SourceDisksFiles] <HASH> entries).
  FM10: Manifest / SHA256SUMS integrity mismatch, package name collisions, or
        broken tools/driver CLI wiring.
  FM11: Full-SKU signing blocked by intentionally PE-only base drivers
        (cpufreq-pep / AppleCpuFreqPep and tso / AppleTso) that build .sys
        without .inf, or flat build slug mismatches (e.g. apple-cpufreq-pep).
  FM12: PE-only fallback masking a genuinely missing .inf on an INF-bearing
        driver (e.g. AppleAvd) or an unknown --package directory.
  FM13: PE-only package missing <Canonical>.sys, non-PE corrupt .sys,
        case-mismatch/ambiguity, or leaking .pdb/.unsigned.sys/.pfx artifacts.
  FM14: PE-only Authenticode signing / subject verification failures or
        requiring makecat/QEMU when all selected packages are PE-only
        (catalog_count == 0).
  FM15: QEMU -device nvme + cache=unsafe silently dropping FAT directory
        cluster writes during multi-package batches (e.g. AppleAgxWddm +
        AppleAne + AppleAopAudio) — stage image MUST attach via usb-storage
        with cache=writeback.
  FM16: Ambiguous hdiutil -fs MS-DOS formatting FAT16 inside a DOS_FAT_32
        partition (<512 MiB) or underestimating FAT32 cluster slack and
        headroom — stage image MUST format explicitly as MS-DOS FAT32 with
        cluster-slack-aware sizing >= 264 MiB (4 KiB FAT32 clusters).
  FM17: WinPE batch script exiting 0 when an output .cat is zero bytes or
        disappears before shutdown — must verify size > 0 per job AND run a
        final post-batch verification pass over all jobs.
  FM18: Opaque missing-.cat host error discarding per-job makecat logs,
        per-package.status, directory contents, and serial.log tail.
"""

from __future__ import annotations

import hashlib
import importlib.util
import json
import os
from pathlib import Path
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[1]
TOOL_PATH = REPO / "tools" / "internal" / "driver" / "batch-sign-and-catalog.py"
VERIFIER_PATH = REPO / "tools" / "internal" / "driver" / "verify-catalog-hashes.py"
DRIVER_CLI = REPO / "tools" / "driver"
DRIVERS_DIR = REPO / "drivers"


def load_tool_module():
    if not TOOL_PATH.is_file():
        raise AssertionError(f"missing tool implementation: {TOOL_PATH}")
    spec = importlib.util.spec_from_file_location("aurora_batch_sign_and_catalog", TOOL_PATH)
    if spec is None or spec.loader is None:
        raise AssertionError(f"unable to load module spec: {TOOL_PATH}")
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


def make_minimal_arm64_pe() -> bytes:
    """Build a structurally valid minimal ARM64 PE32+ image for real osslsigncode tests."""
    dos_stub = bytearray(0x80)
    dos_stub[0:2] = b"MZ"
    struct.pack_into("<I", dos_stub, 0x3C, 0x80)  # e_lfanew = 0x80

    # PE signature + COFF FileHeader (20 bytes)
    pe_sig = b"PE\x00\x00"
    machine_arm64 = 0xAA64
    num_sections = 1
    opt_header_size = 0xF0  # Standard PE32+ Optional Header with 16 data directories
    characteristics = 0x2022  # EXECUTABLE_IMAGE | LARGE_ADDRESS_AWARE | DLL
    coff_header = struct.pack(
        "<HHIIIHH",
        machine_arm64,
        num_sections,
        0,  # TimeDateStamp
        0,  # PointerToSymbolTable
        0,  # NumberOfSymbols
        opt_header_size,
        characteristics,
    )

    # PE32+ Optional Header (0xF0 bytes = 240 bytes: 112 fixed + 16*8 data directories)
    opt = bytearray(opt_header_size)
    struct.pack_into("<H", opt, 0, 0x020B)  # PE32+ magic
    opt[2] = 14  # MajorLinkerVersion
    struct.pack_into("<I", opt, 4, 0x200)  # SizeOfCode
    struct.pack_into("<I", opt, 16, 0x1000)  # AddressOfEntryPoint
    struct.pack_into("<I", opt, 20, 0x1000)  # BaseOfCode
    struct.pack_into("<Q", opt, 24, 0x140000000)  # ImageBase
    struct.pack_into("<I", opt, 32, 0x1000)  # SectionAlignment
    struct.pack_into("<I", opt, 36, 0x200)  # FileAlignment
    struct.pack_into("<H", opt, 40, 10)  # MajorOperatingSystemVersion
    struct.pack_into("<H", opt, 48, 10)  # MajorSubsystemVersion
    struct.pack_into("<I", opt, 56, 0x2000)  # SizeOfImage
    struct.pack_into("<I", opt, 60, 0x200)  # SizeOfHeaders
    struct.pack_into("<H", opt, 68, 1)  # Subsystem = NATIVE
    struct.pack_into("<H", opt, 70, 0x0160)  # DllCharacteristics
    struct.pack_into("<Q", opt, 72, 0x40000)  # SizeOfStackReserve
    struct.pack_into("<Q", opt, 80, 0x1000)  # SizeOfStackCommit
    struct.pack_into("<Q", opt, 88, 0x100000)  # SizeOfHeapReserve
    struct.pack_into("<Q", opt, 96, 0x1000)  # SizeOfHeapCommit
    struct.pack_into("<I", opt, 108, 16)  # NumberOfRvaAndSizes

    # One .text section header (40 bytes)
    sec = bytearray(40)
    sec[0:5] = b".text"
    struct.pack_into("<I", sec, 8, 0x4)  # VirtualSize
    struct.pack_into("<I", sec, 12, 0x1000)  # VirtualAddress
    struct.pack_into("<I", sec, 16, 0x200)  # SizeOfRawData
    struct.pack_into("<I", sec, 20, 0x200)  # PointerToRawData
    struct.pack_into("<I", sec, 36, 0x60000020)  # CODE | EXECUTE | READ

    headers = bytes(dos_stub) + pe_sig + coff_header + bytes(opt) + bytes(sec)
    assert len(headers) <= 0x200
    headers = headers.ljust(0x200, b"\x00")
    # ARM64 `ret` instruction (0xD65F03C0) padded to FileAlignment (0x200)
    code_section = struct.pack("<I", 0xD65F03C0).ljust(0x200, b"\x00")
    return headers + code_section


def _make_executable(path: Path, body: str) -> None:
    path.write_text(body, encoding="utf-8")
    path.chmod(path.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)


def _write_fake_makecat(path: Path, *, fail_on: str | None = None, skip_create: str | None = None) -> None:
    """Create a local fake makecat executable that validates CDFs and writes raw SHA-256 .cat bytes."""
    script = f"""#!{sys.executable}
import hashlib, os, sys
from pathlib import Path

fail_on = {fail_on!r}
skip_create = {skip_create!r}

args = [a for a in sys.argv[1:] if a != "-v"]
if len(args) != 1:
    print(f"usage: makecat [-v] <cdf>", file=sys.stderr)
    sys.exit(2)

cdf_path = Path(args[0])
if not cdf_path.is_file():
    print(f"missing cdf: {{cdf_path}}", file=sys.stderr)
    sys.exit(3)

text = cdf_path.read_text(encoding="utf-8")
cat_name = None
members = []
section = None
for raw in text.splitlines():
    line = raw.strip()
    if not line or line.startswith(";"):
        continue
    if line.startswith("[") and line.endswith("]"):
        section = line[1:-1].lower()
        continue
    if section == "catalogheader" and line.lower().startswith("name="):
        cat_name = line.split("=", 1)[1].strip()
    elif section == "catalogfiles" and "=" in line:
        _, rel = line.split("=", 1)
        members.append(rel.strip().replace("\\\\", "/"))

if not cat_name:
    print("CDF missing Name=", file=sys.stderr)
    sys.exit(4)
if fail_on and cat_name.lower() == fail_on.lower():
    print(f"simulated makecat failure for {{cat_name}}", file=sys.stderr)
    sys.exit(9)

payload = bytearray(b"FAKECAT\\x00")
for rel in members:
    p = cdf_path.parent / rel
    if not p.is_file():
        print(f"CDF member missing: {{rel}}", file=sys.stderr)
        sys.exit(5)
    h = hashlib.sha256(p.read_bytes()).digest()
    payload.extend(rel.encode("utf-8") + b"=" + h + b"\\n")

if skip_create and cat_name.lower() == skip_create.lower():
    sys.exit(0)

out_cat = cdf_path.parent / cat_name
out_cat.write_bytes(bytes(payload))
print(f"Succeeded: {{out_cat}}")
"""
    _make_executable(path, script)


def _write_fake_osslsigncode(path: Path, log_path: Path, *, wrong_subject: bool = False) -> None:
    """Create a fake osslsigncode that records calls and satisfies verify-catalog-hashes.py."""
    script = f"""#!{sys.executable}
import hashlib, json, os, sys
from pathlib import Path

LOG = Path({str(log_path)!r})
WRONG_SUBJECT = {wrong_subject!r}

def record(entry):
    with LOG.open("a", encoding="utf-8") as fh:
        fh.write(json.dumps(entry) + "\\n")

def subject_for_pfx(pfx_path: str) -> str:
    if WRONG_SUBJECT:
        return "CN=Wrong Untrusted Cert (TEST ONLY)"
    base = os.path.basename(pfx_path).lower()
    if "hal_extension" in base:
        return "CN=Windows OEM HAL Extension Test Cert 2017 (TEST ONLY)"
    return "CN=Windows OEM Test Cert 2017 (TEST ONLY)"

cmd = sys.argv[1] if len(sys.argv) > 1 else ""
args = sys.argv[2:]

def get_opt(flag):
    if flag in args:
        idx = args.index(flag)
        if idx + 1 < len(args):
            return args[idx + 1]
    return None

if cmd == "sign":
    pfx = get_opt("-pkcs12") or ""
    ac = get_opt("-ac") or ""
    in_path = Path(get_opt("-in"))
    out_path = Path(get_opt("-out"))
    hash_alg = get_opt("-h") or ""
    subj = subject_for_pfx(pfx)
    data = in_path.read_bytes()
    marker = f"\\nSIGNED_BY={{subj}}\\n".encode("utf-8")
    out_path.write_bytes(data + marker)
    record({{"op": "sign", "pfx": os.path.basename(pfx), "ac": os.path.basename(ac),
            "h": hash_alg, "in": in_path.name, "out": out_path.name, "subject": subj}})
    print("Succeeded")
    sys.exit(0)

if cmd == "remove-signature":
    in_path = Path(get_opt("-in"))
    out_path = Path(get_opt("-out"))
    data = in_path.read_bytes()
    idx = data.find(b"\\nSIGNED_BY=")
    if idx != -1:
        data = data[:idx]
    out_path.write_bytes(data)
    record({{"op": "remove-signature", "in": in_path.name}})
    sys.exit(0)

if cmd == "verify":
    in_path = Path(get_opt("-in"))
    cat_arg = get_opt("-catalog") or get_opt("-c")
    raw = in_path.read_bytes()
    digest = hashlib.sha256(raw).hexdigest().upper()
    if cat_arg:
        cat_path = Path(cat_arg)
        cat_bytes = cat_path.read_bytes()
        subj = "CN=Unknown"
        if b"SIGNED_BY=" in cat_bytes:
            subj = cat_bytes.split(b"SIGNED_BY=", 1)[1].splitlines()[0].decode("utf-8")
        member_hash = hashlib.sha256(raw).digest()
        if member_hash not in cat_bytes:
            print(f"File is NOT signed in catalog: {{cat_path}}")
            sys.exit(1)
        print(f"Subject: {{subj}}")
        print(f"File is signed in catalog: {{cat_path}}")
        print(f"Current message digest    : {{digest}}")
        print(f"Calculated message digest : {{digest}}")
        record({{"op": "verify-catalog", "catalog": cat_path.name, "in": in_path.name, "subject": subj}})
        sys.exit(0)
    else:
        if b"SIGNED_BY=" not in raw:
            print("No signature found", file=sys.stderr)
            sys.exit(1)
        subj = raw.split(b"SIGNED_BY=", 1)[1].splitlines()[0].decode("utf-8")
        print(f"Subject: {{subj}}")
        print(f"Current message digest    : {{digest}}")
        print(f"Calculated message digest : {{digest}}")
        record({{"op": "verify", "in": in_path.name, "subject": subj}})
        sys.exit(0)

print(f"unsupported fake osslsigncode command: {{sys.argv}}", file=sys.stderr)
sys.exit(2)
"""
    _make_executable(path, script)


def _create_fake_certs_dir(root: Path) -> Path:
    certs = root / "certs"
    certs.mkdir(parents=True, exist_ok=True)
    for name in (
        "OEM_Test_Cert_2017.pfx",
        "OEM_HAL_Extension_Test_Cert_2017.pfx",
        "OEM_Intermediate_Cert_2017.cer",
    ):
        (certs / name).write_bytes(f"FAKE-CERT-{name}\n".encode("ascii"))
    return certs


def _find_host_wdk_certs() -> Path | None:
    candidates: list[Path] = []
    if os.environ.get("WDK_CERT_DIR"):
        candidates.append(Path(os.environ["WDK_CERT_DIR"]))
    if os.environ.get("WDK_ROOT"):
        candidates.append(Path(os.environ["WDK_ROOT"]) / "tools" / "certificates")
    if os.environ.get("AURORA_ASAHI_WORKSPACE"):
        candidates.append(
            Path(os.environ["AURORA_ASAHI_WORKSPACE"])
            / "build" / "deps" / "wdk-arm64-26100.6584" / "package" / "c" / "tools" / "certificates"
        )
    # Check workspace-relative sibling common/build/asahi-workspace if present.
    for ancestor in REPO.parents:
        cand = (
            ancestor / "common" / "build" / "asahi-workspace"
            / "build" / "deps" / "wdk-arm64-26100.6584" / "package" / "c" / "tools" / "certificates"
        )
        candidates.append(cand)
    for cand in candidates:
        if (
            (cand / "OEM_Test_Cert_2017.pfx").is_file()
            and (cand / "OEM_HAL_Extension_Test_Cert_2017.pfx").is_file()
            and (cand / "OEM_Intermediate_Cert_2017.cer").is_file()
        ):
            return cand
    return None


class InfParserAndRoleTests(unittest.TestCase):
    def test_fm8_inf_encodings_comments_continuations_strings_and_arm64_sections(self) -> None:
        mod = load_tool_module()
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)

            # UTF-16 LE with BOM, inline ';' comments, ';' inside quotes, '\' continuations,
            # [Strings] substitution, [SourceDisksFiles] + [SourceDisksFiles.ARM64],
            # and an ignored [SourceDisksFiles.x86] section.
            inf_body = (
                "; leading comment\r\n"
                "[Version]\r\n"
                'Signature = "$WINDOWS NT$"\r\n'
                "CatalogFile = \\\r\n"
                "    %CatFileName% ; trailing comment\r\n"
                "\r\n"
                "[SourceDisksFiles]\r\n"
                "%MainSys% = 1,, ; kernel driver\r\n"
                '"quoted;name.json" = 1,,\r\n'
                "\r\n"
                "[SourceDisksFiles.ARM64]\r\n"
                "HelperArm64.dll = \\\r\n"
                "    1,,\r\n"
                "\r\n"
                "[SourceDisksFiles.NTARM64]\r\n"
                "ExtraArm64.bin = 1\r\n"
                "\r\n"
                "[SourceDisksFiles.x86]\r\n"
                "IgnoredX86.dll = 1\r\n"
                "\r\n"
                "[Strings]\r\n"
                'CatFileName = "TestDrv.cat"\r\n'
                'MainSys = "TestDrv.sys"\r\n'
                'Note = "semi;colon;kept"\r\n'
            )

            for label, encoding in (
                ("utf8", "utf-8"),
                ("utf8-bom", "utf-8-sig"),
                ("utf16-le", "utf-16"),
                ("utf16-be", "utf-16-be"),
                ("latin1", "latin-1"),
            ):
                with self.subTest(encoding=label):
                    inf_path = tmp_path / f"test_{label}.inf"
                    raw = inf_body.encode(encoding)
                    if encoding == "utf-16-be":
                        raw = b"\xfe\xff" + raw
                    if encoding == "latin-1":
                        # Include a non-UTF-8 latin-1 character inside a comment.
                        raw = ("; copyright \xe9\r\n" + inf_body).encode("latin-1")
                    inf_path.write_bytes(raw)
                    parsed = mod.parse_inf(inf_path)
                    self.assertEqual(parsed.catalog_file, "TestDrv.cat")
                    self.assertEqual(
                        parsed.source_files,
                        ["TestDrv.sys", "quoted;name.json", "HelperArm64.dll", "ExtraArm64.bin"],
                    )
                    self.assertNotIn("IgnoredX86.dll", parsed.source_files)
                    self.assertEqual(parsed.strings.get("note"), "semi;colon;kept")

    def test_fm8_parse_real_repo_inx_and_inf_files(self) -> None:
        mod = load_tool_module()
        expected = {
            "AppleAvd/AppleAvd.inx": (
                "AppleAvd.cat", ["AppleAvd.sys", "AuroraVideoDecMft.dll"], False),
            "AppleAve/AppleAve.inx": (
                "AppleAve.cat", ["AppleAve.sys", "AuroraVideoEncMft.dll"], False),
            "AppleNvme/AppleNvme.inx": ("AppleNvme.cat", ["AppleNvme.sys"], False),
            "AppleAgxWddm/AppleAgxWddm.inx": (
                "AppleAgxWddm.cat",
                [
                    "AppleAgxWddm.sys",
                    "AuroraD3D11.dll",
                    "AuroraD3D12.dll",
                    "AuroraD3D12_arm64.dll",
                    "AuroraD3D12_ec.dll",
                    "vulkan_asahi.dll",
                    "asahi_d3dkmt_icd.json",
                ],
                False,
            ),
            "AppleIsp/AppleIsp.inx": ("AppleIsp.cat", ["AppleIsp.sys", "AuroraCameraMft.dll"], False),
            "AppleAne/AppleAne.inx": ("AppleAne.cat", ["AppleAne.sys"], False),
            "AppleCpuFreqPep/AppleCpuFreqPep.inx": (
                "AppleCpuFreqPep.cat",
                ["AppleCpuFreqPep.sys"],
                False,
            ),
            "AicHal/HalExtAppleInterruptController.inf": (
                "HalExtAppleInterruptController.cat",
                ["HalExtAppleInterruptController.dll"],
                True,
            ),
            "AppleXhciAffinity/AppleXhciAffinity.inx": (
                "AppleXhciAffinity.cat",
                [],
                False,
            ),
            "AppleMesaBio/AppleMesaBio.inx": (
                "AppleMesaBio.cat",
                ["AppleMesaBio.sys", "AppleMesaBioAdapter.dll"],
                False,
            ),
            "AppleSdHost/AppleSdHost.inx": (
                "AppleSdHost.cat",
                ["AppleSdHost.sys", "AppleSdHostFilter.sys"],
                False,
            ),
        }
        for rel, (cat, files, is_hal) in expected.items():
            with self.subTest(inf=rel):
                parsed = mod.parse_inf(DRIVERS_DIR / rel)
                self.assertEqual(parsed.catalog_file, cat)
                self.assertEqual(parsed.source_files, files)
                self.assertEqual(parsed.has_hal_ext_attribute, is_hal)

    def test_fm2_missing_or_invalid_catalog_file_fails_closed(self) -> None:
        mod = load_tool_module()
        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp)
            # Absent CatalogFile
            no_cat = p / "NoCat.inf"
            no_cat.write_text("[Version]\nSignature=\"$WINDOWS NT$\"\n[SourceDisksFiles]\na.sys=1\n", encoding="utf-8")
            with self.assertRaises(mod.BatchSignError):
                mod.parse_inf(no_cat)

            # Path traversal CatalogFile
            bad_path = p / "BadPath.inf"
            bad_path.write_text("[Version]\nCatalogFile=../evil.cat\n", encoding="utf-8")
            with self.assertRaises(mod.BatchSignError):
                mod.parse_inf(bad_path)

            # Unexpanded %String% token in CatalogFile
            unexpanded = p / "Unexpanded.inf"
            unexpanded.write_text("[Version]\nCatalogFile=%MissingToken%\n", encoding="utf-8")
            with self.assertRaises(mod.BatchSignError):
                mod.parse_inf(unexpanded)

    def test_fm3_certificate_role_selection(self) -> None:
        mod = load_tool_module()
        with tempfile.TemporaryDirectory() as tmp:
            certs = _create_fake_certs_dir(Path(tmp))

            hal_inf = mod.parse_inf(DRIVERS_DIR / "AicHal" / "HalExtAppleInterruptController.inf")
            hal_spec = mod.select_cert_spec("AicHal", [hal_inf], certs)
            self.assertEqual(hal_spec.role, "hal_extension")
            self.assertEqual(hal_spec.pfx_path.name, "OEM_HAL_Extension_Test_Cert_2017.pfx")
            self.assertEqual(hal_spec.intermediate_path.name, "OEM_Intermediate_Cert_2017.cer")
            self.assertIn("HAL Extension Test Cert 2017", hal_spec.expected_subject)

            # Also verify name-based detection even if an INF omits [SignatureAttributes]
            hal_by_name = mod.InfMetadata(
                inf_path=Path("HalExtAppleInterruptController.inf"),
                inf_name="HalExtAppleInterruptController.inf",
                catalog_file="HalExtAppleInterruptController.cat",
                source_files=["HalExtAppleInterruptController.dll"],
                strings={},
                has_hal_ext_attribute=False,
            )
            self.assertEqual(
                mod.select_cert_spec("CustomHalDir", [hal_by_name], certs).pfx_path.name,
                "OEM_HAL_Extension_Test_Cert_2017.pfx",
            )

            for drv, rel in (
                ("AppleAvd", "AppleAvd/AppleAvd.inx"),
                ("AppleAve", "AppleAve/AppleAve.inx"),
                ("AppleNvme", "AppleNvme/AppleNvme.inx"),
                ("AppleAgxWddm", "AppleAgxWddm/AppleAgxWddm.inx"),
                ("AppleIsp", "AppleIsp/AppleIsp.inx"),
                ("AppleAne", "AppleAne/AppleAne.inx"),
            ):
                inf = mod.parse_inf(DRIVERS_DIR / rel)
                spec = mod.select_cert_spec(drv, [inf], certs)
                self.assertEqual(spec.role, "driver", drv)
                self.assertEqual(spec.pfx_path.name, "OEM_Test_Cert_2017.pfx", drv)
                self.assertEqual(spec.intermediate_path.name, "OEM_Intermediate_Cert_2017.cer", drv)
                self.assertIn("Windows OEM Test Cert 2017", spec.expected_subject, drv)

    def test_fm9_deterministic_cdf_emission(self) -> None:
        mod = load_tool_module()
        cdf = mod.render_cdf(
            catalog_file="AppleAgxWddm.cat",
            inf_name="AppleAgxWddm.inf",
            members=[
                "AppleAgxWddm.sys",
                "AuroraD3D11Triton.dll",
                "asahi_d3dkmt_icd.json",
            ],
        )
        lines = cdf.splitlines()
        self.assertIn("[CatalogHeader]", lines)
        self.assertIn("Name=AppleAgxWddm.cat", lines)
        self.assertIn("ResultDir=.\\", lines)
        self.assertIn("PublicVersion=0x00000001", lines)
        self.assertIn("CatalogVersion=2", lines)
        self.assertIn("HashAlgorithms=SHA256", lines)
        self.assertIn("EncodingType=0x00010001", lines)
        self.assertIn("CATATTR1=0x10010001:OSAttr:2:10.0_ARM64", lines)
        self.assertIn("[CatalogFiles]", lines)
        files_idx = lines.index("[CatalogFiles]")
        self.assertEqual(
            lines[files_idx + 1:],
            [
                "<HASH>AppleAgxWddm.inf=AppleAgxWddm.inf",
                "<HASH>AppleAgxWddm.sys=AppleAgxWddm.sys",
                "<HASH>AuroraD3D11Triton.dll=AuroraD3D11Triton.dll",
                "<HASH>asahi_d3dkmt_icd.json=asahi_d3dkmt_icd.json",
            ],
        )
        # Re-rendering is byte-identical.
        self.assertEqual(
            cdf,
            mod.render_cdf(
                catalog_file="AppleAgxWddm.cat",
                inf_name="AppleAgxWddm.inf",
                members=[
                    "AppleAgxWddm.sys",
                    "AuroraD3D11Triton.dll",
                    "asahi_d3dkmt_icd.json",
                ],
            ),
        )


class PipelineAndBackendTests(unittest.TestCase):
    def _build_fixture_tree(self, root: Path) -> Path:
        pkgs = root / "pkgs"
        pe_bytes = make_minimal_arm64_pe()

        # 1. AppleAvd (normal driver, plus stale artifacts that must NOT leak into output)
        avd = pkgs / "avd"
        avd.mkdir(parents=True)
        (avd / "AppleAvd.inf").write_text(
            (DRIVERS_DIR / "AppleAvd" / "AppleAvd.inx").read_text(encoding="utf-8").replace("$ARCH$", "arm64"),
            encoding="utf-8",
        )
        # Deliberately test case-insensitive match: INF says AppleAvd.sys, disk has appleavd.SYS
        (avd / "appleavd.SYS").write_bytes(pe_bytes)
        (avd / "AuroraVideoDecMft.dll").write_bytes(pe_bytes)
        (avd / "AppleAvd.cat").write_bytes(b"STALE-CAT-MUST-BE-IGNORED")
        (avd / "AppleAvd.unsigned.sys").write_bytes(pe_bytes)
        (avd / "AppleAvd.pdb").write_bytes(b"DEBUG")
        (avd / "rogue.pfx").write_bytes(b"MUST-NOT-LEAK")

        # 2. AicHal (HAL extension -> OEM_HAL_Extension_Test_Cert_2017.pfx)
        hal = pkgs / "aic-hal"
        hal.mkdir(parents=True)
        shutil.copy2(DRIVERS_DIR / "AicHal" / "HalExtAppleInterruptController.inf", hal / "HalExtAppleInterruptController.inf")
        (hal / "HalExtAppleInterruptController.dll").write_bytes(pe_bytes)

        # 3. CustomDataDrv (PE + non-PE JSON data file)
        data_drv = pkgs / "CustomDataDrv"
        data_drv.mkdir(parents=True)
        (data_drv / "CustomDataDrv.inf").write_text(
            "[Version]\nSignature=\"$WINDOWS NT$\"\nCatalogFile=CustomDataDrv.cat\n"
            "[SourceDisksFiles]\nCustomDataDrv.sys=1,,\nmanifest.json=1,,\n",
            encoding="utf-8",
        )
        (data_drv / "CustomDataDrv.sys").write_bytes(pe_bytes)
        (data_drv / "manifest.json").write_text('{"version": 1}\n', encoding="utf-8")

        return pkgs

    def _run_tool(self, *args: str, env: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [sys.executable, str(TOOL_PATH), *args],
            cwd=REPO,
            env=env,
            text=True,
            capture_output=True,
        )

    def test_fm1_missing_source_disk_file_fails_closed(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            certs = _create_fake_certs_dir(tmp_path)
            broken = tmp_path / "BrokenPkg"
            broken.mkdir()
            (broken / "Broken.inf").write_text(
                "[Version]\nSignature=\"$WINDOWS NT$\"\nCatalogFile=Broken.cat\n"
                "[SourceDisksFiles]\nMissingDriver.sys=1,,\n",
                encoding="utf-8",
            )
            res = self._run_tool(
                "--package", str(broken),
                "--certs-dir", str(certs),
                "--backend", "plan-only",
            )
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("MissingDriver.sys", res.stderr)

    def test_plan_only_json_and_sku_discovery(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            certs = _create_fake_certs_dir(tmp_path)
            pkgs = self._build_fixture_tree(tmp_path)
            out_dir = tmp_path / "should-not-be-created"

            res = self._run_tool(
                "--packages-dir", str(pkgs),
                "--certs-dir", str(certs),
                "--output-dir", str(out_dir),
                "--backend", "plan-only",
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertFalse(out_dir.exists(), "plan-only must not create output-dir")
            plan = json.loads(res.stdout)
            self.assertEqual(plan["backend"], "plan-only")
            self.assertEqual(plan["package_count"], 3)
            by_name = {p["name"]: p for p in plan["packages"]}
            self.assertEqual(set(by_name.keys()), {"AicHal", "AppleAvd", "CustomDataDrv"})
            self.assertEqual(by_name["AicHal"]["cert_role"], "hal_extension")
            self.assertEqual(by_name["AicHal"]["pfx"], "OEM_HAL_Extension_Test_Cert_2017.pfx")
            self.assertEqual(by_name["AppleAvd"]["cert_role"], "driver")
            self.assertEqual(by_name["AppleAvd"]["pfx"], "OEM_Test_Cert_2017.pfx")
            # FM4: case-insensitive appleavd.SYS resolved to canonical INF name AppleAvd.sys
            self.assertEqual(
                by_name["AppleAvd"]["catalogs"][0]["members"],
                ["AppleAvd.sys", "AuroraVideoDecMft.dll"],
            )

            # Also test --sku resolution against --build-root with --only subset.
            sku_root = tmp_path / "sku-build" / "profiles" / "j516c"
            shutil.copytree(pkgs / "avd", sku_root / "avd")
            shutil.copytree(pkgs / "aic-hal", sku_root / "aic-hal")
            sku_res = self._run_tool(
                "--sku", "j516c",
                "--only", "avd,aic-hal",
                "--build-root", str(tmp_path / "sku-build"),
                "--certs-dir", str(certs),
                "--backend", "plan-only",
            )
            self.assertEqual(sku_res.returncode, 0, sku_res.stderr)
            sku_plan = json.loads(sku_res.stdout)
            self.assertEqual(sku_plan["sku"], "j516c")
            self.assertEqual({p["name"] for p in sku_plan["packages"]}, {"AppleAvd", "AicHal"})

    def test_fm3_fm4_fm5_fm7_fm10_local_makecat_e2e_and_verify_catalog_hashes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            certs = _create_fake_certs_dir(tmp_path)
            pkgs = self._build_fixture_tree(tmp_path)
            out_dir = tmp_path / "signed-out"
            log_path = tmp_path / "ossl.log"
            fake_makecat = tmp_path / "fake-makecat"
            fake_ossl = tmp_path / "fake-osslsigncode"
            _write_fake_makecat(fake_makecat)
            _write_fake_osslsigncode(fake_ossl, log_path)

            res = self._run_tool(
                "--packages-dir", str(pkgs),
                "--output-dir", str(out_dir),
                "--certs-dir", str(certs),
                "--makecat", str(fake_makecat),
                "--osslsigncode", str(fake_ossl),
                "--backend", "local-makecat",
                "--jobs", "3",
                "--json",
            )
            self.assertEqual(res.returncode, 0, f"stdout:\n{res.stdout}\nstderr:\n{res.stderr}")
            summary = json.loads(res.stdout)
            self.assertEqual(summary["backend"], "local-makecat")
            self.assertEqual(summary["package_count"], 3)
            self.assertTrue(all(p["verified"] for p in summary["packages"]))

            # FM7: ZERO .pfx files anywhere in output tree!
            leaked_pfx = list(out_dir.rglob("*.pfx"))
            self.assertEqual(leaked_pfx, [], f"private keys leaked into output: {leaked_pfx}")

            # FM5: Stale/junk input files were NOT copied to output
            avd_out = out_dir / "AppleAvd"
            self.assertEqual(
                sorted(p.name for p in avd_out.iterdir()),
                ["AppleAvd.cat", "AppleAvd.cdf", "AppleAvd.inf", "AppleAvd.sys", "AuroraVideoDecMft.dll"],
            )
            # FM4: Canonical case filename on disk matches INF and CDF
            self.assertTrue((avd_out / "AppleAvd.sys").is_file())
            self.assertNotIn(b"STALE-CAT", (avd_out / "AppleAvd.cat").read_bytes())

            # Check osslsigncode invocations: right cert per role, intermediate cert included,
            # and non-PE manifest.json / .inf never passed to osslsigncode sign!
            calls = [json.loads(line) for line in log_path.read_text(encoding="utf-8").splitlines() if line.strip()]
            sign_calls = {c["in"]: c for c in calls if c["op"] == "sign"}
            self.assertEqual(
                set(sign_calls.keys()),
                {
                    "AppleAvd.sys",
                    "AuroraVideoDecMft.dll",
                    "AppleAvd.cat",
                    "HalExtAppleInterruptController.dll",
                    "HalExtAppleInterruptController.cat",
                    "CustomDataDrv.sys",
                    "CustomDataDrv.cat",
                },
            )
            self.assertEqual(sign_calls["HalExtAppleInterruptController.dll"]["pfx"], "OEM_HAL_Extension_Test_Cert_2017.pfx")
            self.assertEqual(sign_calls["HalExtAppleInterruptController.cat"]["pfx"], "OEM_HAL_Extension_Test_Cert_2017.pfx")
            self.assertEqual(sign_calls["AppleAvd.sys"]["pfx"], "OEM_Test_Cert_2017.pfx")
            self.assertEqual(sign_calls["AppleAvd.cat"]["pfx"], "OEM_Test_Cert_2017.pfx")
            self.assertEqual(sign_calls["CustomDataDrv.sys"]["pfx"], "OEM_Test_Cert_2017.pfx")
            self.assertEqual(sign_calls["CustomDataDrv.cat"]["pfx"], "OEM_Test_Cert_2017.pfx")
            for c in sign_calls.values():
                self.assertEqual(c["ac"], "OEM_Intermediate_Cert_2017.cer")
                self.assertEqual(c["h"], "sha256")

            # FM10: MANIFEST.json and SHA256SUMS.txt exist and match every file on disk
            manifest_path = out_dir / "MANIFEST.json"
            sums_path = out_dir / "SHA256SUMS.txt"
            self.assertTrue(manifest_path.is_file())
            self.assertTrue(sums_path.is_file())
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
            self.assertEqual(manifest["package_count"], 3)
            for line in sums_path.read_text(encoding="utf-8").splitlines():
                expected_hex, rel = line.split("  ", 1)
                target = out_dir / rel.lstrip("./")
                self.assertTrue(target.is_file(), f"missing file from SHA256SUMS: {rel}")
                actual_hex = hashlib.sha256(target.read_bytes()).hexdigest()
                self.assertEqual(actual_hex, expected_hex, rel)

            # FM5: Running again into non-empty output-dir without --overwrite fails closed
            refused = self._run_tool(
                "--packages-dir", str(pkgs),
                "--output-dir", str(out_dir),
                "--certs-dir", str(certs),
                "--makecat", str(fake_makecat),
                "--osslsigncode", str(fake_ossl),
                "--backend", "local-makecat",
            )
            self.assertNotEqual(refused.returncode, 0)
            self.assertIn("overwrite", refused.stderr.lower())

    def test_fm5_fm6_wrong_cert_and_makecat_failure_fail_closed(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            certs = _create_fake_certs_dir(tmp_path)
            pkgs = self._build_fixture_tree(tmp_path)
            log_path = tmp_path / "ossl.log"

            # 1. Wrong signer subject reported by osslsigncode verify -> fail closed
            bad_ossl = tmp_path / "bad-ossl"
            good_makecat = tmp_path / "good-makecat"
            _write_fake_osslsigncode(bad_ossl, log_path, wrong_subject=True)
            _write_fake_makecat(good_makecat)
            res_bad_cert = self._run_tool(
                "--package", str(pkgs / "aic-hal"),
                "--output-dir", str(tmp_path / "out-bad-cert"),
                "--certs-dir", str(certs),
                "--makecat", str(good_makecat),
                "--osslsigncode", str(bad_ossl),
                "--backend", "local-makecat",
            )
            self.assertNotEqual(res_bad_cert.returncode, 0)
            self.assertIn("signer", res_bad_cert.stderr.lower())
            self.assertFalse((tmp_path / "out-bad-cert" / "MANIFEST.json").exists())

            # 2. makecat exits non-zero -> fail closed
            good_ossl = tmp_path / "good-ossl"
            bad_makecat = tmp_path / "bad-makecat"
            _write_fake_osslsigncode(good_ossl, log_path, wrong_subject=False)
            _write_fake_makecat(bad_makecat, fail_on="AppleAvd.cat")
            res_bad_cat = self._run_tool(
                "--packages-dir", str(pkgs),
                "--output-dir", str(tmp_path / "out-bad-cat"),
                "--certs-dir", str(certs),
                "--makecat", str(bad_makecat),
                "--osslsigncode", str(good_ossl),
                "--backend", "local-makecat",
            )
            self.assertNotEqual(res_bad_cat.returncode, 0)
            self.assertIn("makecat", res_bad_cat.stderr.lower())
            self.assertFalse((tmp_path / "out-bad-cat" / "MANIFEST.json").exists())

            # 3. makecat returns 0 without producing .cat -> fail closed
            silent_makecat = tmp_path / "silent-makecat"
            _write_fake_makecat(silent_makecat, skip_create="AppleAvd.cat")
            res_missing_cat = self._run_tool(
                "--package", str(pkgs / "avd"),
                "--output-dir", str(tmp_path / "out-missing-cat"),
                "--certs-dir", str(certs),
                "--makecat", str(silent_makecat),
                "--osslsigncode", str(good_ossl),
                "--backend", "local-makecat",
            )
            self.assertNotEqual(res_missing_cat.returncode, 0)
            self.assertIn("appleavd.cat", res_missing_cat.stderr.lower())


class QemuBatchScriptAndSecurityTests(unittest.TestCase):
    def test_fm6_fm7_winpe_batch_scripts_and_secret_scrubbing_guard(self) -> None:
        mod = load_tool_module()
        jobs = [
            mod.CatalogJob(
                package_name="AicHal",
                inf_name="HalExtAppleInterruptController.inf",
                cdf_name="HalExtAppleInterruptController.cdf",
                catalog_name="HalExtAppleInterruptController.cat",
                members=["HalExtAppleInterruptController.dll"],
            ),
            mod.CatalogJob(
                package_name="AppleAvd",
                inf_name="AppleAvd.inf",
                cdf_name="AppleAvd.cdf",
                catalog_name="AppleAvd.cat",
                members=["AppleAvd.sys", "AuroraVideoDecMft.dll"],
            ),
            mod.CatalogJob(
                package_name="AppleAve",
                inf_name="AppleAve.inf",
                cdf_name="AppleAve.cdf",
                catalog_name="AppleAve.cat",
                members=["AppleAve.sys", "AuroraVideoEncMft.dll"],
            ),
        ]

        batch_cmd = mod.render_winpe_batch_script(jobs, tag_name="NTASI-BATCH-CATALOG-STAGE.TAG")
        self.assertIn("\r\n", batch_cmd, "WinPE batch scripts must use CRLF line endings")
        # Must NEVER mention private keys or signtool inside WinPE!
        lowered = batch_cmd.lower()
        self.assertNotIn(".pfx", lowered)
        self.assertNotIn("signtool", lowered)
        self.assertNotIn("pkcs12", lowered)

        # Must invoke makecat.exe -v for every package/CDF and record per-package + aggregate status
        for job in jobs:
            self.assertIn(f"packages\\{job.package_name}", batch_cmd)
            self.assertIn(f'makecat.exe" -v "{job.cdf_name}"', batch_cmd)
            self.assertIn(job.catalog_name, batch_cmd)
        self.assertIn("per-package.status", batch_cmd)
        self.assertIn("exit /b !AGGREGATE_RC!", batch_cmd)

        startnet = mod.render_winpe_startnet_script(tag_name="NTASI-BATCH-CATALOG-STAGE.TAG")
        self.assertIn("wpeinit", startnet)
        self.assertIn("NTASI-BATCH-CATALOG-STAGE.TAG", startnet)
        self.assertIn("batch-catalog.cmd", startnet)
        self.assertIn("catalog-winpe.result", startnet)
        self.assertIn("wpeutil shutdown", startnet)
        self.assertNotIn(".pfx", startnet.lower())

        winpeshl = mod.render_winpe_winpeshl_ini()
        self.assertIn("[LaunchApps]", winpeshl)
        self.assertIn("ntasi-batch-catalog.cmd", winpeshl)

        # FM7: Secret guard MUST reject any .pfx / .p12 / .key file inside VM stage
        with tempfile.TemporaryDirectory() as tmp:
            stage = Path(tmp) / "vm-stage"
            (stage / "packages" / "AppleAvd").mkdir(parents=True)
            (stage / "packages" / "AppleAvd" / "AppleAvd.inf").write_text("ok", encoding="utf-8")
            mod.assert_no_private_keys(stage)  # Clean stage passes

            secret = stage / "packages" / "AppleAvd" / "leaked.pfx"
            secret.write_bytes(b"SECRET")
            with self.assertRaises(mod.BatchSignError):
                mod.assert_no_private_keys(stage)

        # FM6: WinPE result parser fails closed on non-zero aggregate or per-package failure
        with tempfile.TemporaryDirectory() as tmp:
            res_dir = Path(tmp) / "results"
            res_dir.mkdir()
            (res_dir / "catalog-winpe.result").write_text("0\r\n", encoding="utf-8")
            (res_dir / "per-package.status").write_text(
                "AicHal|HalExtAppleInterruptController.cat|0\r\n"
                "AppleAvd|AppleAvd.cat|0\r\n"
                "AppleAve|AppleAve.cat|0\r\n",
                encoding="utf-8",
            )
            parsed = mod.parse_winpe_results(res_dir, jobs)
            self.assertEqual(parsed["aggregate_rc"], 0)
            self.assertEqual(len(parsed["entries"]), 3)

            # Simulate one package failing inside WinPE
            (res_dir / "catalog-winpe.result").write_text("1\r\n", encoding="utf-8")
            (res_dir / "per-package.status").write_text(
                "AicHal|HalExtAppleInterruptController.cat|0\r\n"
                "AppleAvd|AppleAvd.cat|1\r\n"
                "AppleAve|AppleAve.cat|0\r\n",
                encoding="utf-8",
            )
            with self.assertRaises(mod.BatchSignError):
                mod.parse_winpe_results(res_dir, jobs)

    def test_fm15_fm16_qemu_usb_storage_fat32_and_stage_headroom_sizing(self) -> None:
        mod = load_tool_module()
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)

            # FM16: Small stage still allocates >= 264 MiB for 4 KiB-cluster FAT32.
            small = tmp_path / "small"
            small.mkdir()
            (small / "tiny.inf").write_bytes(b"x" * 1024)
            self.assertGreaterEqual(mod.compute_stage_image_mb(small, job_count=1), 264)

            # FM16: Many tiny files account for FAT32 cluster slack, not just raw byte sum.
            many = tmp_path / "many"
            many.mkdir()
            for i in range(1000):
                (many / f"f{i:04d}.txt").write_bytes(b"a")
            slack_mb = mod.compute_stage_image_mb(many, job_count=1)
            # 1000 files * 32 KiB worst-case slack = ~31 MiB; with headroom must exceed raw 1 MiB.
            self.assertGreaterEqual(slack_mb, 264)
            # Directly verify helper grows with file count when large enough to exceed floor.
            large_base_mb = mod.compute_stage_image_mb_from_sizes([250 * 1024 * 1024], job_count=1)
            large_slack_mb = mod.compute_stage_image_mb_from_sizes(
                [250 * 1024 * 1024] + [1] * 2048, job_count=1
            )
            self.assertGreaterEqual(
                large_slack_mb - large_base_mb,
                60,
                "cluster slack for 2048 tiny files must add >= 60 MiB above base",
            )

            # FM16: Large 130 MiB multi-package batch (e.g. AppleAgxWddm + peers) gets ample headroom.
            agx_batch_mb = mod.compute_stage_image_mb_from_sizes(
                [35_000_000, 35_000_000, 35_000_000, 20_000_000, 3_000_000, 500_000, 200_000],
                job_count=3,
            )
            self.assertGreaterEqual(agx_batch_mb, 264)
            self.assertGreaterEqual(agx_batch_mb - 129, 128)

            # FM16: hdiutil command explicitly formats MS-DOS FAT32 (never ambiguous MS-DOS -> FAT16).
            dmg_cmd = mod.build_stage_dmg_create_command(tmp_path / "stage.dmg", agx_batch_mb)
            self.assertIn("-fs", dmg_cmd)
            fs_val = dmg_cmd[dmg_cmd.index("-fs") + 1]
            self.assertEqual(fs_val, "MS-DOS FAT32")

            # FM15: QEMU command uses usb-storage + cache=writeback (never nvme + cache=unsafe).
            qemu_cmd = mod.build_qemu_winpe_command(
                qemu_lock=tmp_path / "qemu.lock",
                qemu_bin=Path("/usr/bin/qemu-system-aarch64"),
                firmware_args=["-bios", "/tmp/edk2.fd"],
                stage_dmg=tmp_path / "stage.dmg",
                winpe_boot_dmg=tmp_path / "boot.dmg",
                serial_log=tmp_path / "serial.log",
            )
            joined = " ".join(qemu_cmd)
            self.assertIn("usb-storage,drive=stage,removable=on", joined)
            self.assertNotIn("-device nvme", joined)
            self.assertIn("id=stage,format=raw", joined)
            self.assertIn("cache=writeback", joined)
            self.assertNotIn("cache=unsafe", joined)

    def test_fm17_fm18_winpe_post_verify_and_missing_catalog_diagnostics(self) -> None:
        mod = load_tool_module()
        jobs = [
            mod.CatalogJob(
                package_name="AppleAgxWddm",
                inf_name="AppleAgxWddm.inf",
                cdf_name="AppleAgxWddm.cdf",
                catalog_name="AppleAgxWddm.cat",
                members=["AppleAgxWddm.sys"],
            ),
            mod.CatalogJob(
                package_name="AppleAne",
                inf_name="AppleAne.inf",
                cdf_name="AppleAne.cdf",
                catalog_name="AppleAne.cat",
                members=["AppleAne.sys"],
            ),
        ]

        # FM17: batch-catalog.cmd checks size > 0 per job AND performs final post-batch verification.
        batch_cmd = mod.render_winpe_batch_script(jobs)
        self.assertIn("LEQ 0", batch_cmd, "must reject zero-byte .cat files")
        self.assertIn("post-verify", batch_cmd.lower(), "must run final post-batch verification pass")
        # Each job's .cat must be verified again AFTER all makecat invocations finish.
        last_makecat_idx = batch_cmd.rfind("makecat.exe")
        for job in jobs:
            self.assertGreater(
                batch_cmd.find(job.catalog_name, last_makecat_idx),
                last_makecat_idx,
                f"post-batch verification must re-check {job.catalog_name} after final makecat",
            )

        # FM18: Missing-.cat diagnostics surface per-job makecat log, status, dir listing, and serial tail.
        with tempfile.TemporaryDirectory() as tmp:
            mp = Path(tmp) / "mnt"
            res_dir = mp / "results"
            pkg_dir = mp / "packages" / "AppleAgxWddm"
            res_dir.mkdir(parents=True)
            pkg_dir.mkdir(parents=True)
            (pkg_dir / "AppleAgxWddm.inf").write_text("inf", encoding="utf-8")
            (pkg_dir / "AppleAgxWddm.sys").write_bytes(b"MZ")
            (res_dir / "000_AppleAgxWddm__AppleAgxWddm.log").write_text(
                "opened: AppleAgxWddm.cdf\nprocessing: <HASH>AppleAgxWddm.sys\nSucceeded\n",
                encoding="utf-8",
            )
            (res_dir / "per-package.status").write_text(
                "AppleAgxWddm|AppleAgxWddm.cat|0\r\nAppleAne|AppleAne.cat|0\r\n",
                encoding="utf-8",
            )
            serial_log = Path(tmp) / "serial.log"
            serial_log.write_text("UEFI boot line 1\nWinPE shutdown complete\n", encoding="utf-8")

            diag = mod.format_winpe_missing_catalog_diagnostics(
                mount_point=mp,
                job_index=0,
                job=jobs[0],
                serial_log=serial_log,
            )
            self.assertIn("AppleAgxWddm/AppleAgxWddm.cat", diag)
            self.assertIn("processing: <HASH>AppleAgxWddm.sys", diag)
            self.assertIn("AppleAgxWddm|AppleAgxWddm.cat|0", diag)
            self.assertIn("AppleAgxWddm.inf", diag)
            self.assertIn("WinPE shutdown complete", diag)


class RealHostOsslSignCodeTests(unittest.TestCase):
    def test_real_osslsigncode_pe_embed_signing_both_cert_roles(self) -> None:
        ossl = os.environ.get("OSSLSIGNCODE") or shutil.which("osslsigncode")
        certs = _find_host_wdk_certs()
        if not ossl or certs is None:
            self.skipTest("real osslsigncode or WDK test certificates not present on host")

        mod = load_tool_module()
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            pe_raw = make_minimal_arm64_pe()

            # 1. Embed-sign a normal driver PE with OEM_Test_Cert_2017.pfx
            drv_pe = tmp_path / "SampleDrv.sys"
            drv_pe.write_bytes(pe_raw)
            drv_spec = mod.CertSpec(
                role="driver",
                pfx_path=certs / "OEM_Test_Cert_2017.pfx",
                intermediate_path=certs / "OEM_Intermediate_Cert_2017.cer",
                expected_subject="CN=Windows OEM Test Cert 2017 (TEST ONLY)",
            )
            mod.embed_sign_pe(drv_pe, drv_spec, ossl, description="Test Driver")
            mod.verify_pe_signature(drv_pe, drv_spec, ossl)

            # 2. Re-signing an ALREADY-signed PE with HAL cert must strip the old cert
            #    and produce a clean HAL Extension signature (FM5).
            hal_pe = tmp_path / "HalExtSample.dll"
            shutil.copy2(drv_pe, hal_pe)
            hal_spec = mod.CertSpec(
                role="hal_extension",
                pfx_path=certs / "OEM_HAL_Extension_Test_Cert_2017.pfx",
                intermediate_path=certs / "OEM_Intermediate_Cert_2017.cer",
                expected_subject="CN=Windows OEM HAL Extension Test Cert 2017 (TEST ONLY)",
            )
            mod.embed_sign_pe(hal_pe, hal_spec, ossl, description="Test HAL Extension")
            mod.verify_pe_signature(hal_pe, hal_spec, ossl)


class PeOnlyAndFullSkuSigningTests(unittest.TestCase):
    def _run_tool(self, *args: str, env: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [sys.executable, str(TOOL_PATH), *args],
            cwd=REPO,
            env=env,
            text=True,
            capture_output=True,
        )

    def _populate_full_sku_build_tree(self, build_root: Path, sku: str) -> dict:
        """Build a synthetic full-SKU profile build tree matching every driver in `sku`."""
        res = subprocess.run(
            [sys.executable, str(DRIVER_CLI), "profile", "show", sku, "--json"],
            cwd=REPO,
            text=True,
            capture_output=True,
            check=True,
        )
        profile = json.loads(res.stdout)
        pe_bytes = make_minimal_arm64_pe()
        mod = load_tool_module()
        sku_root = build_root / "profiles" / sku

        def _stage_inf_pkg(pkg_name: str, dst_dir: Path) -> None:
            dst_dir.mkdir(parents=True, exist_ok=True)
            src_dir = DRIVERS_DIR / pkg_name
            if pkg_name == "AppleAgxWddm":
                # Render Triton INF so render_inf.py --check validates layout without needing
                # a real Mesa-compiled AuroraD3D11.dll export table.
                rendered = subprocess.check_output(
                    [sys.executable, str(DRIVERS_DIR / "AppleAgxWddm" / "render_inf.py"), "triton"],
                    cwd=REPO,
                    text=True,
                )
                inf_path = dst_dir / "AppleAgxWddm.inf"
                inf_path.write_text(rendered, encoding="utf-8")
                parsed = mod.parse_inf(inf_path)
                for rel in parsed.source_files:
                    target = dst_dir / rel
                    target.parent.mkdir(parents=True, exist_ok=True)
                    if rel.lower().endswith(".json"):
                        target.write_text('{"icd": true}\n', encoding="utf-8")
                    else:
                        target.write_bytes(pe_bytes)
                return

            src_infs = sorted(
                p for p in src_dir.iterdir()
                if p.is_file() and p.suffix.lower() in (".inf", ".inx")
            )
            self.assertTrue(src_infs, f"expected INF/INX in {src_dir}")
            for src_inf in src_infs:
                inf_name = src_inf.stem + ".inf"
                text = (
                    src_inf.read_text(encoding="utf-8")
                    .replace("$ARCH$", "arm64")
                    .replace("$DRIVERVER$", "01/01/2027,1.0.0.0")
                    .replace("$KMDFVERSION$", "1.33")
                )
                inf_path = dst_dir / inf_name
                inf_path.write_text(text, encoding="utf-8")
                parsed = mod.parse_inf(inf_path)
                for rel in parsed.source_files:
                    target = dst_dir / rel
                    target.parent.mkdir(parents=True, exist_ok=True)
                    if rel.lower().endswith((".sys", ".dll", ".exe")):
                        target.write_bytes(pe_bytes)
                    else:
                        target.write_text("data\n", encoding="utf-8")

        for drv in profile["drivers"]:
            packages = profile["installer_packages"][drv]
            if len(packages) > 1:
                for pkg_name in packages:
                    _stage_inf_pkg(pkg_name, sku_root / drv / pkg_name)
                continue
            canonical = profile["driver_dirs"][drv]
            src_dir = DRIVERS_DIR / canonical
            has_src_inf = any(
                p.is_file() and p.suffix.lower() in (".inf", ".inx")
                for p in src_dir.iterdir()
            )
            dst_dir = sku_root / drv
            if has_src_inf:
                _stage_inf_pkg(canonical, dst_dir)
            else:
                dst_dir.mkdir(parents=True, exist_ok=True)
                (dst_dir / f"{canonical}.sys").write_bytes(pe_bytes)
                (dst_dir / f"{canonical}.pdb").write_bytes(b"DEBUG")
                (dst_dir / f"{canonical}.unsigned.sys").write_bytes(pe_bytes)

        return profile

    def test_fm11_full_sku_profile_sign_plan_only_across_representative_skus(self) -> None:
        env = os.environ.copy()
        env["AGX_WDDM_D3D11_BACKEND"] = "triton"
        for sku in ("j313", "j516c", "j704", "j813", "j804", "j700", "j773g"):
            with self.subTest(sku=sku), tempfile.TemporaryDirectory() as tmp:
                tmp_path = Path(tmp)
                certs = _create_fake_certs_dir(tmp_path)
                build_root = tmp_path / "build"
                profile = self._populate_full_sku_build_tree(build_root, sku)

                res = subprocess.run(
                    [
                        sys.executable, str(DRIVER_CLI), "profile", "sign", sku,
                        "--build-root", str(build_root),
                        "--certs-dir", str(certs),
                        "--backend", "plan-only",
                    ],
                    cwd=REPO,
                    env=env,
                    text=True,
                    capture_output=True,
                )
                self.assertEqual(res.returncode, 0, f"{sku} failed:\n{res.stderr}")
                plan = json.loads(res.stdout)
                self.assertEqual(plan["sku"], sku)
                expected_pkgs = {
                    pkg
                    for pkgs in profile["installer_packages"].values()
                    for pkg in pkgs
                }
                by_name = {p["name"]: p for p in plan["packages"]}
                self.assertEqual(set(by_name.keys()), expected_pkgs)

                # AppleTso remains intentionally PE-only; AppleCpuFreqPep now ships unified INF + catalog.
                self.assertIn("AppleTso", by_name)
                self.assertTrue(by_name["AppleTso"]["pe_only"])
                self.assertEqual(by_name["AppleTso"]["catalogs"], [])
                self.assertEqual(by_name["AppleTso"]["pe_files"], ["AppleTso.sys"])
                self.assertEqual(by_name["AppleTso"]["cert_role"], "driver")
                self.assertEqual(by_name["AppleTso"]["pfx"], "OEM_Test_Cert_2017.pfx")

                self.assertIn("AppleCpuFreqPep", by_name)
                self.assertFalse(by_name["AppleCpuFreqPep"]["pe_only"])
                self.assertEqual(len(by_name["AppleCpuFreqPep"]["catalogs"]), 1)
                self.assertEqual(
                    by_name["AppleCpuFreqPep"]["catalogs"][0]["catalog"],
                    "AppleCpuFreqPep.cat",
                )
                self.assertEqual(by_name["AppleCpuFreqPep"]["pe_files"], ["AppleCpuFreqPep.sys"])

                # INF-bearing packages still carry catalogs and pe_only=False.
                self.assertFalse(by_name["AppleNvme"]["pe_only"])
                self.assertEqual(len(by_name["AppleNvme"]["catalogs"]), 1)
                self.assertFalse(by_name["AicHal"]["pe_only"])
                self.assertEqual(by_name["AicHal"]["cert_role"], "hal_extension")

    def test_fm11_fm13_fm14_pe_only_e2e_signing_and_zero_catalog_backend(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            certs = _create_fake_certs_dir(tmp_path)
            pe_bytes = make_minimal_arm64_pe()
            build_root = tmp_path / "build"
            sku_root = build_root / "profiles" / "j813"

            # Mix INF packages (avd + unified INF cpufreq-pep) with PE-only package (tso).
            avd = sku_root / "avd"
            avd.mkdir(parents=True)
            (avd / "AppleAvd.inf").write_text(
                (DRIVERS_DIR / "AppleAvd" / "AppleAvd.inx").read_text(encoding="utf-8").replace("$ARCH$", "arm64"),
                encoding="utf-8",
            )
            (avd / "AppleAvd.sys").write_bytes(pe_bytes)
            (avd / "AuroraVideoDecMft.dll").write_bytes(pe_bytes)

            # Test flat build slug discovery (apple-cpufreq-pep) with unified AppleCpuFreqPep.inf
            # and junk artifacts that must not leak.
            pep = build_root / "apple-cpufreq-pep"
            pep.mkdir(parents=True)
            (pep / "AppleCpuFreqPep.inf").write_text(
                (DRIVERS_DIR / "AppleCpuFreqPep" / "AppleCpuFreqPep.inx")
                .read_text(encoding="utf-8")
                .replace("$ARCH$", "arm64"),
                encoding="utf-8",
            )
            (pep / "AppleCpuFreqPep.sys").write_bytes(pe_bytes)
            (pep / "AppleCpuFreqPep.pdb").write_bytes(b"DEBUG")
            (pep / "AppleCpuFreqPep.unsigned.sys").write_bytes(pe_bytes)
            (pep / "rogue.pfx").write_bytes(b"SECRET")

            tso = sku_root / "tso"
            tso.mkdir(parents=True)
            (tso / "appletso.SYS").write_bytes(pe_bytes)
            (tso / "AppleTso.pdb").write_bytes(b"DEBUG")

            log_path = tmp_path / "ossl.log"
            fake_makecat = tmp_path / "fake-makecat"
            fake_ossl = tmp_path / "fake-osslsigncode"
            _write_fake_makecat(fake_makecat)
            _write_fake_osslsigncode(fake_ossl, log_path)

            out_dir = tmp_path / "signed-mixed"
            res = self._run_tool(
                "--sku", "j813",
                "--only", "avd,cpufreq-pep,tso",
                "--build-root", str(build_root),
                "--output-dir", str(out_dir),
                "--certs-dir", str(certs),
                "--makecat", str(fake_makecat),
                "--osslsigncode", str(fake_ossl),
                "--backend", "local-makecat",
                "--json",
            )
            self.assertEqual(res.returncode, 0, f"stdout:\n{res.stdout}\nstderr:\n{res.stderr}")
            summary = json.loads(res.stdout)
            self.assertEqual(summary["package_count"], 3)
            self.assertEqual(summary["catalog_count"], 2)
            by_name = {p["name"]: p for p in summary["packages"]}
            self.assertTrue(all(p["verified"] for p in summary["packages"]))
            self.assertFalse(by_name["AppleCpuFreqPep"]["pe_only"])
            self.assertEqual(
                [c["catalog"] for c in by_name["AppleCpuFreqPep"]["catalogs"]],
                ["AppleCpuFreqPep.cat"],
            )
            self.assertTrue(by_name["AppleTso"]["pe_only"])
            self.assertEqual(by_name["AppleTso"]["catalogs"], [])

            # Output contains clean INF+CAT+CDF+SYS for AppleCpuFreqPep, and ONLY .sys for PE-only AppleTso.
            self.assertEqual(
                sorted(p.name for p in (out_dir / "AppleCpuFreqPep").iterdir()),
                ["AppleCpuFreqPep.cat", "AppleCpuFreqPep.cdf", "AppleCpuFreqPep.inf", "AppleCpuFreqPep.sys"],
            )
            self.assertEqual([p.name for p in (out_dir / "AppleTso").iterdir()], ["AppleTso.sys"])
            self.assertEqual(list(out_dir.rglob("*.pfx")), [])

            calls = [json.loads(line) for line in log_path.read_text(encoding="utf-8").splitlines() if line.strip()]
            signed_inputs = {c["in"] for c in calls if c["op"] == "sign"}
            self.assertEqual(
                signed_inputs,
                {
                    "AppleAvd.sys",
                    "AuroraVideoDecMft.dll",
                    "AppleAvd.cat",
                    "AppleCpuFreqPep.sys",
                    "AppleCpuFreqPep.cat",
                    "AppleTso.sys",
                },
            )

            # FM14: PE-only subset with --backend qemu must NOT require qemu/winpe/makecat at all!
            out_pe_only = tmp_path / "signed-pe-only"
            clean_env = {
                k: v for k, v in os.environ.items()
                if k not in ("MAKECAT", "SDK_ROOT", "QEMU", "UEFI_CODE", "WINDOWS_SETUP_TREE", "AURORA_ASAHI_WORKSPACE")
            }
            res_pe_only = self._run_tool(
                "--sku", "j813",
                "--only", "tso",
                "--build-root", str(build_root),
                "--output-dir", str(out_pe_only),
                "--certs-dir", str(certs),
                "--osslsigncode", str(fake_ossl),
                "--backend", "qemu",
                "--json",
                env=clean_env,
            )
            self.assertEqual(res_pe_only.returncode, 0, f"stderr:\n{res_pe_only.stderr}")
            pe_summary = json.loads(res_pe_only.stdout)
            self.assertEqual(pe_summary["package_count"], 1)
            self.assertEqual(pe_summary["catalog_count"], 0)
            self.assertTrue((out_pe_only / "AppleTso" / "AppleTso.sys").is_file())
            self.assertTrue((out_pe_only / "MANIFEST.json").is_file())
            self.assertTrue((out_pe_only / "SHA256SUMS.txt").is_file())

            # --packages-dir pointing directly at a PE-only directory matches symmetrically with INF dirs.
            res_direct_dir = self._run_tool(
                "--packages-dir", str(tso),
                "--certs-dir", str(certs),
                "--backend", "plan-only",
            )
            self.assertEqual(res_direct_dir.returncode, 0, res_direct_dir.stderr)
            direct_plan = json.loads(res_direct_dir.stdout)
            self.assertEqual([p["name"] for p in direct_plan["packages"]], ["AppleTso"])
            self.assertTrue(direct_plan["packages"][0]["pe_only"])

    def test_fm12_fm13_fail_closed_for_missing_inf_and_broken_pe_only(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            certs = _create_fake_certs_dir(tmp_path)
            pe_bytes = make_minimal_arm64_pe()
            build_root = tmp_path / "build"
            sku_root = build_root / "profiles" / "j813"

            # 1. FM12: INF-bearing drivers (avd, cpufreq-pep) with .sys ONLY, missing .inf -> MUST fail closed!
            avd = sku_root / "avd"
            avd.mkdir(parents=True)
            (avd / "AppleAvd.sys").write_bytes(pe_bytes)
            r_avd_sku = self._run_tool(
                "--sku", "j813", "--only", "avd",
                "--build-root", str(build_root),
                "--certs-dir", str(certs),
                "--backend", "plan-only",
            )
            self.assertNotEqual(r_avd_sku.returncode, 0)
            self.assertIn("avd", r_avd_sku.stderr.lower())

            r_avd_pkg = self._run_tool(
                "--package", str(avd),
                "--certs-dir", str(certs),
                "--backend", "plan-only",
            )
            self.assertNotEqual(r_avd_pkg.returncode, 0)
            self.assertIn(".inf", r_avd_pkg.stderr.lower())

            pep_no_inf = sku_root / "cpufreq-pep"
            pep_no_inf.mkdir(parents=True)
            (pep_no_inf / "AppleCpuFreqPep.sys").write_bytes(pe_bytes)
            r_pep_no_inf = self._run_tool(
                "--sku", "j813", "--only", "cpufreq-pep",
                "--build-root", str(build_root),
                "--certs-dir", str(certs),
                "--backend", "plan-only",
            )
            self.assertNotEqual(r_pep_no_inf.returncode, 0)
            self.assertIn("cpufreq-pep", r_pep_no_inf.stderr.lower())

            # 2. FM12: Unknown --package with .sys and no .inf -> MUST fail closed!
            unknown = tmp_path / "RandomDriver"
            unknown.mkdir()
            (unknown / "RandomDriver.sys").write_bytes(pe_bytes)
            r_unknown = self._run_tool(
                "--package", str(unknown),
                "--certs-dir", str(certs),
                "--backend", "plan-only",
            )
            self.assertNotEqual(r_unknown.returncode, 0)
            self.assertIn(".inf", r_unknown.stderr.lower())

            # 3. FM13: PE-only driver missing .sys (only .pdb and .unsigned.sys) -> MUST fail closed!
            tso_missing = sku_root / "tso"
            tso_missing.mkdir(parents=True)
            (tso_missing / "AppleTso.pdb").write_bytes(b"DEBUG")
            (tso_missing / "AppleTso.unsigned.sys").write_bytes(pe_bytes)
            r_tso_missing = self._run_tool(
                "--sku", "j813", "--only", "tso",
                "--build-root", str(build_root),
                "--certs-dir", str(certs),
                "--backend", "plan-only",
            )
            self.assertNotEqual(r_tso_missing.returncode, 0)
            self.assertIn("tso", r_tso_missing.stderr.lower())

            # 4. FM13: PE-only driver with corrupt non-PE or truncated/bogus MZ-prefixed .sys -> MUST fail closed!
            bogus_mz_hdr = bytearray(0x80)
            bogus_mz_hdr[0:2] = b"MZ"
            struct.pack_into("<I", bogus_mz_hdr, 0x3C, 0x40)
            bogus_mz_hdr[0x40:0x44] = b"NOPE"
            for bad_label, bad_bytes in (
                ("non-mz", b"NOT-A-PE-BINARY"),
                ("truncated-mz", b"MZ-TRUNCATED"),
                ("bogus-pe-sig", bytes(bogus_mz_hdr)),
            ):
                with self.subTest(corrupt_pe=bad_label):
                    (tso_missing / "AppleTso.sys").write_bytes(bad_bytes)
                    r_tso_corrupt = self._run_tool(
                        "--sku", "j813", "--only", "tso",
                        "--build-root", str(build_root),
                        "--certs-dir", str(certs),
                        "--backend", "plan-only",
                    )
                    self.assertNotEqual(r_tso_corrupt.returncode, 0, bad_label)
                    self.assertIn("pe", r_tso_corrupt.stderr.lower(), bad_label)

            # 5. FM14: PE-only package signed with wrong cert subject -> MUST fail closed!
            (tso_missing / "AppleTso.sys").write_bytes(pe_bytes)
            bad_ossl = tmp_path / "bad-ossl"
            _write_fake_osslsigncode(bad_ossl, tmp_path / "bad.log", wrong_subject=True)
            r_bad_cert = self._run_tool(
                "--sku", "j813", "--only", "tso",
                "--build-root", str(build_root),
                "--output-dir", str(tmp_path / "out-bad-pe"),
                "--certs-dir", str(certs),
                "--osslsigncode", str(bad_ossl),
                "--backend", "local-makecat",
            )
            self.assertNotEqual(r_bad_cert.returncode, 0)
            self.assertIn("signer", r_bad_cert.stderr.lower())
            self.assertFalse((tmp_path / "out-bad-pe" / "MANIFEST.json").exists())


class ToolsDriverCliWiringTests(unittest.TestCase):
    def test_fm10_tools_driver_sign_and_profile_sign_help(self) -> None:
        r1 = subprocess.run(
            [sys.executable, str(DRIVER_CLI), "sign", "--help"],
            cwd=REPO, text=True, capture_output=True,
        )
        self.assertEqual(r1.returncode, 0, r1.stderr)
        self.assertIn("--backend", r1.stdout)

        r2 = subprocess.run(
            [sys.executable, str(DRIVER_CLI), "profile", "sign", "--help"],
            cwd=REPO, text=True, capture_output=True,
        )
        self.assertEqual(r2.returncode, 0, r2.stderr)
        self.assertIn("sku", r2.stdout.lower())


if __name__ == "__main__":
    unittest.main()
