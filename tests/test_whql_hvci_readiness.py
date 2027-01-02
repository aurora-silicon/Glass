#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Failure-mode-driven tests for tests/check-whql-hvci-readiness.py.

Maps directly to docs/FAILURE-MODES-signing-dch-hvci.md:
  - FM-HVCI-PE-1..6: PE section permissions, alignment, DllCharacteristics,
    GUARD_CF, zero-characteristic orphan sections, FORCE_INTEGRITY policy.
  - FM-HVCI-SRC-1..5: Pool NX, ExInitializeDriverRuntime(DrvRtPoolNxOptIn) +
    POOL_NX_OPTIN=1, MmMapIoSpace/MmMapIoSpaceEx, MdlMappingNoExecute on
    MmGetSystemAddressForMdlSafe & KernelMode MmMapLockedPagesSpecifyCache,
    MmAllocateContiguousMemory, PAGE_EXECUTE*, writable-executable #pragma.
  - FM-DCH-INF-1..4: PnpLockdown=1, DIRID 13 isolation, HKLM classification
    (InfVerif 1304/1308), DriverVer/CatalogFile/ClassGuid/NTarm64/AddService/
    SourceDisks/CoInstallers/hardcoded C:\\Windows checks.
  - FM-CHK-1..4: Comment/quote parsing (including SDDL semicolons), waiver
    ratchet, fail-closed empty --pe-dir, malformed/non-ARM64 PE handling.
"""

from __future__ import annotations

import importlib.util
import json
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


REPO = Path(__file__).resolve().parents[1]
CHECKER_PATH = REPO / "tests" / "check-whql-hvci-readiness.py"


def _load_checker():
    spec = importlib.util.spec_from_file_location("aurora_whql_hvci_readiness", CHECKER_PATH)
    assert spec is not None and spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


def _make_arm64_pe(
    *,
    machine: int = 0xAA64,
    magic: int = 0x20B,
    section_alignment: int = 0x1000,
    file_alignment: int = 0x200,
    subsystem: int = 1,
    dll_characteristics: int = 0x4160,
    sections: list[tuple[bytes, int]] | None = None,
    include_load_config: bool | None = None,
    load_config_size: int = 0x148,
    guard_flags: int = 0x10500,
    guard_cf_function_count: int = 4,
) -> bytes:
    """Build a minimal syntactically valid PE32+ image for unit-level PE tests."""
    if sections is None:
        sections = [
            (b".text", 0x68000020),
            (b".rdata", 0x48000040),
            (b".data", 0xC8000040),
            (b".pdata", 0x48000040),
            (b".reloc", 0x42000040),
        ]
    if include_load_config is None:
        include_load_config = bool(dll_characteristics & 0x4000)

    pe_offset = 0x80
    opt_size = 240  # Standard PE32+ optional header with 16 data directories
    dos = bytearray(pe_offset)
    dos[0:2] = b"MZ"
    struct.pack_into("<I", dos, 0x3C, pe_offset)

    coff = struct.pack(
        "<4sHHIIIHH",
        b"PE\0\0",
        machine,
        len(sections),
        0,
        0,
        0,
        opt_size,
        0x0022,  # EXECUTABLE_IMAGE | LARGE_ADDRESS_AWARE
    )

    opt = bytearray(opt_size)
    struct.pack_into("<H", opt, 0, magic)
    struct.pack_into("<I", opt, 16, 0x1000)  # AddressOfEntryPoint
    struct.pack_into("<I", opt, 32, section_alignment)
    struct.pack_into("<I", opt, 36, file_alignment)
    struct.pack_into("<H", opt, 40, 10)  # MajorOSVersion
    struct.pack_into("<H", opt, 48, 10)  # MajorSubsystemVersion
    struct.pack_into("<I", opt, 56, 0x1000 * (len(sections) + 1))  # SizeOfImage
    struct.pack_into("<I", opt, 60, 0x400)  # SizeOfHeaders
    struct.pack_into("<H", opt, 68, subsystem)
    struct.pack_into("<H", opt, 70, dll_characteristics)
    struct.pack_into("<I", opt, 108, 16)  # NumberOfRvaAndSizes

    sec_table = bytearray()
    raw_cursor = 0x400
    rva_cursor = 0x1000
    rdata_rva = None
    rdata_raw = None
    for name, chars in sections:
        padded = name[:8].ljust(8, b"\x00")
        if name == b".rdata" and rdata_rva is None:
            rdata_rva = rva_cursor
            rdata_raw = raw_cursor
        sec_table += struct.pack(
            "<8sIIIIIIHHI",
            padded,
            0x200,
            rva_cursor,
            0x200,
            raw_cursor,
            0,
            0,
            0,
            0,
            chars,
        )
        rva_cursor += max(section_alignment, 0x1000)
        raw_cursor += 0x200

    if include_load_config and rdata_rva is not None:
        # DataDirectory[10] (LOAD_CONFIG) lives at opt + 112 + 10*8 = opt + 192
        struct.pack_into("<II", opt, 192, rdata_rva, load_config_size)

    image = bytearray(dos + coff + opt + sec_table)
    if len(image) < 0x400:
        image.extend(b"\x00" * (0x400 - len(image)))
    image.extend(b"\x00" * (0x200 * len(sections)))

    if include_load_config and rdata_raw is not None:
        struct.pack_into("<I", image, rdata_raw, load_config_size)
        if load_config_size >= 0x94:
            struct.pack_into(
                "<QQQQI",
                image,
                rdata_raw + 0x70,
                0x140002100,  # GuardCFCheckFunctionPointer
                0x140002108,  # GuardCFDispatchFunctionPointer
                0x140002110,  # GuardCFFunctionTable
                guard_cf_function_count,
                guard_flags,
            )

    return bytes(image)


GOOD_INX = """\
; SPDX-License-Identifier: MIT
[Version]
Signature   = "$WINDOWS NT$"
Class       = System
ClassGuid   = {4D36E97D-E325-11CE-BFC1-08002BE10318}
Provider    = %ProviderName%
DriverVer   = 01/01/2027,1.0.0.1
CatalogFile = GoodDrv.cat
PnpLockdown = 1

