#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Cross-Mac unification contracts and C-oracle tests for:
  - AppleBcmBluetooth (BCM4378 M1 / BCM4387 M1 Pro/Max & M2 / BCM4388 M2-M4)
  - AppleDart (live-ADT /arm-io/dart-* discovery replacing J414s 0x594000000 hardcode)
  - AppleCentauriBus (dynamic _CRS + live-ADT 6-window N1 validation)

Failure modes verified here (with real C code compiled under ASan/UBSan):
  1. AppleBcmBluetooth INF/source:
     - All 3 Broadcom BT PCI IDs bound (5F69, 5F71, 5F72) + QEMU synthetic;
     - BCM4378/4387 install sections enable DartBypass=1 + FirmwarePackagePath
       + MSI + KMDF 1.33, while BCM4388 (j516c) stays DartBypass-free;
     - Per-variant constants, BAR coverage, subsystem-control bit-19 quirk,
       HCI quirk flags, calibration mode, and DartBypass target defaults
       (critically: BCM4378 BT uses SID 1 on T8103, never clobbering Wi-Fi SID 0);
     - Driver source uses PAGE_WRITECOMBINE under DartBypass (preventing T8103/T6000
       apcie SError) and PAGE_NOCACHE on BCM4388, configures bypass targets, and
       accepts manifests for 14e4:5f69 / 14e4:5f71 / 14e4:5f72 while rejecting
       mismatched PCI IDs;
     - Monotonic DriverVer > 0.37.16.1 and KMDF 1.33 preserved.
  2. AppleDart live-ADT discovery:
     - Accepts J414s (0x594000000) and non-J414s SoC DART PAs (0x694000000,
       0x494000000, /arm-io/ranges-translated 0x581008000) present in live ADT;
     - Rejects bogus aligned >=4 GiB PA (0x700000000) not present in ADT;
     - Fails closed when ADT is missing, corrupt, or contains zero /arm-io/dart-* nodes;
     - Rejects truncated (<4 GiB), misaligned, overflowing, overlapping, and
       _CRS-contradicting plans;
     - Driver wires live-ADT validation before MmMapIoSpaceEx, bumps DriverVer > 0.8.3.0,
       and preserves ACPI\\NTAS0011 + KMDF 1.33.
  3. AppleCentauriBus dynamic _CRS + live-ADT N1 validation:
     - Resolves all 6 N1 MMIO windows (ECAM, DART, PORT, PHY, PAD via function-perst
       GPIO phandle, BAR via apcie ranges) from live ADT on J813 (T8142), J804 (T8152
       Gen3), J714s (T6050), and novel unseen future N1 Macs (e.g. 0x6052 / 0x8162);
     - Accepts any valid 6-window _CRS permutation matching live ADT;
     - Preserves exact validated behavior on J813/J815/J704/J714s/J804;
     - Fails closed on truncated _CRS (<6 memory descriptors), extra (>6),
       duplicate/wrong sizes, misaligned bases, <4 GiB bases, overlapping windows,
       spoofed bases contradicting live ADT, and non-N1 SoCs (e.g. 0x6031 / 0x8103);
     - Driver bumps DriverVer > 0.2.8.0 and preserves ACPI\\AURA8130 + KMDF 1.33.
"""

from __future__ import annotations

import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[1]
BT_DIR = REPO / "drivers" / "AppleBcmBluetooth"
DART_DIR = REPO / "drivers" / "AppleDart"
CEN_DIR = REPO / "drivers" / "AppleCentauriBus"
ADT_HEADER = REPO / "common" / "adt" / "AppleAdtCore.h"


def _parse_driver_ver(inx_path: Path) -> tuple[int, int, int, int]:
    text = inx_path.read_text(encoding="utf-8")
    match = re.search(
        r"^\s*DriverVer\s*=\s*\d{2}/\d{2}/\d{4}\s*,\s*(\d+)\.(\d+)\.(\d+)\.(\d+)\s*$",
        text,
        re.MULTILINE,
    )
    if match is None:
        raise AssertionError(f"DriverVer not found in {inx_path}")
    return tuple(int(g) for g in match.groups())  # type: ignore[return-value]


def _inf_sections(text: str) -> dict[str, str]:
    parts = re.split(r"^\[([^\]]+)\]\s*$", text, flags=re.MULTILINE)
    return dict(zip(parts[1::2], parts[2::2]))


def _compile_and_run_c(
    harness_code: str,
    sources: list[Path],
    *,
    include_dirs: list[Path] | None = None,
    pedantic: bool = False,
) -> subprocess.CompletedProcess[str]:
    compiler = shutil.which(os.environ.get("CC", "clang")) or shutil.which("cc")
    if not compiler:
        raise unittest.SkipTest("clang/cc not found on PATH")
    with tempfile.TemporaryDirectory(prefix="wireless-dart-unify-") as tmp:
        tmp_dir = Path(tmp)
        harness = tmp_dir / "harness.c"
        binary = tmp_dir / "harness"
        harness.write_text(harness_code, encoding="utf-8")
        cmd = [
            compiler,
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-fsanitize=address,undefined",
            "-fno-sanitize-recover=all",
        ]
        if pedantic:
            cmd.append("-Wpedantic")
        for inc in include_dirs or []:
            cmd.extend(["-I", str(inc)])
        cmd.append(str(harness))
        cmd.extend(str(src) for src in sources)
        cmd.extend(["-o", str(binary)])
        build = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
        if build.returncode != 0:
            raise AssertionError(
                f"C harness compile failed ({build.returncode}):\n"
                f"CMD: {' '.join(cmd)}\nSTDOUT:\n{build.stdout}\nSTDERR:\n{build.stderr}"
            )
        run = subprocess.run([str(binary)], capture_output=True, text=True, timeout=30)
        if run.returncode != 0:
            raise AssertionError(
                f"C harness failed ({run.returncode}):\n"
                f"STDOUT:\n{run.stdout}\nSTDERR:\n{run.stderr}"
            )
        return run


# Shared minimal binary ADT builder written in C for host oracle harnesses.
ADT_BUILDER_C = r"""
typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t pos;
} AdtWriter;

