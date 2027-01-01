#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Every KMDF driver's INF must register the KMDF binding its image requests.

MEASURED, 2026-07-31: AppleBcmWifi sat at CM_PROB_FAILED_ADD (0x1F) with
problem status 0xC00000BB (STATUS_NOT_SUPPORTED) and
ERROR_SERVICE_NEVER_STARTED, i.e. the image never finished loading.  That is
what a failed WDF bind looks like from the outside, and auditing the tree for
it found sixteen drivers -- AppleDart among them -- that call WdfDriverCreate,
link wdfdriverentry.lib and import WDFLDR.SYS, but whose INX has no
``[<Install>.NT.Wdf] / KmdfService`` directive at all.

Without that directive SetupAPI never creates
``HKLM\\SYSTEM\\CurrentControlSet\\Services\\<Service>\\Parameters\\Wdf``, and
WdfLdr has nothing to bind the image against, so the driver cannot load however
correct its code is.  This test makes that class of defect impossible to ship
again, and pins the requested version against the version the build actually
compiles, since a mismatch fails exactly the same way.

Deliberate exemptions are listed in EXEMPT with the reason; adding one requires
saying why the driver is not a KMDF client at load time.
"""

from __future__ import annotations

import re
import unittest
from pathlib import Path


REPO = Path(__file__).resolve().parents[1]
DRIVERS = REPO / "drivers"

#: driver -> why it legitimately has no [.Wdf] section.
EXEMPT = {
    # AppleIsp is an AVStream/KS minidriver: its INF-visible entry point is
    # KsInitializeDriver, and its .inx carries a comment saying the omission is
    # deliberate.  It still calls WdfDriverCreate, so if it is ever deployed
    # this exemption must be re-examined rather than trusted.
    "AppleIsp": "AVStream/KS minidriver; omission documented in its own .inx",
    # AppleDisplayExtIdd is a UMDF 2.33 + IddCx 1.8 indirect display driver:
    # its .inx binds through UmdfService/UmdfLibraryVersion, not the KMDF
    # KmdfService triple this test checks for.
    "AppleDisplayExtIdd": "UMDF/IddCx indirect display; binds via UmdfService",
}

#: Drivers that have the AppleDart defect and are NOT yet fixed.
#:
#: This is a ratchet, not an excuse.  None of these is deployed on the J414s
#: today, so fixing them blind -- without a build whose compiled KMDF version
#: can be read back out of the image, and without a boot to confirm it -- would
#: be guessing.  The list is exact: adding a driver to the broken set fails
#: this test, and so does fixing one without deleting it from here.  Every
#: entry needs the same three lines AppleDart got, with the version taken from
#: that driver's own build script.
KNOWN_UNREGISTERED: set[str] = set()


def _kmdf_drivers() -> list[tuple[str, Path]]:
    """Drivers whose own C code calls WdfDriverCreate."""
    found = []
    for inx in sorted(DRIVERS.glob("*/*.inx")):
        name = inx.parent.name
        if inx.stem != name:
            continue
        if not any("WdfDriverCreate" in source.read_text(
                encoding="utf-8", errors="replace")
                for source in inx.parent.glob("*.c")):
            continue
        found.append((name, inx))
    return found


class KmdfInfBindingTests(unittest.TestCase):
    def test_every_kmdf_driver_declares_a_wdf_section(self) -> None:
        missing = []
        for name, inx in _kmdf_drivers():
            if name in EXEMPT:
                continue
            text = inx.read_text(encoding="utf-8")
            has_section = re.search(r"^\[[^\]]+\.Wdf\]\s*$", text,
                                    re.MULTILINE) is not None
            has_service = re.search(r"^\s*KmdfService\s*=", text,
                                    re.MULTILINE) is not None
            has_version = re.search(r"^\s*KmdfLibraryVersion\s*=", text,
                                    re.MULTILINE) is not None
            if not (has_section and has_service and has_version):
                missing.append(name)
        self.assertEqual(
            set(missing), KNOWN_UNREGISTERED,
            "the set of drivers that call WdfDriverCreate but never register a "
            "KMDF binding changed. A driver added here cannot be loaded by "
            "WdfLdr at all; one removed must also be removed from "
            "KNOWN_UNREGISTERED.")

    def test_kmdf_service_names_match_the_added_service(self) -> None:
        """KmdfService must name the service AddService actually creates.

        A typo here is silent: SetupAPI writes Parameters\\Wdf under a service
        that does not exist and the real one stays unregistered.
        """
        for name, inx in _kmdf_drivers():
            if name in EXEMPT:
                continue
            text = inx.read_text(encoding="utf-8")
            if not re.search(r"^\s*KmdfService\s*=", text, re.MULTILINE):
                continue
            services = {
                match.group(1)
                for match in re.finditer(r"^\s*AddService\s*=\s*([^,\s]+)",
                                         text, re.MULTILINE)
            }
            declared = {
                match.group(1)
                for match in re.finditer(r"^\s*KmdfService\s*=\s*([^,\s]+)",
                                         text, re.MULTILINE)
            }
            self.assertTrue(declared, f"{name} declares no KmdfService")
            self.assertTrue(
                declared <= services,
                f"{name}: KmdfService names {sorted(declared - services)} "
                f"but AddService creates {sorted(services)}")

    def test_kmdf_sections_referenced_by_name_exist(self) -> None:
        for name, inx in _kmdf_drivers():
            if name in EXEMPT:
                continue
            text = inx.read_text(encoding="utf-8")
            for match in re.finditer(
                    r"^\s*KmdfService\s*=\s*[^,]+,\s*(\S+)\s*$", text,
                    re.MULTILINE):
                section = match.group(1)
                self.assertRegex(
                    text, rf"(?m)^\[{re.escape(section)}\]\s*$",
                    f"{name}: KmdfService points at [{section}], which the "
                    f"INX never defines")

    def test_requested_version_matches_what_the_build_compiles(self) -> None:
        """INF KmdfLibraryVersion must equal the build's KMDF_VERSION_*.

        The image's bind info carries the compiled version; the INF registers
        the version SetupAPI records.  WdfLdr compares them, so a mismatch is
        the same STATUS_NOT_SUPPORTED as a missing section.
        """
        checked = 0
        for name, inx in _kmdf_drivers():
            if name in EXEMPT:
                continue
            script = REPO / "tools" / "internal" / "driver" / (
                "build-" + re.sub(r"(?<!^)(?=[A-Z0-9])", "-", name).lower()
                + "-macos.sh")
            if not script.exists():
                script = DRIVERS / name / "build-macos.sh"
            if not script.exists():
                continue
            build = script.read_text(encoding="utf-8")
            major = re.search(r"KMDF_VERSION_MAJOR=(\d+)", build)
            minor = re.search(r"KMDF_VERSION_MINOR=(\d+)", build)
            if not (major and minor) and "kmdf-build-common.sh" in build:
                if not re.search(r"KMDF_MODEL=wdm\b", build):
                    common = (REPO / "tools" / "internal" / "driver" / "kmdf-build-common.sh").read_text(encoding="utf-8")
                    major = re.search(r"KMDF_VERSION_MAJOR=(\d+)", common)
                    minor = re.search(r"KMDF_VERSION_MINOR=(\d+)", common)
            if not (major and minor):
                continue
            compiled = f"{major.group(1)}.{minor.group(1)}"
            declared = {
                match.group(1) for match in re.finditer(
                    r"^\s*KmdfLibraryVersion\s*=\s*(\S+)\s*$", inx.read_text(
                        encoding="utf-8"), re.MULTILINE)
            }
            if not declared:
                continue
            self.assertEqual(
                declared, {compiled},
                f"{name}: INX declares KmdfLibraryVersion {sorted(declared)} "
                f"but {script.name} compiles KMDF {compiled}")
            checked += 1
        self.assertGreater(checked, 0, "no driver build script was checked")

    def test_apple_dart_specifically_binds_kmdf(self) -> None:
        """The regression this file was written for.

        AppleDart.sys imports WdfVersionBind from WDFLDR.SYS and its image
        carries the wide string "KmdfLibrary" with version 1.33; its INX must
        register that binding or ACPI\\NTAS0011 can never start.
        """
        text = (DRIVERS / "AppleDart/AppleDart.inx").read_text(encoding="utf-8")
        self.assertIn("[AppleDart_Install.NT.Wdf]", text)
        self.assertIn("KmdfService = AppleDart, AppleDart_WdfSection", text)
        self.assertIn("[AppleDart_WdfSection]", text)
        self.assertIn("KmdfLibraryVersion = 1.33", text)

    def test_apple_avd_and_ave_bind_kmdf_and_preserve_caller_context(self) -> None:
        """AppleAvd and AppleAve must bind KMDF 1.33 ACPI/ROOT PnP cleanly.

        Both map user-mode DMA views (MmMapLockedPagesSpecifyCache UserMode),
        so they must register EvtIoInCallerContext, use KMDF WDFFILEOBJECT
        contexts instead of touching WDM FileObject->FsContext/FsContext2,
        rely on KMDF D0Entry/D0Exit instead of \\Callback\\PowerState, and
        preserve the LPAC DACL.
        """
        specs = (
            ("AppleAvd", "ACPI\\AURAAVD0", "ROOT\\AURAAVD0",
             "[AppleAvd_Install.NT.Wdf]", "KmdfService = AppleAvd, AppleAvd_Wdf",
             "[AppleAvd_Wdf]"),
            ("AppleAve", "ACPI\\AURAAVE0", "ROOT\\AURAAVE0",
             "[AppleAve_Install.NT.Wdf]", "KmdfService = AppleAve, AppleAve_Wdf",
             "[AppleAve_Wdf]"),
        )
        for name, acpi_hid, root_hid, wdf_sec, kmdf_svc, wdf_ver_sec in specs:
            with self.subTest(driver=name):
                inx_path = DRIVERS / name / f"{name}.inx"
                self.assertTrue(inx_path.is_file(), f"missing {inx_path}")
                inx = inx_path.read_text(encoding="utf-8")
                self.assertIn(acpi_hid, inx)
                self.assertIn(root_hid, inx)
                self.assertIn(wdf_sec, inx)
                self.assertIn(kmdf_svc, inx)
                self.assertIn(wdf_ver_sec, inx)
                self.assertIn("KmdfLibraryVersion = 1.33", inx)

                src = (DRIVERS / name / f"{name}.c").read_text(encoding="utf-8")
                self.assertIn("WdfDriverCreate", src)
                self.assertIn("WdfDeviceInitSetIoInCallerContextCallback", src)
                self.assertIn("WdfFileObjectWdfCanUseFsContext2", src)
                self.assertIn("ExInitializeDriverRuntime(DrvRtPoolNxOptIn)", src)
                self.assertNotIn("->FsContext2", src)
                self.assertNotIn("->FsContext", src)
                self.assertNotIn("PowerCallbackObj", src)
                self.assertNotIn("Callback\\\\PowerState", src)

    def test_apple_codec_drivers_bind_kmdf_and_preserve_caller_context(self) -> None:
        """AppleJpeg, AppleProRes, and AppleScaler must bind KMDF 1.33 PnP cleanly.

        All three probe/copy caller user-mode buffers via CodecFromProgram /
        CodecToProgram, so they must register EvtIoInCallerContext, use KMDF
        WDFFILEOBJECT contexts instead of touching WDM FileObject->FsContext2,
        rely on KMDF D0Entry/D0Exit instead of \\Callback\\PowerState, apply
        the LPAC DACL, and bind ACPI/ROOT HWIDs matching Mu AuraMediaPublisher.
        """
        specs = (
            ("AppleJpeg", "ACPI\\AURAJPG0", "ROOT\\AURAJPG0",
             "[AppleJpeg_Install.NT.Wdf]", "KmdfService = AppleJpeg, AppleJpeg_Wdf",
             "[AppleJpeg_Wdf]"),
            ("AppleProRes", "ACPI\\AURAPRS0", "ROOT\\AURAPRS0",
             "[AppleProRes_Install.NT.Wdf]", "KmdfService = AppleProRes, AppleProRes_Wdf",
             "[AppleProRes_Wdf]"),
            ("AppleScaler", "ACPI\\AURASCL0", "ROOT\\AURASCL0",
             "[AppleScaler_Install.NT.Wdf]", "KmdfService = AppleScaler, AppleScaler_Wdf",
             "[AppleScaler_Wdf]"),
        )
        for name, acpi_hid, root_hid, wdf_sec, kmdf_svc, wdf_ver_sec in specs:
            with self.subTest(driver=name):
                inx_path = DRIVERS / name / f"{name}.inx"
                self.assertTrue(inx_path.is_file(), f"missing {inx_path}")
                inx = inx_path.read_text(encoding="utf-8")
                self.assertIn(acpi_hid, inx)
                self.assertIn(root_hid, inx)
                self.assertIn(wdf_sec, inx)
                self.assertIn(kmdf_svc, inx)
                self.assertIn(wdf_ver_sec, inx)
                self.assertIn("KmdfLibraryVersion = 1.33", inx)
                self.assertIn("PnpLockdown = 1", inx)
                self.assertIn("DefaultDestDir = 13", inx)

                src = (DRIVERS / name / f"{name}.c").read_text(encoding="utf-8")
                self.assertIn("WdfDriverCreate", src)
                self.assertIn("WdfDeviceInitSetIoInCallerContextCallback", src)
                self.assertIn("WdfFileObjectWdfCanUseFsContext2", src)
                self.assertIn("ExInitializeDriverRuntime(DrvRtPoolNxOptIn)", src)
                self.assertIn("CodecApplyLpacDeviceDacl", src)
                self.assertNotIn("->FsContext2", src)
                self.assertNotIn("->FsContext", src)
                self.assertNotIn("Callback\\\\PowerState", src)
                self.assertNotIn("AppleDartCore.h", src)


class WifiCxInfPlumbingTests(unittest.TestCase):
    """A WiFiCx miniport must pull in the inbox virtual WiFi bus.

    MEASURED 2026-07-31: AppleBcmWifi failed in EvtDeviceAdd (no start
    telemetry was ever written, and PrepareHardware publishes on every exit
    path), with the only substantive call there being WifiDeviceInitialize.
    Its INX had no Include/Needs against netvwifibus.inf at all.

    Section names are anchored to the WDK's own OneCoreUAP component manifest
    on this build host, not to documentation:

        netvwifibus.inf,VWiFiBus:15,VWiFiBus.CopyFiles:1,
        VWiFiBus.PnPFilterRegistration:3
    """

    INX = DRIVERS / "AppleBcmWifi/AppleBcmWifi.inx"

    def test_driver_is_still_a_wificx_client(self) -> None:
        source = (DRIVERS / "AppleBcmWifi/AppleBcmWifi.c").read_text(
            encoding="utf-8")
        self.assertIn("WifiDeviceInitConfig", source)
        self.assertIn("WifiDeviceInitialize", source)
        self.assertIn("NetDeviceInitConfig", source)

    def test_every_install_section_pulls_in_the_vwifi_bus(self) -> None:
        text = self.INX.read_text(encoding="utf-8")
        sections = re.split(r"^\[([^\]]+)\]\s*$", text, flags=re.MULTILINE)
        bodies = dict(zip(sections[1::2], sections[2::2]))
        install = [name for name in bodies
                   if re.fullmatch(r"\w+_Install\.NT", name)]
        services = [name for name in bodies
                    if re.fullmatch(r"\w+_Install\.NT\.Services", name)]
        self.assertTrue(install and services)
        for name in install:
            self.assertIn("netvwifibus.inf", bodies[name], name)
            self.assertIn("VWiFiBus.CopyFiles", bodies[name], name)
        for name in services:
            self.assertIn("netvwifibus.inf", bodies[name], name)
            self.assertIn("VWiFiBus.Services", bodies[name], name)

    def test_the_anchor_for_those_section_names_is_recorded(self) -> None:
        """The provenance comment must survive; it is the whole justification."""
        text = self.INX.read_text(encoding="utf-8")
        self.assertIn("OneCoreUAP.ias", text)
        self.assertIn(
            "netvwifibus.inf,VWiFiBus:15,VWiFiBus.CopyFiles:1,"
            "VWiFiBus.PnPFilterRegistration:3", text)

    def test_add_device_records_a_breadcrumb_on_every_failure(self) -> None:
        """A pre-PrepareHardware failure must stop being invisible.

        Start telemetry needs a WDFDEVICE, and the two calls most likely to
        fail run before WdfDeviceCreate, so the breadcrumb has to go through
        WdfDriverOpenParametersRegistryKey instead.
        """
        source = (DRIVERS / "AppleBcmWifi/AppleBcmWifi.c").read_text(
            encoding="utf-8")
        self.assertIn("WdfDriverOpenParametersRegistryKey", source)
        add_device = source[source.index("AppleBcmWifiEvtDeviceAdd(WDFDRIVER"):]
        add_device = add_device[:add_device.index("\n/* ====")]
        for step in ("ADD_STEP_ENTERED",
                     "ADD_STEP_NET_DEVICE_INIT_CONFIG",
                     "ADD_STEP_WIFI_DEVICE_INIT_CONFIG",
                     "ADD_STEP_DEVICE_CREATE",
                     "ADD_STEP_INTERRUPT_CREATE",
                     "ADD_STEP_WIFI_DEVICE_INITIALIZE",
                     "ADD_STEP_COMPLETE"):
            self.assertIn(step, add_device, step)
        # Every early `return status;` in EvtDeviceAdd must be preceded by a
        # breadcrumb, or the invisible-failure hole reopens.
        returns = add_device.count("return status;")
        records = add_device.count("AppleBcmWifiRecordAddDeviceStep(")
        self.assertGreaterEqual(
            records, returns,
            "an EvtDeviceAdd failure path returns without a breadcrumb")


class AppleNvmeBootSafeInfTests(unittest.TestCase):
    """AppleNvme SART AddService directives must set SPSVCINST_NOCLOBBER_STARTTYPE.

    Failure modes guarded:
      FM-NVME-1: Installing a default StartType=3 AppleNvme package over an
                 internal-boot machine (Start=0) overwrites Start=0 with
                 Start=3, bugchecking 0x7B INACCESSIBLE_BOOT_DEVICE on reboot.
      FM-NVME-2: Using 0x00000004 (SPSVCINST_DELETEEVENTLOGENTRY) instead of
                 Windows SDK SetupAPI.h SPSVCINST_NOCLOBBER_STARTTYPE
                 (0x00000010) fails to preserve Start=0. Combined with
                 SPSVCINST_ASSOCSERVICE (0x00000002), flags MUST be 0x00000012.
      FM-NVME-3: Every modern SART service (Sart2, Sart3, Sart4) must set
                 0x00000012 so M1 through M6 internal-boot systems are safe.
      FM-NVME-4: Fresh internal-boot stamping (StartType=0) and default
                 stamping (StartType=3) must still seal cleanly without
                 unresolved $VAR$ tokens.
      FM-NVME-5: DriverVer must advance strictly past 0.27.14.2 so DISM and
                 PnPUtil upgrade installed packages cleanly.
    """

    INX = DRIVERS / "AppleNvme/AppleNvme.inx"
    SPSVCINST_ASSOCSERVICE = 0x00000002
    SPSVCINST_DELETEEVENTLOGENTRY = 0x00000004
    SPSVCINST_NOCLOBBER_STARTTYPE = 0x00000010
    EXPECTED_FLAGS = SPSVCINST_ASSOCSERVICE | SPSVCINST_NOCLOBBER_STARTTYPE  # 0x00000012

    @staticmethod
    def _parse_strings(text: str) -> dict[str, str]:
        match = re.search(r"^\[Strings\]\s*$([\s\S]*?)(?=^\[|\Z)", text, re.MULTILINE)
        if not match:
            return {}
        strings: dict[str, str] = {}
        for raw in match.group(1).splitlines():
            line = raw.split(";", 1)[0].strip()
            if "=" not in line:
                continue
            k, v = line.split("=", 1)
            strings[k.strip().lower()] = v.strip().strip('"')
        return strings

    @staticmethod
    def _resolve_flags(token: str, strings: dict[str, str]) -> int:
        tok = token.strip()
        if tok.startswith("%") and tok.endswith("%"):
            key = tok[1:-1].strip().lower()
            if key not in strings:
                raise AssertionError(f"unresolved [Strings] token in AddService flags: {token!r}")
            tok = strings[key]
        return int(tok, 0)

    def test_fm_nvme_1_2_3_sart_services_use_assocservice_and_noclobber_starttype(self) -> None:
        text = self.INX.read_text(encoding="utf-8")
        strings = self._parse_strings(text)
        for sec_name, svc_name, install_sec in (
            ("AppleNvme_Sart2.NT.Services", "AppleNvmeSart2", "AppleNvme_Sart2_Service"),
            ("AppleNvme_Sart3.NT.Services", "AppleNvmeSart3", "AppleNvme_Sart3_Service"),
            ("AppleNvme_Sart4.NT.Services", "AppleNvmeSart4", "AppleNvme_Sart4_Service"),
        ):
            with self.subTest(section=sec_name):
                sec = re.search(
                    rf"^\[{re.escape(sec_name)}\]\s*$([\s\S]*?)(?=^\[|\Z)",
                    text,
                    re.MULTILINE,
                )
                self.assertIsNotNone(sec, f"missing [{sec_name}]")
                assert sec is not None
                add_match = re.search(
                    rf"^\s*AddService\s*=\s*{re.escape(svc_name)}\s*,\s*([^,\s]+)\s*,\s*{re.escape(install_sec)}\s*$",
                    sec.group(1),
                    re.MULTILINE,
                )
                self.assertIsNotNone(add_match, f"[{sec_name}] missing AddService for {svc_name}")
                assert add_match is not None
                flags = self._resolve_flags(add_match.group(1), strings)
                self.assertEqual(
                    flags,
                    self.EXPECTED_FLAGS,
                    f"{svc_name}: AddService flags must be 0x{self.EXPECTED_FLAGS:08x} "
                    f"(SPSVCINST_ASSOCSERVICE | SPSVCINST_NOCLOBBER_STARTTYPE), got 0x{flags:08x}",
                )
                self.assertEqual(
                    flags & self.SPSVCINST_DELETEEVENTLOGENTRY,
                    0,
                    f"{svc_name}: must not set SPSVCINST_DELETEEVENTLOGENTRY (0x04)",
                )

    def test_fm_nvme_4_5_stamping_preserves_starttype_modes_and_monotonic_driverver(self) -> None:
        text = self.INX.read_text(encoding="utf-8")
        ver_match = re.search(
            r"^\s*DriverVer\s*=\s*\d{2}/\d{2}/\d{4}\s*,\s*(\d+)\.(\d+)\.(\d+)\.(\d+)\s*$",
            text,
            re.MULTILINE,
        )
        self.assertIsNotNone(ver_match, "AppleNvme.inx missing valid DriverVer")
        assert ver_match is not None
        ver_tuple = tuple(int(g) for g in ver_match.groups())
        self.assertGreater(
            ver_tuple,
            (0, 27, 14, 2),
            f"AppleNvme.inx DriverVer {ver_tuple} must advance strictly past (0, 27, 14, 2)",
        )

        # Verify stamping both default (StartType=3) and internal-boot (StartType=0 for SART3)
        # yields zero unresolved variables and preserves StartType placeholders cleanly.
        for label, s2, s3, s4 in (
            ("default", "3", "3", "3"),
            ("internal-boot-sart2", "0", "3", "3"),
            ("internal-boot-sart3", "3", "0", "3"),
            ("internal-boot-sart4", "3", "3", "0"),
        ):
            with self.subTest(mode=label):
                stamped = (
                    text.replace("$ARCH$", "arm64")
                    .replace("$READONLY_PARAMETER$", "")
                    .replace("$DRIVER_PARAMETER_FLAGS$", "0x00000002")
                    .replace("$SART2_START_TYPE$", s2)
                    .replace("$SART3_START_TYPE$", s3)
                    .replace("$SART4_START_TYPE$", s4)
                )
                self.assertIsNone(
                    re.search(r"\$[A-Za-z][A-Za-z0-9_]*\$", stamped),
                    f"{label}: unstamped variable remained in AppleNvme.inf",
                )
                for svc_sec, expected in (
                    ("AppleNvme_Sart2_Service", s2),
                    ("AppleNvme_Sart3_Service", s3),
                    ("AppleNvme_Sart4_Service", s4),
                ):
                    sec = re.search(
                        rf"^\[{svc_sec}\]\s*$([\s\S]*?)(?=^\[|\Z)",
                        stamped,
                        re.MULTILINE,
                    )
                    self.assertIsNotNone(sec)
                    assert sec is not None
                    self.assertRegex(sec.group(1), rf"(?m)^\s*StartType\s*=\s*{expected}\s*$")


if __name__ == "__main__":
    unittest.main()