[DestinationDirs]
DefaultDestDir = 13

[SourceDisksNames]
1 = %DiskName%,,,""

[SourceDisksFiles]
GoodDrv.sys = 1,,

[Manufacturer]
%ManufacturerName% = Models,NT$ARCH$.10.0...26100

[Models.NT$ARCH$.10.0...26100]
%GoodDrv.DeviceDesc% = GoodDrv_Install, ACPI\\AURA9999

[GoodDrv_Install.NT]
CopyFiles = DriverCopyFiles

[DriverCopyFiles]
GoodDrv.sys

[GoodDrv_Install.NT.HW]
AddReg = GoodDrv_Security

[GoodDrv_Security]
HKR,,Security,,"D:P(A;;GA;;;SY)(A;;GA;;;BA)"

[GoodDrv_Install.NT.Services]
AddService = GoodDrv, 0x00000002, GoodDrv_Service

[GoodDrv_Service]
DisplayName   = %GoodDrv.ServiceDesc%
ServiceType   = 1
StartType     = 3
ErrorControl  = 1
ServiceBinary = %13%\\GoodDrv.sys

[Strings]
ProviderName        = "Aurora Silicon"
ManufacturerName    = "Aurora Silicon"
DiskName            = "Good Driver Disk"
GoodDrv.DeviceDesc  = "Good Test Device"
GoodDrv.ServiceDesc = "Good Test Driver"
"""


class PeHvciInspectionTests(unittest.TestCase):
    def setUp(self) -> None:
        self.mod = _load_checker()

    def test_compliant_arm64_sys_passes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp) / "GoodDrv.sys"
            p.write_bytes(_make_arm64_pe())
            res = self.mod.inspect_pe_file(p)
            self.assertEqual(res["errors"], [], res)
            self.assertEqual(res["section_alignment"], 0x1000)
            self.assertTrue(res["flags"]["nx_compat"])
            self.assertTrue(res["flags"]["dynamic_base"])
            self.assertTrue(res["flags"]["high_entropy_va"])
            self.assertTrue(res["flags"]["guard_cf"])

    def test_fm_hvci_pe_1_rejects_rwx_section(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp) / "BadRwx.sys"
            p.write_bytes(
                _make_arm64_pe(
                    sections=[
                        (b".text", 0xE8000020),  # R | W | X
                        (b".rdata", 0x48000040),
                    ]
                )
            )
            res = self.mod.inspect_pe_file(p)
            self.assertTrue(any("RWX" in e for e in res["errors"]), res["errors"])

    def test_fm_hvci_pe_2_rejects_subpage_alignment(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp) / "BadAlign.sys"
            p.write_bytes(_make_arm64_pe(section_alignment=0x200))
            res = self.mod.inspect_pe_file(p)
            self.assertTrue(any("SectionAlignment" in e for e in res["errors"]), res["errors"])

    def test_fm_hvci_pe_3_rejects_missing_mitigations_and_tsaware(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp) / "BadFlags.sys"
            # Missing NX_COMPAT, DYNAMIC_BASE, HIGH_ENTROPY_VA and sets TSAWARE
            p.write_bytes(_make_arm64_pe(dll_characteristics=0xC000))
            res = self.mod.inspect_pe_file(p)
            joined = "\n".join(res["errors"])
            self.assertIn("NX_COMPAT", joined)
            self.assertIn("DYNAMIC_BASE", joined)
            self.assertIn("HIGH_ENTROPY_VA", joined)
            self.assertIn("TERMINAL_SERVER_AWARE", joined)

    def test_fm_hvci_pe_4_rejects_missing_guard_cf_on_sys_but_allows_halext(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            sys_p = Path(tmp) / "NoCfg.sys"
            sys_p.write_bytes(_make_arm64_pe(dll_characteristics=0x0160))
            sys_res = self.mod.inspect_pe_file(sys_p)
            self.assertTrue(any("GUARD_CF" in e for e in sys_res["errors"]), sys_res["errors"])

            hal_p = Path(tmp) / "HalExtAppleInterruptController.dll"
            hal_p.write_bytes(_make_arm64_pe(dll_characteristics=0x0160))
            hal_res = self.mod.inspect_pe_file(hal_p)
            self.assertEqual(hal_res["errors"], [], hal_res)

    def test_fm_hvci_pe_4_rejects_guard_cf_with_missing_or_incomplete_load_config(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            no_lc = Path(tmp) / "NoLoadConfig.dll"
            no_lc.write_bytes(
                _make_arm64_pe(
                    subsystem=2,
                    dll_characteristics=0x4160,
                    include_load_config=False,
                )
            )
            res_no_lc = self.mod.inspect_pe_file(no_lc)
            self.assertTrue(
                any("LOAD_CONFIG" in e for e in res_no_lc["errors"]),
                res_no_lc["errors"],
            )

            short_lc = Path(tmp) / "ShortLoadConfig.sys"
            short_lc.write_bytes(_make_arm64_pe(load_config_size=0x70))
            res_short = self.mod.inspect_pe_file(short_lc)
            self.assertTrue(
                any("0x94" in e or "Size" in e for e in res_short["errors"]),
                res_short["errors"],
            )

            bad_flags = Path(tmp) / "BadGuardFlags.sys"
            bad_flags.write_bytes(_make_arm64_pe(guard_flags=0x0100))
            res_flags = self.mod.inspect_pe_file(bad_flags)
            self.assertTrue(
                any("GuardFlags" in e for e in res_flags["errors"]),
                res_flags["errors"],
            )

            zero_fids = Path(tmp) / "ZeroFids.sys"
            zero_fids.write_bytes(_make_arm64_pe(guard_cf_function_count=0))
            res_fids = self.mod.inspect_pe_file(zero_fids)
            self.assertTrue(
                any("GuardCFFunctionCount" in e for e in res_fids["errors"]),
                res_fids["errors"],
            )

    def test_fm_hvci_pe_5_rejects_zero_characteristic_orphan_section(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp) / "OrphanSec.sys"
            p.write_bytes(
                _make_arm64_pe(
                    sections=[
                        (b".text", 0x68000020),
                        (b"_guard_c", 0x00000000),
                    ]
                )
            )
            res = self.mod.inspect_pe_file(p)
            self.assertTrue(any("Characteristics == 0x0" in e for e in res["errors"]), res["errors"])

    def test_fm_hvci_pe_6_enforces_force_integrity_on_winbio_adapter(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            bad = Path(tmp) / "AppleMesaBioAdapter.dll"
            bad.write_bytes(_make_arm64_pe(subsystem=2, dll_characteristics=0x0160))
            res_bad = self.mod.inspect_pe_file(bad)
            self.assertTrue(any("FORCE_INTEGRITY" in e for e in res_bad["errors"]), res_bad["errors"])

            good = Path(tmp) / "AppleMesaBioAdapter.dll"
            good.write_bytes(_make_arm64_pe(subsystem=2, dll_characteristics=0x01E0))
            res_good = self.mod.inspect_pe_file(good)
            self.assertEqual(res_good["errors"], [], res_good)

    def test_fm_chk_3_4_empty_pe_dir_and_malformed_or_non_arm64_pe(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            empty_res = self.mod.audit_pe_directory(Path(tmp))
            self.assertTrue(empty_res["errors"], "empty --pe-dir must fail closed")

            trunc = Path(tmp) / "Trunc.sys"
            trunc.write_bytes(b"MZ\x00\x00")
            self.assertTrue(self.mod.inspect_pe_file(trunc)["errors"])

            x64 = Path(tmp) / "X64.sys"
            x64.write_bytes(_make_arm64_pe(machine=0x8664))
            self.assertTrue(
                any("ARM64" in e for e in self.mod.inspect_pe_file(x64)["errors"])
            )


class SourceHvciAuditTests(unittest.TestCase):
    def setUp(self) -> None:
        self.mod = _load_checker()

    def _make_clean_repo(self, root: Path) -> None:
        (root / "tools" / "internal" / "driver").mkdir(parents=True)
        (root / "tools" / "internal" / "driver" / "kmdf-build-common.sh").write_text(
            "/DPOOL_NX_OPTIN=1\n"
            "KMDF_GUARD_CF=/guard:cf\n"
            "/align:0x1000 /nxcompat /dynamicbase /highentropyva\n"
            "/merge:_guard_check_icall_=.rdata /merge:_guard_dispatch_icall_=.rdata\n",
            encoding="utf-8",
        )
        drv = root / "drivers" / "GoodDrv"
        drv.mkdir(parents=True)
        (drv / "GoodDrv.c").write_text(
            "/* Comment naming ExAllocatePoolWithTag, NonPagedPool, MmMapIoSpace( is ok */\n"
            'static const char *s = "MmGetSystemAddressForMdlSafe(m, NormalPagePriority)";\n'
            "NTSTATUS DriverEntry(PDRIVER_OBJECT d, PUNICODE_STRING r) {\n"
            "    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);\n"
            "    void *p = ExAllocatePool2(POOL_FLAG_NON_PAGED, 64, 'dooG');\n"
            "    void *m = MmMapIoSpaceEx(pa, 0x1000, PAGE_READWRITE | PAGE_NOCACHE);\n"
            "    void *v = MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority | MdlMappingNoExecute);\n"
            "    void *k = MmMapLockedPagesSpecifyCache(mdl, KernelMode, MmCached, NULL, FALSE,\n"
            "                                           NormalPagePriority | MdlMappingNoExecute);\n"
            "    void *u = MmMapLockedPagesSpecifyCache(mdl, UserMode, MmCached, NULL, FALSE,\n"
            "                                           NormalPagePriority);\n"
            "    return STATUS_SUCCESS;\n"
            "}\n",
            encoding="utf-8",
        )
        (drv / "build-macos.sh").write_text(
            "source kmdf-build-common.sh\n",
            encoding="utf-8",
        )

    def test_clean_source_tree_passes_and_ignores_comments(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            self._make_clean_repo(root)
            res = self.mod.audit_source_tree(root)
            self.assertEqual(res["errors"], [], res["errors"])

    def test_fm_hvci_src_1_2_3_4_5_reject_every_banned_pattern(self) -> None:
        bad_cases = {
            "legacy_pool": "void f(void) { ExAllocatePoolWithTag(NonPagedPoolNx, 16, 't'); }",
            "exec_pool_type": "void f(void) { WdfMemoryCreate(NULL, NonPagedPool, 't', 16, &m, NULL); }",
            "exec_pool2_flag": "void f(void) { ExAllocatePool2(POOL_FLAG_NON_PAGED_EXECUTE, 16, 't'); }",
            "plain_mmio": "void f(void) { MmMapIoSpace(pa, 0x1000, MmNonCached); }",
            "exec_mmio_ex": "void f(void) { MmMapIoSpaceEx(pa, 0x1000, PAGE_EXECUTE_READWRITE); }",
            "mdl_sysaddr_no_nx": "void f(void) { MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority); }",
            "mdl_kernel_no_nx": "void f(void) { MmMapLockedPagesSpecifyCache(mdl, KernelMode, MmCached, NULL, FALSE, NormalPagePriority); }",
            "contig_legacy": "void f(void) { MmAllocateContiguousMemory(0x1000, high); }",
            "protect_exec": "void f(void) { MmProtectMdlSystemAddress(mdl, PAGE_EXECUTE_READ); }",
            "pragma_rwx": '#pragma section("RWXSEC", read, write, execute)\n',
        }
        for label, snippet in bad_cases.items():
            with self.subTest(label):
                with tempfile.TemporaryDirectory() as tmp:
                    root = Path(tmp)
                    self._make_clean_repo(root)
                    (root / "drivers" / "GoodDrv" / "Bad.c").write_text(snippet, encoding="utf-8")
                    res = self.mod.audit_source_tree(root)
                    self.assertTrue(res["errors"], f"{label} was not rejected")

    def test_fm_hvci_src_2_rejects_missing_driver_runtime_or_pool_nx_optin_or_guard_cf(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            self._make_clean_repo(root)
            bad_drv = root / "drivers" / "MissingNx"
            bad_drv.mkdir(parents=True)
            (bad_drv / "MissingNx.c").write_text(
                "NTSTATUS DriverEntry(PDRIVER_OBJECT d, PUNICODE_STRING r) { return 0; }\n",
                encoding="utf-8",
            )
            (bad_drv / "build-macos.sh").write_text(
                "source kmdf-build-common.sh\nKMDF_GUARD_CF=\n",
                encoding="utf-8",
            )
            res = self.mod.audit_source_tree(root)
            joined = "\n".join(res["errors"])
            self.assertIn("ExInitializeDriverRuntime", joined)
            self.assertIn("KMDF_GUARD_CF", joined)

    def test_standalone_build_script_missing_pool_nx_optin_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            self._make_clean_repo(root)
            (root / "tools" / "internal" / "driver" / "build-standalone-macos.sh").write_text(
                "clang-cl /kernel /guard:cf\nlld-link /driver\n",
                encoding="utf-8",
            )
            res = self.mod.audit_source_tree(root)
            joined = "\n".join(res["errors"])
            self.assertIn("POOL_NX_OPTIN", joined)
            self.assertIn("_guard_check_icall_", joined)


class InfDchAuditTests(unittest.TestCase):
    def setUp(self) -> None:
        self.mod = _load_checker()

    def _audit_single_inf(self, rel_path: str, content: str, *, strict_whcp: bool = False):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            target = root / rel_path
            target.parent.mkdir(parents=True)
            target.write_text(content, encoding="utf-8")
            return self.mod.audit_inf_tree(root, strict_whcp=strict_whcp, check_waivers=False)

    def test_clean_dch_inf_with_sddl_semicolons_passes(self) -> None:
        res = self._audit_single_inf("drivers/GoodDrv/GoodDrv.inx", GOOD_INX)
        self.assertEqual(res["errors"], [], res["errors"])

    def test_fm_dch_inf_1_rejects_missing_pnp_lockdown(self) -> None:
        bad = GOOD_INX.replace("PnpLockdown = 1\n", "")
        res = self._audit_single_inf("drivers/GoodDrv/GoodDrv.inx", bad)
        self.assertTrue(any("1324" in e or "PnpLockdown" in e for e in res["errors"]), res["errors"])

    def test_fm_dch_inf_2_rejects_missing_default_dest_dir_and_non_13_dirid(self) -> None:
        bad_dirid = GOOD_INX.replace("DefaultDestDir = 13", "DefaultDestDir = 12").replace("%13%", "%12%")
        res = self._audit_single_inf("drivers/GoodDrv/GoodDrv.inx", bad_dirid)
        self.assertTrue(any("DIRID" in e or "%13%" in e for e in res["errors"]), res["errors"])

        no_default = GOOD_INX.replace("DefaultDestDir = 13", "DriverCopyFiles = 13")
        res2 = self._audit_single_inf("drivers/GoodDrv/GoodDrv.inx", no_default)
        self.assertTrue(any("DefaultDestDir" in e for e in res2["errors"]), res2["errors"])

    def test_fm_dch_inf_3_rejects_unclassified_hklm_and_strict_whcp_flags_remediation(self) -> None:
        bad_hklm = GOOD_INX + '\n[GoodDrv_Install.NT.HW]\nAddReg = Extra\n[Extra]\nHKLM,"SOFTWARE\\Vendor\\Foo","Bar",0x00010001,1\n'
        res = self._audit_single_inf("drivers/GoodDrv/GoodDrv.inx", bad_hklm)
        self.assertTrue(any("1304" in e or "HKLM" in e for e in res["errors"]), res["errors"])

        # Sanctioned MFT/WIC prefixes on AppleAvd/AppleJpeg must remain tightly scoped:
        # arbitrary HKLM writes in those INFs must still fail closed.
        for rel in ("drivers/AppleAvd/AppleAvd.inx", "drivers/AppleJpeg/AppleJpeg.inx"):
            with self.subTest(inf=rel):
                extra = (
                    (REPO / rel).read_text(encoding="utf-8")
                    + '\n[Rogue_AddReg]\nHKLM,"SOFTWARE\\Vendor\\Rogue","Val",0x00010001,1\n'
                )
                rogue_res = self._audit_single_inf(rel, extra)
                self.assertTrue(
                    any("Rogue" in e and "1304" in e for e in rogue_res["errors"]),
                    rogue_res["errors"],
                )

    def test_fm_dch_inf_4_rejects_coinstallers_missing_sdf_bad_addservice_and_win32_path(self) -> None:
        bad_coinst = GOOD_INX + "\n[GoodDrv_Install.NT.CoInstallers]\nAddReg=Foo\n"
        self.assertTrue(self._audit_single_inf("drivers/GoodDrv/GoodDrv.inx", bad_coinst)["errors"])

        bad_sdf = GOOD_INX.replace("GoodDrv.sys = 1,,\n", "")
        self.assertTrue(self._audit_single_inf("drivers/GoodDrv/GoodDrv.inx", bad_sdf)["errors"])

        bad_addsvc = GOOD_INX.replace("0x00000002", "0x80000002")
        self.assertTrue(self._audit_single_inf("drivers/GoodDrv/GoodDrv.inx", bad_addsvc)["errors"])

        bad_win_path = GOOD_INX.replace(
            'HKR,,Security,,"D:P(A;;GA;;;SY)(A;;GA;;;BA)"',
            'HKR,,FwPath,,"C:\\Windows\\System32\\foo.bin"',
        )
        self.assertTrue(self._audit_single_inf("drivers/GoodDrv/GoodDrv.inx", bad_win_path)["errors"])

        bad_arch = GOOD_INX.replace("Models,NT$ARCH$.10.0...26100", "Models,NTamd64")
        self.assertTrue(self._audit_single_inf("drivers/GoodDrv/GoodDrv.inx", bad_arch)["errors"])


class LiveRepoWhqlHvciGateTests(unittest.TestCase):
    def test_live_repository_passes_source_build_and_inf_checks(self) -> None:
        proc = subprocess.run(
            [sys.executable, str(CHECKER_PATH), "--repo", str(REPO), "--json"],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(
            proc.returncode,
            0,
            f"check-whql-hvci-readiness.py failed on live repo:\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}",
        )
        report = json.loads(proc.stdout)
        self.assertEqual(report["errors"], [])
        self.assertGreaterEqual(report["summary"]["inf_count"], 44)
        self.assertGreaterEqual(report["summary"]["driver_entry_count"], 40)


if __name__ == "__main__":
    unittest.main()