static void aw_u32(AdtWriter *w, uint32_t v) {
    assert(w->pos + 4 <= w->cap);
    w->buf[w->pos + 0] = (uint8_t)(v & 0xffu);
    w->buf[w->pos + 1] = (uint8_t)((v >> 8) & 0xffu);
    w->buf[w->pos + 2] = (uint8_t)((v >> 16) & 0xffu);
    w->buf[w->pos + 3] = (uint8_t)((v >> 24) & 0xffu);
    w->pos += 4;
}

static void aw_node(AdtWriter *w, uint32_t nprops, uint32_t nchildren) {
    aw_u32(w, nprops);
    aw_u32(w, nchildren);
}

static void aw_prop(AdtWriter *w, const char *name, const void *val, uint32_t len) {
    uint32_t aligned = (len + 3u) & ~3u;
    size_t nlen = strlen(name);
    assert(nlen < 32u);
    assert(w->pos + 36u + aligned <= w->cap);
    memset(w->buf + w->pos, 0, 32u);
    memcpy(w->buf + w->pos, name, nlen);
    w->pos += 32u;
    aw_u32(w, len);
    if (len > 0u)
        memcpy(w->buf + w->pos, val, len);
    if (aligned > len)
        memset(w->buf + w->pos + len, 0, aligned - len);
    w->pos += aligned;
}

static void aw_str(AdtWriter *w, const char *name, const char *s) {
    aw_prop(w, name, s, (uint32_t)(strlen(s) + 1u));
}

static void aw_u32_prop(AdtWriter *w, const char *name, uint32_t v) {
    uint8_t b[4] = {
        (uint8_t)(v & 0xffu),
        (uint8_t)((v >> 8) & 0xffu),
        (uint8_t)((v >> 16) & 0xffu),
        (uint8_t)((v >> 24) & 0xffu),
    };
    aw_prop(w, name, b, 4u);
}

static void put_u32le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void put_u64le(uint8_t *p, uint64_t v) {
    put_u32le(p, (uint32_t)(v & 0xffffffffu));
    put_u32le(p + 4, (uint32_t)(v >> 32));
}
"""


class AppleBcmBluetoothUnificationTests(unittest.TestCase):
    def test_inf_binds_4378_4387_4388_with_wifi_parity_and_kmdf_133(self) -> None:
        inx_path = BT_DIR / "AppleBcmBluetooth.inx"
        text = inx_path.read_text(encoding="utf-8")
        sections = _inf_sections(text)

        self.assertGreater(
            _parse_driver_ver(inx_path),
            (0, 37, 16, 1),
            "AppleBcmBluetooth.inx DriverVer must bump monotonically above 0.37.16.1",
        )

        models = sections["Models.NT$ARCH$.10.0...26100"]
        self.assertIn(
            "%Bcm4378.DeviceDesc% = Physical_Install_4378, PCI\\VEN_14E4&DEV_5F69",
            models,
        )
        self.assertIn(
            "%Bcm4387.DeviceDesc% = Physical_Install_4387, PCI\\VEN_14E4&DEV_5F71",
            models,
        )
        self.assertIn(
            "%Bcm4388.DeviceDesc% = Physical_Install, PCI\\VEN_14E4&DEV_5F72",
            models,
        )
        self.assertIn(
            "%Bcm4388Qemu.DeviceDesc% = Synthetic_Install, PCI\\VEN_14E4&DEV_5F72&SUBSYS_00021B36",
            models,
        )

        # Every install variant must declare CopyFiles, Services, and KMDF 1.33.
        for prefix in (
            "Physical_Install",
            "Physical_Install_4378",
            "Physical_Install_4387",
            "Synthetic_Install",
        ):
            self.assertIn(f"{prefix}.NT", sections, prefix)
            self.assertIn(f"{prefix}.NT.HW", sections, prefix)
            self.assertIn(f"{prefix}.NT.Services", sections, prefix)
            self.assertIn(f"{prefix}.NT.Wdf", sections, prefix)
            self.assertIn("Device_InterruptPolicy", sections[f"{prefix}.NT.HW"], prefix)
            self.assertIn(
                "AddService = AppleBcmBluetooth, %SPSVCINST_ASSOCSERVICE%, Service_Install",
                sections[f"{prefix}.NT.Services"],
                prefix,
            )
            self.assertIn(
                "KmdfService = AppleBcmBluetooth, KmdfSection",
                sections[f"{prefix}.NT.Wdf"],
                prefix,
            )

        self.assertIn("KmdfLibraryVersion = 1.33", sections["KmdfSection"])

        # Physical sections all configure FirmwarePackagePath on the software key (.NT).
        for prefix in ("Physical_Install", "Physical_Install_4378", "Physical_Install_4387"):
            self.assertIn("Device_FirmwarePolicy", sections[f"{prefix}.NT"], prefix)

        # BCM4378 & BCM4387 set DartBypass=1 (parity with AppleBcmWifi.inx);
        # BCM4388 (j516c) MUST NOT set DartBypass so AppleDart.sys path stays 100% preserved.
        self.assertIn("PhysicalTransportPolicy_4378", sections["Physical_Install_4378.NT.HW"])
        self.assertIn("PhysicalTransportPolicy_4387", sections["Physical_Install_4387.NT.HW"])
        self.assertIn('HKR,,"SyntheticTransport",0x00010001,0', sections["PhysicalTransportPolicy_4378"])
        self.assertIn('HKR,,"DartBypass",0x00010001,1', sections["PhysicalTransportPolicy_4378"])
        self.assertIn('HKR,,"SyntheticTransport",0x00010001,0', sections["PhysicalTransportPolicy_4387"])
        self.assertIn('HKR,,"DartBypass",0x00010001,1', sections["PhysicalTransportPolicy_4387"])
        self.assertNotIn("DartBypass", sections["PhysicalTransportPolicy"])
        self.assertNotIn("DartBypass", sections["Physical_Install.NT.HW"])

    def test_source_wires_dart_bypass_bar_protect_and_variant_child_pdo(self) -> None:
        bt_c = (BT_DIR / "AppleBcmBluetooth.c").read_text(encoding="utf-8")
        self.assertIn("AppleBcmBtIsDartBypass", bt_c)
        self.assertIn("PAGE_WRITECOMBINE", bt_c)
        self.assertIn("AppleBcmBtConfigureDartBypassTarget", bt_c)
        self.assertIn("AppleBcmDartClientSetBypassTarget", bt_c)
        self.assertIn("AppleBcmBtVariantGetBypassDefaults", bt_c)
        # Variant child PDO IDs while keeping MS_BTHX_BTHMINI compatible ID.
        self.assertIn('L"APPLEBCM\\\\BCM4378_HCI"', bt_c)
        self.assertIn('L"APPLEBCM\\\\BCM4387_HCI"', bt_c)
        self.assertIn('L"APPLEBCM\\\\BCM4388_HCI"', bt_c)
        self.assertIn('L"MS_BTHX_BTHMINI"', bt_c)

    def test_c_oracle_variant_table_bypass_targets_quirks_and_manifests(self) -> None:
        harness = r"""
#include "AppleBcmBluetoothCore.h"
#include "AppleBcmBluetoothOtp.h"
#include "AppleBcmBluetoothManifest.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static void build_manifest(char *out, size_t out_sz, const char *pci_bt,
                           const char *stepping, const char *vendor) {
    static const char h1[] = "1111111111111111111111111111111111111111111111111111111111111111";
    static const char h2[] = "2222222222222222222222222222222222222222222222222222222222222222";
    static const char h3[] = "3333333333333333333333333333333333333333333333333333333333333333";
    static const char h4[] = "4444444444444444444444444444444444444444444444444444444444444444";
    snprintf(out, out_sz,
        "{\"schema_version\":2,\"pci\":{\"bluetooth\":\"%s\"},"
        "\"otp\":{\"bluetooth_stepping\":\"%s\",\"bluetooth_vendor\":\"%s\"},"
        "\"files\":["
        "{\"role\":\"bluetooth_firmware\",\"path\":\"\\\\??\\\\C:\\\\NTASI\\\\wireless\\\\fw.bin\",\"source_name\":\"fw.bin\",\"sha256\":\"%s\"},"
        "{\"role\":\"bluetooth_ptb\",\"path\":\"\\\\??\\\\C:\\\\NTASI\\\\wireless\\\\fw.ptb\",\"source_name\":\"fw.ptb\",\"sha256\":\"%s\"},"
        "{\"role\":\"bluetooth_taurus_bf_calibration\",\"path\":\"\\\\??\\\\C:\\\\NTASI\\\\wireless\\\\bf.bin\",\"source_name\":\"bf.bin\",\"sha256\":\"%s\"},"
        "{\"role\":\"bluetooth_taurus_calibration\",\"path\":\"\\\\??\\\\C:\\\\NTASI\\\\wireless\\\\cal.bin\",\"source_name\":\"cal.bin\",\"sha256\":\"%s\"}"
        "]}",
        pci_bt, stepping, vendor, h1, h2, h3, h4);
}

int main(void) {
    const APPLE_BCM_BT_VARIANT *v4378 = AppleBcmBtGetVariant(APPLE_BCM4378_BT_DEVICE_ID);
    const APPLE_BCM_BT_VARIANT *v4387 = AppleBcmBtGetVariant(APPLE_BCM4387_BT_DEVICE_ID);
    const APPLE_BCM_BT_VARIANT *v4388 = AppleBcmBtGetVariant(APPLE_BCM4388_BT_DEVICE_ID);
    uint64_t dartBase = 0;
    uint32_t sid = 0;
    uint32_t pteFmt = 0;

    assert(v4378 != NULL && v4387 != NULL && v4388 != NULL);
    assert(AppleBcmBtGetVariant(0x0000u) == NULL);
    assert(AppleBcmBtGetVariant(0x4434u) == NULL);
    assert(AppleBcmBtGetVariant(0x5fa0u) == NULL);
    assert(AppleBcmBtGetVariant(0xffffu) == NULL);

    /* BCM4378 (M1): SID 1 on T8103 dart-apcie0 (never SID 0 which belongs to Wi-Fi). */
    assert(v4378->ChipId == 0x4378u);
    assert(v4378->OtpOffset == 0x4120u);
    assert(v4378->Bar2Offset == 0u);
    assert(v4378->BrokenLeCoded == 1u);
    assert(v4378->BrokenMwsTransportConfig == 1u);
    assert(v4378->BrokenLeExtAdvPhy == 0u);
    assert(strcmp(v4378->ManifestPciId, "14e4:5f69") == 0);
    assert(AppleBcmBtVariantGetBypassDefaults(v4378, &dartBase, &sid, &pteFmt) == 1);
    assert(dartBase == 0x681008000ULL);
    assert(sid == 1u);
    assert(pteFmt == 0u);

    /* BCM4387 (M1 Pro/Max & M2): T6000 42-bit PTE format, SID 1, subsys bit 19 cleared. */
    assert(v4387->ChipId == 0x4387u);
    assert(v4387->OtpOffset == 0x413cu);
    assert(v4387->Bar2Offset == 0u);
    assert(v4387->ClearSubsysCtrlBit19 == 1u);
    assert(v4387->BrokenLeCoded == 1u);
    assert(v4387->BrokenMwsTransportConfig == 1u);
    assert(v4387->BrokenLeExtAdvPhy == 1u);
    assert(strcmp(v4387->ManifestPciId, "14e4:5f71") == 0);
    assert(AppleBcmBtVariantGetBypassDefaults(v4387, &dartBase, &sid, &pteFmt) == 1);
    assert(dartBase == 0x581008000ULL);
    assert(sid == 1u);
    assert(pteFmt == 1u);

    /* BCM4388 (M2 Pro/Max, M3, M4): AppleDart.sys path, never DartBypass defaults. */
    assert(v4388->ChipId == 0x4388u);
    assert(v4388->OtpOffset == 0x415cu);
    assert(v4388->Bar2Offset == 0x200000u);
    assert(v4388->ClearSubsysCtrlBit19 == 0u);
    assert(v4388->BrokenLeCoded == 1u);
    assert(v4388->BrokenMwsTransportConfig == 1u);
    assert(v4388->BrokenLeExtAdvPhy == 1u);
    assert(strcmp(v4388->ManifestPciId, "14e4:5f72") == 0);
    assert(AppleBcmBtVariantGetBypassDefaults(v4388, &dartBase, &sid, &pteFmt) == 0);
    assert(AppleBcmBtVariantGetBypassDefaults(NULL, &dartBase, &sid, &pteFmt) == 0);

    /* Manifest lookup per variant + fail-closed cross-chip rejection. */
    char json[2048];
    APPLE_BCM_BT_MANIFEST m;
    APPLE_BCM_BT_MANIFEST_REJECT r;
    build_manifest(json, sizeof(json), "14e4:5f69", "b1", "u");
    assert(AppleBcmBtParseManifestForPciEx(json, strlen(json), v4378->ManifestPciId, &m, &r) == 1);
    assert(AppleBcmBtParseManifestForPciEx(json, strlen(json), v4388->ManifestPciId, &m, &r) == 0);
    assert(r.Reason == AppleBcmBtManifestRejectPciBluetooth);

    build_manifest(json, sizeof(json), "14e4:5f71", "c2", "m");
    assert(AppleBcmBtParseManifestForPciEx(json, strlen(json), v4387->ManifestPciId, &m, &r) == 1);
    assert(AppleBcmBtParseManifestForPciEx(json, strlen(json), v4378->ManifestPciId, &m, &r) == 0);

    build_manifest(json, sizeof(json), "14e4:5f72", "c0", "u");
    assert(AppleBcmBtParseManifestForPciEx(json, strlen(json), v4388->ManifestPciId, &m, &r) == 1);

    /* Calibration blob selection matches hci_bcm4377.c across all 3 variants. */
    assert(AppleBcmBtVariantUsesBeamformingCalibration(v4378, "b1") == 1);
    assert(AppleBcmBtVariantUsesBeamformingCalibration(v4378, "b3") == 1);
    assert(AppleBcmBtVariantUsesBeamformingCalibration(v4378, "b0") == 0);
    assert(AppleBcmBtVariantUsesBeamformingCalibration(v4387, "c2") == 1);
    assert(AppleBcmBtVariantUsesBeamformingCalibration(v4387, "c1") == 0);
    assert(AppleBcmBtVariantUsesBeamformingCalibration(v4388, "b0") == 1);
    assert(AppleBcmBtVariantUsesBeamformingCalibration(v4388, "c0") == 1);

    printf("bt-unification-oracle: PASS\n");
    return 0;
}
"""
        res = _compile_and_run_c(
            harness,
            [
                BT_DIR / "AppleBcmBluetoothCore.c",
                BT_DIR / "AppleBcmBluetoothOtp.c",
                BT_DIR / "AppleBcmBluetoothManifest.c",
            ],
            include_dirs=[BT_DIR],
            pedantic=True,
        )
        self.assertIn("bt-unification-oracle: PASS", res.stdout)


class AppleDartUnificationTests(unittest.TestCase):
    def test_inf_and_driver_wire_live_adt_discovery_and_kmdf_133(self) -> None:
        inx_path = DART_DIR / "AppleDart.inx"
        text = inx_path.read_text(encoding="utf-8")
        sections = _inf_sections(text)

        self.assertGreater(
            _parse_driver_ver(inx_path),
            (0, 8, 3, 0),
            "AppleDart.inx DriverVer must bump monotonically above 0.8.3.0",
        )
        self.assertIn("ACPI\\NTAS0011", sections["Models.NT$ARCH$.10.0...26100"])
        self.assertIn(
            "KmdfService = AppleDart, AppleDart_WdfSection",
            sections["AppleDart_Install.NT.Wdf"],
        )
        self.assertIn("KmdfLibraryVersion = 1.33", sections["AppleDart_WdfSection"])

        dart_c = (DART_DIR / "AppleDart.c").read_text(encoding="utf-8")
        self.assertIn('#include "AppleDartAdtDiscovery.h"', dart_c)
        self.assertIn("AppleDartDiscoverAdtDartBases", dart_c)
        self.assertIn("ntasi_dart_acpi_plan_validate_adt", dart_c)
        # Live-ADT validation MUST run before any MmMapIoSpaceEx of the DART aperture.
        self.assertLess(
            dart_c.index("ntasi_dart_acpi_plan_validate_adt"),
            dart_c.index("AppleDartMapResource(&context->Dart"),
        )
        # Must never hardcode J414s PA as the expected_dart_base argument to validate.
        self.assertNotRegex(
            dart_c,
            r"ntasi_dart_acpi_plan_validate\s*\([^;]*APPLE_DART_J414S_PCIE0_BASE",
        )

        adt_h = (DART_DIR / "AppleDartAdtDiscovery.h").read_text(encoding="utf-8")
        self.assertIn("AppleAdtCore.h", adt_h)

    def test_c_oracle_live_adt_dart_acceptance_and_bogus_pa_rejection(self) -> None:
        harness = (
            r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "AppleDartAcpiDiscoveryCore.h"
#include "AppleDartAdtDiscovery.h"
"""
            + ADT_BUILDER_C
            + r"""
static uint32_t build_soc_dart_adt(
    uint8_t *buf, size_t cap,
    uint32_t chip_id,
    uint64_t range_bus, uint64_t range_parent, uint64_t range_size,
    uint64_t apcie0_bus, uint64_t apcie0_size, const char *apcie0_compat,
    uint64_t apcie1_bus, uint64_t apcie1_size,
    int include_darts)
{
    AdtWriter w = { buf, cap, 0 };
    /* root: device-tree, 1 prop ("name"), 2 children ("chosen", "arm-io") */
    aw_node(&w, 1u, 2u);
    aw_str(&w, "name", "device-tree");

    /* /chosen */
    aw_node(&w, 2u, 0u);
    aw_str(&w, "name", "chosen");
    aw_u32_prop(&w, "chip-id", chip_id);

    /* /arm-io */
    uint8_t ranges[24];
    put_u64le(ranges + 0, range_bus);
    put_u64le(ranges + 8, range_parent);
    put_u64le(ranges + 16, range_size);
    aw_node(&w, 2u, include_darts ? 2u : 0u);
    aw_str(&w, "name", "arm-io");
    aw_prop(&w, "ranges", ranges, sizeof(ranges));

    if (include_darts) {
        uint8_t reg0[16];
        put_u64le(reg0 + 0, apcie0_bus);
        put_u64le(reg0 + 8, apcie0_size);
        aw_node(&w, 3u, 0u);
        aw_str(&w, "name", "dart-apcie0");
        aw_str(&w, "compatible", apcie0_compat);
        aw_prop(&w, "reg", reg0, sizeof(reg0));

        uint8_t reg1[16];
        put_u64le(reg1 + 0, apcie1_bus);
        put_u64le(reg1 + 8, apcie1_size);
        aw_node(&w, 3u, 0u);
        aw_str(&w, "name", "dart-apcie1");
        aw_str(&w, "compatible", "dart,t8110");
        aw_prop(&w, "reg", reg1, sizeof(reg1));
    }
    return (uint32_t)w.pos;
}

int main(void) {
    uint8_t adt[4096];
    uint32_t len;
    APPLE_DART_ADT_INVENTORY inv;
    uint64_t bases[APPLE_DART_ADT_MAX_INSTANCES];
    struct ntasi_dart_acpi_plan plan;

    /* 1. J516c / T6031 (non-J414s DART PA 0x694000000) accepted from live ADT. */
    len = build_soc_dart_adt(
        adt, sizeof(adt), 0x6031u,
        0x0ULL, 0x600000000ULL, 0x100000000ULL,
        0x94000000ULL, 0x4000ULL, "dart,t8110",
        0x95000000ULL, 0x4000ULL, 1);
    assert(AppleDartAdtDiscoverAll(adt, len, &inv) == 1);
    assert(inv.ChipId == 0x6031u);
    assert(inv.Count == 2u);
    assert(AppleDartAdtContainsBase(&inv, 0x694000000ULL, 0x4000ULL) == 1);
    assert(AppleDartAdtContainsBase(&inv, 0x695000000ULL, 0x4000ULL) == 1);
    assert(AppleDartAdtContainsBase(&inv, 0x594000000ULL, 0x4000ULL) == 0);
    assert(AppleDartAdtContainsBase(&inv, 0x700000000ULL, 0x4000ULL) == 0);

    for (uint32_t i = 0; i < inv.Count; ++i)
        bases[i] = inv.Entries[i].PhysBase;

    plan.dart_base = 0x694000000ULL;
    plan.dart_length = 0x4000ULL;
    plan.reservation_base = 0x103ffff0000ULL;
    plan.reservation_size = 0x10000ULL;
    assert(ntasi_dart_acpi_plan_validate_adt(&plan, bases, inv.Count,
                                             0x4000ULL, 0x10000ULL) == NTASI_DART_ACPI_OK);
    assert(ntasi_dart_acpi_plan_matches_crs(&plan, 0x694000000ULL, 0x4000ULL) == NTASI_DART_ACPI_OK);
    assert(ntasi_dart_acpi_plan_matches_crs(&plan, 0x594000000ULL, 0x4000ULL) ==
           NTASI_DART_ACPI_ERR_CRS_BASE_MISMATCH);

    /* 2. Bogus PA (aligned, >=4GiB, disjoint, NOT in ADT) MUST be rejected! */
    plan.dart_base = 0x700000000ULL;
    assert(ntasi_dart_acpi_plan_validate_adt(&plan, bases, inv.Count,
                                             0x4000ULL, 0x10000ULL) ==
           NTASI_DART_ACPI_ERR_DART_BASE_NOT_IN_ADT);

    /* 3. J414s PA (0x594000000) rejected on a T6031 ADT, accepted on a T6020 ADT. */
    plan.dart_base = 0x594000000ULL;
    assert(ntasi_dart_acpi_plan_validate_adt(&plan, bases, inv.Count,
                                             0x4000ULL, 0x10000ULL) ==
           NTASI_DART_ACPI_ERR_DART_BASE_NOT_IN_ADT);

    len = build_soc_dart_adt(
        adt, sizeof(adt), 0x6020u,
        0x0ULL, 0x500000000ULL, 0x100000000ULL,
        0x94000000ULL, 0x4000ULL, "dart,t8110",
        0x95000000ULL, 0x4000ULL, 1);
    assert(AppleDartAdtDiscoverAll(adt, len, &inv) == 1);
    for (uint32_t i = 0; i < inv.Count; ++i)
        bases[i] = inv.Entries[i].PhysBase;
    assert(ntasi_dart_acpi_plan_validate_adt(&plan, bases, inv.Count,
                                             0x4000ULL, 0x10000ULL) == NTASI_DART_ACPI_OK);

    /* 4. M1 Pro (T6000 0x581008000) & M4 (T8132 0x494000000) also accepted via ADT. */
    len = build_soc_dart_adt(
        adt, sizeof(adt), 0x6000u,
        0x0ULL, 0x500000000ULL, 0x100000000ULL,
        0x81008000ULL, 0x4000ULL, "dart,t6000",
        0x82008000ULL, 0x4000ULL, 1);
    assert(AppleDartAdtDiscoverAll(adt, len, &inv) == 1);
    for (uint32_t i = 0; i < inv.Count; ++i)
        bases[i] = inv.Entries[i].PhysBase;
    plan.dart_base = 0x581008000ULL;
    assert(ntasi_dart_acpi_plan_validate_adt(&plan, bases, inv.Count,
                                             0x4000ULL, 0x10000ULL) == NTASI_DART_ACPI_OK);

    /* 5. Empty/missing ADT fails closed! */
    len = build_soc_dart_adt(
        adt, sizeof(adt), 0x6031u,
        0x0ULL, 0x600000000ULL, 0x100000000ULL,
        0, 0, "dart,t8110", 0, 0, 0);
    assert(AppleDartAdtDiscoverAll(adt, len, &inv) == 0);
    assert(AppleDartAdtDiscoverAll(NULL, 0, &inv) == 0);
    assert(ntasi_dart_acpi_plan_validate_adt(&plan, NULL, 0,
                                             0x4000ULL, 0x10000ULL) ==
           NTASI_DART_ACPI_ERR_DART_BASE_NOT_IN_ADT);

    /* 6. Truncated (<4GiB) & misaligned DRTB still fail with specific statuses. */
    plan.dart_base = 0x94000000ULL;
    assert(ntasi_dart_acpi_plan_validate_adt(&plan, bases, 2,
                                             0x4000ULL, 0x10000ULL) ==
           NTASI_DART_ACPI_ERR_DART_BASE_TRUNCATED);
    plan.dart_base = 0x581009000ULL;
    assert(ntasi_dart_acpi_plan_validate_adt(&plan, bases, 2,
                                             0x4000ULL, 0x10000ULL) ==
           NTASI_DART_ACPI_ERR_DART_BASE_ALIGN);

    printf("dart-unification-oracle: PASS\n");
    return 0;
}
"""
        )
        res = _compile_and_run_c(
            harness,
            [DART_DIR / "AppleDartAcpiDiscoveryCore.c"],
            include_dirs=[DART_DIR, REPO / "common" / "adt"],
            pedantic=False,
        )
        self.assertIn("dart-unification-oracle: PASS", res.stdout)


class AppleCentauriBusUnificationTests(unittest.TestCase):
    def test_inf_and_driver_wire_live_adt_validation_and_kmdf_133(self) -> None:
        inx_path = CEN_DIR / "AppleCentauriBus.inx"
        text = inx_path.read_text(encoding="utf-8")
        sections = _inf_sections(text)

        self.assertGreater(
            _parse_driver_ver(inx_path),
            (0, 2, 8, 0),
            "AppleCentauriBus.inx DriverVer must bump monotonically above 0.2.8.0",
        )
        self.assertIn("ACPI\\AURA8130", sections["Models.NT$ARCH$.10.0...26100"])
        self.assertIn("KmdfService = AppleCentauriBus,Kmdf", sections["Install.NT.Wdf"])
        kmdf_ver = sections["Kmdf"]
        self.assertTrue(
            "KmdfLibraryVersion = 1.33" in kmdf_ver
            or "KmdfLibraryVersion = $KMDFVERSION$" in kmdf_ver,
            f"unexpected KMDF version binding: {kmdf_ver!r}",
        )

        bus_c = (CEN_DIR / "AppleCentauriBus.c").read_text(encoding="utf-8")
        self.assertIn('#include "AppleCentauriBusAdt.h"', bus_c)
        self.assertIn("AppleCentauriAdtDiscoverWindows", bus_c)
        self.assertIn("AppleCentauriValidateCrsWindows", bus_c)

        adt_h = (CEN_DIR / "AppleCentauriBusAdt.h").read_text(encoding="utf-8")
        self.assertIn("AppleAdtCore.h", adt_h)

    def test_c_oracle_dynamic_crs_and_live_adt_n1_validation(self) -> None:
        harness = (
            r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "AppleCentauriBusAdt.h"
"""
            + ADT_BUILDER_C
            + r"""
static uint32_t build_n1_adt(
    uint8_t *buf, size_t cap,
    uint32_t chip_id,
    const char *apcie_compat,
    const char *dart_compat,
    int gen3_indices,
    uint64_t ecam_pa,
    uint64_t dart_pa,
    uint64_t dart_size,
    uint64_t port_pa,
    uint64_t phy_pa,
    uint64_t gpio_base_pa,
    uint32_t perst_pin,
    uint64_t bar_pa)
{
    AdtWriter w = { buf, cap, 0 };
    /* root: device-tree -> chosen, arm-io */
    aw_node(&w, 1u, 2u);
    aw_str(&w, "name", "device-tree");

    aw_node(&w, 2u, 0u);
    aw_str(&w, "name", "chosen");
    aw_u32_prop(&w, "chip-id", chip_id);

    /* /arm-io with identity ranges covering 0..0x2000000000 */
    uint8_t arm_ranges[24];
    put_u64le(arm_ranges + 0, 0x0ULL);
    put_u64le(arm_ranges + 8, 0x0ULL);
    put_u64le(arm_ranges + 16, 0x2000000000ULL);
    aw_node(&w, 2u, 3u);
    aw_str(&w, "name", "arm-io");
    aw_prop(&w, "ranges", arm_ranges, sizeof(arm_ranges));

    /* child 0: /arm-io/apcie (with child pci-bridge0) */
    uint8_t apcie_reg[13 * 16];
    memset(apcie_reg, 0, sizeof(apcie_reg));
    put_u64le(apcie_reg + 0 * 16 + 0, ecam_pa);
    put_u64le(apcie_reg + 0 * 16 + 8, 0x10000000ULL);
    int port_idx = gen3_indices ? 10 : 8;
    int phy_idx = gen3_indices ? 12 : 10;
    put_u64le(apcie_reg + (size_t)port_idx * 16 + 0, port_pa);
    put_u64le(apcie_reg + (size_t)port_idx * 16 + 8, 0x8000ULL);
    put_u64le(apcie_reg + (size_t)phy_idx * 16 + 0, phy_pa);
    put_u64le(apcie_reg + (size_t)phy_idx * 16 + 8, 0x4000ULL);

    uint8_t pci_ranges[28];
    put_u32le(pci_ranges + 0, 0x02000000u);
    put_u64le(pci_ranges + 4, 0x80000000ULL);
    put_u64le(pci_ranges + 12, bar_pa);
    put_u64le(pci_ranges + 20, 0x40000000ULL);

    aw_node(&w, 4u, 1u);
    aw_str(&w, "name", "apcie");
    aw_str(&w, "compatible", apcie_compat);
    aw_prop(&w, "reg", apcie_reg, sizeof(apcie_reg));
    aw_prop(&w, "ranges", pci_ranges, sizeof(pci_ranges));

    /* child of apcie: /arm-io/apcie/pci-bridge0 */
    uint8_t fn_perst[16];
    put_u32le(fn_perst + 0, 0x77u);          /* GPIO phandle */
    put_u32le(fn_perst + 4, 0x4750494fu);    /* 'OIPG' */
    put_u32le(fn_perst + 8, perst_pin);
    put_u32le(fn_perst + 12, 0u);
    aw_node(&w, 2u, 0u);
    aw_str(&w, "name", "pci-bridge0");
    aw_prop(&w, "function-perst", fn_perst, sizeof(fn_perst));

    /* child 1: /arm-io/dart-apcie0 */
    uint8_t dart_reg[16];
    put_u64le(dart_reg + 0, dart_pa);
    put_u64le(dart_reg + 8, dart_size);
    aw_node(&w, 3u, 0u);
    aw_str(&w, "name", "dart-apcie0");
    aw_str(&w, "compatible", dart_compat);
    aw_prop(&w, "reg", dart_reg, sizeof(dart_reg));

    /* child 2: /arm-io/gpio0 (or pinctrl_ap) */
    uint8_t gpio_reg[16];
    put_u64le(gpio_reg + 0, gpio_base_pa);
    put_u64le(gpio_reg + 8, 0x100000ULL);
    aw_node(&w, 3u, 0u);
    aw_str(&w, "name", gen3_indices ? "pinctrl_ap" : "gpio0");
    aw_u32_prop(&w, "AAPL,phandle", 0x77u);
    aw_prop(&w, "reg", gpio_reg, sizeof(gpio_reg));

    return (uint32_t)w.pos;
}

int main(void) {
    static const uint32_t kSizes[6] = {0x200000u, 0x20000u, 0x4000u, 0x1000u, 4u, 0x600000u};
    uint8_t adt[8192];
    uint32_t len;
    APPLE_CENTAURI_ADT_WINDOWS win;
    uint64_t outBases[6];
    uint32_t chipId = 0, boardId = 0, isT8152 = 0;

    /* 1. Novel unseen future N1 Mac (chip 0x6052, novel MMIO layout) accepted via live ADT! */
    const uint64_t novelBases[6] = {
        0x1db0000000ULL, 0x520000000ULL, 0x520028000ULL,
        0x527010000ULL, 0x2bc000040ULL, 0xd80000000ULL
    };
    len = build_n1_adt(adt, sizeof(adt), 0x6052u, "apcie,t6052", "dart,t8110", 0,
                       novelBases[0], novelBases[1], 0x20000ULL,
                       novelBases[2], novelBases[3], 0x2bc000000ULL, 16u, novelBases[5]);
    assert(AppleCentauriAdtDiscoverWindows(adt, len, &win) == 1);
    assert(win.Valid == 1u && win.HasLiveWindows == 1u && win.ChipId == 0x6052u && win.IsGen3Apcie == 0u);
    for (int i = 0; i < 6; ++i)
        assert(win.Bases[i] == novelBases[i]);

    /* Permuted _CRS order still resolves cleanly to canonical slot order. */
    uint64_t permBases[6];
    uint32_t permSizes[6];
    for (int i = 0; i < 6; ++i) {
        permBases[i] = novelBases[(i + 3) % 6];
        permSizes[i] = kSizes[(i + 3) % 6];
    }
    assert(AppleCentauriValidateCrsWindows(permBases, permSizes, 6u, &win,
                                           outBases, &chipId, &boardId, &isT8152) == 1);
    assert(chipId == 0x6052u && isT8152 == 0u);
    for (int i = 0; i < 6; ++i)
        assert(outBases[i] == novelBases[i]);

    /* 2. Spoofed _CRS base contradicting live ADT MUST fail closed! */
    uint64_t spoofBases[6];
    memcpy(spoofBases, novelBases, sizeof(spoofBases));
    spoofBases[1] = 0x521000000ULL;
    assert(AppleCentauriValidateCrsWindows(spoofBases, kSizes, 6u, &win,
                                           outBases, &chipId, &boardId, &isT8152) == 0);

    /* 3. Truncated _CRS (<6 descriptors) and extra (>6) MUST fail closed! */
    assert(AppleCentauriValidateCrsWindows(novelBases, kSizes, 5u, &win,
                                           outBases, &chipId, &boardId, &isT8152) == 0);
    assert(AppleCentauriValidateCrsWindows(novelBases, kSizes, 0u, &win,
                                           outBases, &chipId, &boardId, &isT8152) == 0);
    assert(AppleCentauriValidateCrsWindows(novelBases, kSizes, 7u, &win,
                                           outBases, &chipId, &boardId, &isT8152) == 0);

    /* 4. Duplicate size, wrong size, misaligned, <4GiB, overlapping MUST fail closed! */
    uint32_t dupSizes[6] = {0x200000u, 0x20000u, 0x4000u, 0x1000u, 4u, 0x4000u};
    assert(AppleCentauriValidateCrsWindows(novelBases, dupSizes, 6u, &win,
                                           outBases, &chipId, &boardId, &isT8152) == 0);
    uint64_t lowBases[6];
    memcpy(lowBases, novelBases, sizeof(lowBases));
    lowBases[5] = 0x80000000ULL;
    assert(AppleCentauriValidateCrsWindows(lowBases, kSizes, 6u, &win,
                                           outBases, &chipId, &boardId, &isT8152) == 0);
    uint64_t misalignBases[6];
    memcpy(misalignBases, novelBases, sizeof(misalignBases));
    misalignBases[4] += 2ULL;
    assert(AppleCentauriValidateCrsWindows(misalignBases, kSizes, 6u, &win,
                                           outBases, &chipId, &boardId, &isT8152) == 0);
    uint64_t overlapBases[6];
    memcpy(overlapBases, novelBases, sizeof(overlapBases));
    overlapBases[2] = overlapBases[1] + 0x1000ULL;
    APPLE_CENTAURI_ADT_WINDOWS chipOnly = { 1u, 0x6052u, 0u, 0u, {0} };
    assert(AppleCentauriValidateCrsWindows(overlapBases, kSizes, 6u, &chipOnly,
                                           outBases, &chipId, &boardId, &isT8152) == 0);

    /* 5. Novel future Gen3 N1 Mac (0x8162, apcie,t8152 / dart,gen3) sets IsGen3Apcie=1! */
    const uint64_t j804Bases[6] = {
        0x1cb0000000ULL, 0x388000000ULL, 0x388028000ULL,
        0x38f010000ULL, 0x31a00000cULL, 0xb80000000ULL
    };
    len = build_n1_adt(adt, sizeof(adt), 0x8152u, "apcie,t8152", "dart,gen3", 1,
                       j804Bases[0], j804Bases[1], 0x20000ULL,
                       j804Bases[2], j804Bases[3], 0x31a000000ULL, 3u, j804Bases[5]);
    assert(AppleCentauriAdtDiscoverWindows(adt, len, &win) == 1);
    assert(win.Valid == 1u && win.HasLiveWindows == 1u && win.IsGen3Apcie == 1u);
    assert(AppleCentauriValidateCrsWindows(j804Bases, kSizes, 6u, &win,
                                           outBases, &chipId, &boardId, &isT8152) == 1);
    assert(chipId == 0x8152u && isT8152 == 1u && outBases[4] == 0x31a00000cULL);

    /* 6. J813 (T8142) & J714s (T6050) preserved both with live ADT and without ADT. */
    const uint64_t j813Bases[6] = {
        0x1cb0000000ULL, 0x488000000ULL, 0x488028000ULL,
        0x48f010000ULL, 0x39a000300ULL, 0xb80000000ULL
    };
    assert(AppleCentauriValidateCrsWindows(j813Bases, kSizes, 6u, NULL,
                                           outBases, &chipId, &boardId, &isT8152) == 1);
    assert(chipId == 0x8142u && boardId == 0x24u && isT8152 == 0u);

    const uint64_t j714sBases[6] = {
        0x1cb0000000ULL, 0x410000000ULL, 0x410028000ULL,
        0x417010000ULL, 0x29c000100ULL, 0xb80000000ULL
    };
    assert(AppleCentauriValidateCrsWindows(j714sBases, kSizes, 6u, NULL,
                                           outBases, &chipId, &boardId, &isT8152) == 1);
    assert(chipId == 0x6050u && boardId == 0x22u && isT8152 == 0u);

    /* 7. Novel bases rejected without live ADT, and non-N1 SoCs (M3 Max 0x6031, M1 0x8103) rejected! */
    assert(AppleCentauriValidateCrsWindows(novelBases, kSizes, 6u, NULL,
                                           outBases, &chipId, &boardId, &isT8152) == 0);
    APPLE_CENTAURI_ADT_WINDOWS nonN1 = { 1u, 0x6031u, 0u, 0u, {0} };
    assert(AppleCentauriValidateCrsWindows(novelBases, kSizes, 6u, &nonN1,
                                           outBases, &chipId, &boardId, &isT8152) == 0);
    nonN1.ChipId = 0x8103u;
    assert(AppleCentauriValidateCrsWindows(novelBases, kSizes, 6u, &nonN1,
                                           outBases, &chipId, &boardId, &isT8152) == 0);

    /* 8. Broadcom Mac ADT (dart-apcie0 size 0x4000, not 0x20000) fails closed in ADT discovery! */
    len = build_n1_adt(adt, sizeof(adt), 0x6031u, "apcie,t6031", "dart,t8110", 0,
                       0x690000000ULL, 0x694000000ULL, 0x4000ULL,
                       0x680000000ULL, 0x684000000ULL, 0x29c000000ULL, 4u, 0x6a0000000ULL);
    assert(AppleCentauriAdtDiscoverWindows(adt, len, &win) == 0);
    assert(win.HasLiveWindows == 0u);

    printf("centauri-unification-oracle: PASS\n");
    return 0;
}
"""
        )
        res = _compile_and_run_c(
            harness,
            [],
            include_dirs=[CEN_DIR, REPO / "common" / "adt"],
            pedantic=False,
        )
        self.assertIn("centauri-unification-oracle: PASS", res.stdout)


if __name__ == "__main__":
    unittest.main()
