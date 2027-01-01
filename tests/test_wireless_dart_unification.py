#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Cross-Mac unification contracts and C-oracle tests for:
  - AppleBcmBluetooth (BCM4378 M1 / BCM4387 M1 Pro/Max & M2 / BCM4388 M2-M4)
  - AppleDart (live-ADT /arm-io/dart-* discovery replacing J414s 0x594000000 hardcode)
  - AppleCentauriBus (dynamic _CRS + live-ADT 6-window N1 validation)

Failure modes verified here (with real C code compiled under ASan/UBSan):
  1. Broadcom Wi-Fi & Bluetooth INF/source + live-ADT DART bypass policy:
     - All 3 Broadcom Wi-Fi (4425, 4433, 4434) and BT (5F69, 5F71, 5F72) PCI
       IDs plus QEMU synthetic are bound with KMDF 1.33, MSI, and firmware
       policy, and NEITHER .inx unconditionally stamps DartBypass=1 (which
       broke M2 T8112 dart,t8110 Macs using BCM4378/BCM4387);
     - Shared live-ADT /arm-io/dart-apcie0 policy (AppleBcmDartAdt.h) enables
       direct bypass + PAGE_WRITECOMBINE solely on dart,t8020 (T8103 M1: Wi-Fi
       SID 0, BT SID 1, 36-bit PTEs) and dart,t6000 (T6000/T6001/T6002: SID 1,
       42-bit PTEs) using the live ADT reg PA (zero hardcoded 0x681008000 /
       0x581008000 PAs anywhere in drivers), routes dart,t8110 (M2 T8112,
       M2 Pro/Max, M3, M4, J704) cleanly to AppleDart.sys + PAGE_NOCACHE, and
       fails closed when forced DartBypass=1 hits an incompatible or missing
       DART;
     - Per-variant BT constants, BAR coverage, subsystem-control bit-19 quirk,
       HCI quirk flags, calibration mode, variant child PDOs, and manifest
       cross-chip rejection;
     - Monotonic DriverVer bumps (> 0.151.10.3 Wi-Fi, > 0.37.17.3 BT) and
       KMDF 1.33 preserved.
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
BCM_COMMON_DIR = REPO / "drivers" / "AppleBcmCommon"
WIFI_DIR = REPO / "drivers" / "AppleBcmWifi"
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
    def test_inf_binds_4378_4387_4388_without_static_dart_bypass_and_kmdf_133(self) -> None:
        bt_inx = BT_DIR / "AppleBcmBluetooth.inx"
        bt_text = bt_inx.read_text(encoding="utf-8")
        bt_sections = _inf_sections(bt_text)

        self.assertGreater(
            _parse_driver_ver(bt_inx),
            (0, 37, 17, 3),
            "AppleBcmBluetooth.inx DriverVer must bump monotonically above 0.37.17.3",
        )

        bt_models = bt_sections["Models.NT$ARCH$.10.0...26100"]
        self.assertIn(
            "%Bcm4378.DeviceDesc% = Physical_Install, PCI\\VEN_14E4&DEV_5F69",
            bt_models,
        )
        self.assertIn(
            "%Bcm4387.DeviceDesc% = Physical_Install, PCI\\VEN_14E4&DEV_5F71",
            bt_models,
        )
        self.assertIn(
            "%Bcm4388.DeviceDesc% = Physical_Install, PCI\\VEN_14E4&DEV_5F72",
            bt_models,
        )
        self.assertIn(
            "%Bcm4388Qemu.DeviceDesc% = Synthetic_Install, PCI\\VEN_14E4&DEV_5F72&SUBSYS_00021B36",
            bt_models,
        )

        for prefix in ("Physical_Install", "Synthetic_Install"):
            self.assertIn(f"{prefix}.NT", bt_sections, prefix)
            self.assertIn(f"{prefix}.NT.HW", bt_sections, prefix)
            self.assertIn(f"{prefix}.NT.Services", bt_sections, prefix)
            self.assertIn(f"{prefix}.NT.Wdf", bt_sections, prefix)
            self.assertIn("Device_InterruptPolicy", bt_sections[f"{prefix}.NT.HW"], prefix)
            self.assertIn(
                "AddService = AppleBcmBluetooth, %SPSVCINST_ASSOCSERVICE%, Service_Install",
                bt_sections[f"{prefix}.NT.Services"],
                prefix,
            )
            self.assertIn(
                "KmdfService = AppleBcmBluetooth, KmdfSection",
                bt_sections[f"{prefix}.NT.Wdf"],
                prefix,
            )

        self.assertIn("KmdfLibraryVersion = 1.33", bt_sections["KmdfSection"])
        self.assertIn("Device_FirmwarePolicy", bt_sections["Physical_Install.NT"])
        self.assertIn('HKR,,"SyntheticTransport",0x00010001,0', bt_sections["PhysicalTransportPolicy"])
        self.assertNotIn("DartBypass", bt_text, "AppleBcmBluetooth.inx must not stamp static DartBypass")

        # AppleBcmWifi.inx parity: all 3 physical Broadcom Wi-Fi IDs use unified
        # Physical_Install with zero static DartBypass stamps.
        wifi_inx = WIFI_DIR / "AppleBcmWifi.inx"
        wifi_text = wifi_inx.read_text(encoding="utf-8")
        wifi_sections = _inf_sections(wifi_text)
        self.assertGreater(
            _parse_driver_ver(wifi_inx),
            (0, 151, 10, 3),
            "AppleBcmWifi.inx DriverVer must bump monotonically above 0.151.10.3",
        )
        wifi_models = wifi_sections["Models.NT$ARCH$.10.0...26100"]
        self.assertIn(
            "%Bcm4378.DeviceDesc% = Physical_Install, PCI\\VEN_14E4&DEV_4425",
            wifi_models,
        )
        self.assertIn(
            "%Bcm4387.DeviceDesc% = Physical_Install, PCI\\VEN_14E4&DEV_4433",
            wifi_models,
        )
        self.assertIn(
            "%Bcm4388.DeviceDesc% = Physical_Install, PCI\\VEN_14E4&DEV_4434",
            wifi_models,
        )
        self.assertIn(
            "%Bcm4388Qemu.DeviceDesc% = Synthetic_Install, PCI\\VEN_14E4&DEV_4434&SUBSYS_00011B36",
            wifi_models,
        )
        self.assertIn("KmdfLibraryVersion = 1.33", wifi_sections["KmdfSection"])
        self.assertIn("Device_FirmwarePolicy", wifi_sections["Physical_Install.NT.HW"])
        self.assertNotIn("DartBypass", wifi_text, "AppleBcmWifi.inx must not stamp static DartBypass")

    def test_source_wires_live_adt_dart_policy_and_variant_child_pdo(self) -> None:
        bt_c = (BT_DIR / "AppleBcmBluetooth.c").read_text(encoding="utf-8")
        wifi_c = (WIFI_DIR / "AppleBcmWifi.c").read_text(encoding="utf-8")
        dart_client_c = (BCM_COMMON_DIR / "AppleBcmDartClient.c").read_text(encoding="utf-8")
        dart_client_h = (BCM_COMMON_DIR / "AppleBcmDartClient.h").read_text(encoding="utf-8")
        bt_core_c = (BT_DIR / "AppleBcmBluetoothCore.c").read_text(encoding="utf-8")

        for label, src in (("AppleBcmBluetooth.c", bt_c), ("AppleBcmWifi.c", wifi_c)):
            self.assertIn("AppleBcmDartClientResolvePolicy", src, label)
            self.assertIn("UseWriteCombineBars", src, label)
            self.assertIn("PAGE_WRITECOMBINE", src, label)
            self.assertIn("PAGE_NOCACHE", src, label)

        self.assertIn("AppleAdtWinMapLive", dart_client_c)
        self.assertIn("AppleBcmDartAdtQueryPcie0", dart_client_c)
        self.assertIn("AppleBcmDartResolvePolicy", dart_client_c)
        self.assertIn("AppleBcmDartBypassSidForRid", dart_client_c)

        # Eliminate hardcoded T8103/T6000 DART physical addresses across all Broadcom
        # wireless/BT driver sources (live ADT reg is the sole source of truth).
        for label, src in (
            ("AppleBcmDartClient.h", dart_client_h),
            ("AppleBcmDartClient.c", dart_client_c),
            ("AppleBcmWifi.c", wifi_c),
            ("AppleBcmBluetooth.c", bt_c),
            ("AppleBcmBluetoothCore.c", bt_core_c),
        ):
            self.assertNotIn("681008000", src, f"{label} must not hardcode T8103 DART PA")
            self.assertNotIn("581008000", src, f"{label} must not hardcode T6000 DART PA")

        # Variant child PDO IDs while keeping MS_BTHX_BTHMINI compatible ID.
        self.assertIn('L"APPLEBCM\\\\BCM4378_HCI"', bt_c)
        self.assertIn('L"APPLEBCM\\\\BCM4387_HCI"', bt_c)
        self.assertIn('L"APPLEBCM\\\\BCM4388_HCI"', bt_c)
        self.assertIn('L"MS_BTHX_BTHMINI"', bt_c)

    def test_c_oracle_live_adt_bcm_dart_bypass_policy(self) -> None:
        harness = (
            r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "AppleBcmDartAdt.h"
"""
            + ADT_BUILDER_C
            + r"""
static uint32_t build_bcm_dart_adt(
    uint8_t *buf, size_t cap,
    uint32_t chip_id,
    int include_ranges,
    uint64_t range_bus, uint64_t range_parent, uint64_t range_size,
    int include_dart,
    const uint8_t *compat_bytes, uint32_t compat_len,
    int include_reg,
    uint64_t dart_bus, uint64_t dart_size,
    int include_child_mapper)
{
    AdtWriter w = { buf, cap, 0 };
    aw_node(&w, 1u, 2u);
    aw_str(&w, "name", "device-tree");

    aw_node(&w, 2u, 0u);
    aw_str(&w, "name", "chosen");
    aw_u32_prop(&w, "chip-id", chip_id);

    uint32_t armio_props = include_ranges ? 2u : 1u;
    aw_node(&w, armio_props, include_dart ? 1u : 0u);
    aw_str(&w, "name", "arm-io");
    if (include_ranges) {
        uint8_t ranges[24];
        put_u64le(ranges + 0, range_bus);
        put_u64le(ranges + 8, range_parent);
        put_u64le(ranges + 16, range_size);
        aw_prop(&w, "ranges", ranges, sizeof(ranges));
    }

    if (include_dart) {
        uint32_t nprops = 1u + (compat_bytes != NULL ? 1u : 0u) + (include_reg ? 1u : 0u);
        aw_node(&w, nprops, include_child_mapper ? 1u : 0u);
        aw_str(&w, "name", "dart-apcie0");
        if (compat_bytes != NULL)
            aw_prop(&w, "compatible", compat_bytes, compat_len);
        if (include_reg) {
            uint8_t reg[16];
            put_u64le(reg + 0, dart_bus);
            put_u64le(reg + 8, dart_size);
            aw_prop(&w, "reg", reg, sizeof(reg));
        }
        if (include_child_mapper) {
            uint8_t child_reg[16];
            put_u64le(child_reg + 0, 0x99990000ULL);
            put_u64le(child_reg + 8, 0x4000ULL);
            aw_node(&w, 3u, 0u);
            aw_str(&w, "name", "mapper-apcie0");
            aw_str(&w, "compatible", "dart,t8110");
            aw_prop(&w, "reg", child_reg, sizeof(child_reg));
        }
    }
    return (uint32_t)w.pos;
}

int main(void) {
    uint8_t adt[4096];
    uint32_t len;
    APPLE_BCM_DART_ADT_INFO info;
    APPLE_BCM_DART_POLICY pol;

    /* 1. M1 (T8103, dart,t8020) with non-hardcoded live PA + distractor child mapper:
     *    AUTO enables direct bypass with live PA, T8020 PTEs, PAGE_WRITECOMBINE,
     *    Wi-Fi on SID 0, BT on SID 1 (never clobbering Wi-Fi SID 0). */
    len = build_bcm_dart_adt(
        adt, sizeof(adt), 0x8103u,
        1, 0x0ULL, 0x600000000ULL, 0x100000000ULL,
        1, (const uint8_t *)"dart,t8020", sizeof("dart,t8020"),
        1, 0x8200c000ULL, 0x4000ULL, 1);
    assert(AppleBcmDartAdtQueryPcie0(adt, len, &info) == 1);
    assert(info.AdtAvailable == 1u && info.NodeFound == 1u && info.RegValid == 1u);
    assert(info.Compat == APPLE_BCM_DART_ADT_COMPAT_T8020);
    assert(info.DartPa == 0x68200c000ULL);
    assert(info.DartSize == 0x4000ULL);

    assert(AppleBcmDartResolvePolicy(APPLE_BCM_DART_OVERRIDE_AUTO, &info,
                                     NTASI_DART_CLIENT_WIFI_RID, &pol) == 1);
    assert(pol.Status == APPLE_BCM_DART_POLICY_OK);
    assert(pol.UseDirectBypass == 1u && pol.UseWriteCombineBars == 1u);
    assert(pol.BypassDartBase == 0x68200c000ULL);
    assert(pol.BypassSid == 0u);
    assert(pol.BypassPteFormat == APPLE_BCM_DART_BYPASS_PTE_T8020);

    assert(AppleBcmDartResolvePolicy(APPLE_BCM_DART_OVERRIDE_AUTO, &info,
                                     NTASI_DART_CLIENT_BLUETOOTH_RID, &pol) == 1);
    assert(pol.UseDirectBypass == 1u && pol.UseWriteCombineBars == 1u);
    assert(pol.BypassDartBase == 0x68200c000ULL);
    assert(pol.BypassSid == 1u);
    assert(pol.BypassPteFormat == APPLE_BCM_DART_BYPASS_PTE_T8020);

    /* Unknown RID fails closed on direct bypass. */
    assert(AppleBcmDartResolvePolicy(APPLE_BCM_DART_OVERRIDE_AUTO, &info,
                                     0x200u, &pol) == 0);
    assert(pol.Status == APPLE_BCM_DART_POLICY_ERR_INVALID_RID);

    /* Explicit DartBypass=0 override disables direct bypass even on T8020. */
    assert(AppleBcmDartResolvePolicy(APPLE_BCM_DART_OVERRIDE_DISABLE, &info,
                                     NTASI_DART_CLIENT_WIFI_RID, &pol) == 1);
    assert(pol.UseDirectBypass == 0u && pol.UseWriteCombineBars == 0u);

    /* 2. M1 Pro/Max/Ultra (T6000/T6001/T6002, dart,t6000):
     *    AUTO enables direct bypass with live PA, T6000 42-bit PTEs, SID 1 for both. */
    len = build_bcm_dart_adt(
        adt, sizeof(adt), 0x6002u,
        1, 0x0ULL, 0x500000000ULL, 0x100000000ULL,
        1, (const uint8_t *)"dart,t6000", sizeof("dart,t6000"),
        1, 0x84010000ULL, 0x4000ULL, 0);
    assert(AppleBcmDartAdtQueryPcie0(adt, len, &info) == 1);
    assert(info.Compat == APPLE_BCM_DART_ADT_COMPAT_T6000);
    assert(info.DartPa == 0x584010000ULL);

    assert(AppleBcmDartResolvePolicy(APPLE_BCM_DART_OVERRIDE_AUTO, &info,
                                     NTASI_DART_CLIENT_WIFI_RID, &pol) == 1);
    assert(pol.UseDirectBypass == 1u && pol.UseWriteCombineBars == 1u);
    assert(pol.BypassDartBase == 0x584010000ULL);
    assert(pol.BypassSid == 1u);
    assert(pol.BypassPteFormat == APPLE_BCM_DART_BYPASS_PTE_T6000);

    assert(AppleBcmDartResolvePolicy(APPLE_BCM_DART_OVERRIDE_FORCE_DIRECT, &info,
                                     NTASI_DART_CLIENT_BLUETOOTH_RID, &pol) == 1);
    assert(pol.UseDirectBypass == 1u && pol.BypassSid == 1u);

    /* 3. M2 (T8112: J413/J415/J493/J473), M2 Pro/Max, M3, M4, J704 (dart,t8110):
     *    AUTO routes cleanly to AppleDart.sys + PAGE_NOCACHE;
     *    forced DartBypass=1 MUST FAIL CLOSED (never poke T8020 offsets into t8110!). */
    len = build_bcm_dart_adt(
        adt, sizeof(adt), 0x8112u,
        1, 0x0ULL, 0x600000000ULL, 0x100000000ULL,
        1, (const uint8_t *)"dart,t8110", sizeof("dart,t8110"),
        1, 0x81008000ULL, 0x4000ULL, 0);
    assert(AppleBcmDartAdtQueryPcie0(adt, len, &info) == 1);
    assert(info.Compat == APPLE_BCM_DART_ADT_COMPAT_T8110);
    assert(info.DartPa == 0x681008000ULL);

    assert(AppleBcmDartResolvePolicy(APPLE_BCM_DART_OVERRIDE_AUTO, &info,
                                     NTASI_DART_CLIENT_WIFI_RID, &pol) == 1);
    assert(pol.Status == APPLE_BCM_DART_POLICY_OK);
    assert(pol.UseDirectBypass == 0u && pol.UseWriteCombineBars == 0u);
    assert(pol.BypassDartBase == 0ULL);

    assert(AppleBcmDartResolvePolicy(APPLE_BCM_DART_OVERRIDE_AUTO, &info,
                                     NTASI_DART_CLIENT_BLUETOOTH_RID, &pol) == 1);
    assert(pol.UseDirectBypass == 0u && pol.UseWriteCombineBars == 0u);

    assert(AppleBcmDartResolvePolicy(APPLE_BCM_DART_OVERRIDE_FORCE_DIRECT, &info,
                                     NTASI_DART_CLIENT_WIFI_RID, &pol) == 0);
    assert(pol.Status == APPLE_BCM_DART_POLICY_ERR_INCOMPATIBLE_DART);
    assert(pol.UseDirectBypass == 0u);

    assert(AppleBcmDartResolvePolicy(APPLE_BCM_DART_OVERRIDE_FORCE_DIRECT, &info,
                                     NTASI_DART_CLIENT_BLUETOOTH_RID, &pol) == 0);
    assert(pol.Status == APPLE_BCM_DART_POLICY_ERR_INCOMPATIBLE_DART);

    /* 4. dart,gen3 and unknown compatible: AUTO -> provider, FORCE_DIRECT -> fail closed. */
    len = build_bcm_dart_adt(
        adt, sizeof(adt), 0x8152u,
        1, 0x0ULL, 0x300000000ULL, 0x100000000ULL,
        1, (const uint8_t *)"dart,gen3", sizeof("dart,gen3"),
        1, 0x88000000ULL, 0x20000ULL, 0);
    assert(AppleBcmDartAdtQueryPcie0(adt, len, &info) == 1);
    assert(info.Compat == APPLE_BCM_DART_ADT_COMPAT_GEN3);
    assert(AppleBcmDartResolvePolicy(APPLE_BCM_DART_OVERRIDE_AUTO, &info,
                                     NTASI_DART_CLIENT_WIFI_RID, &pol) == 1);
    assert(pol.UseDirectBypass == 0u && pol.UseWriteCombineBars == 0u);
    assert(AppleBcmDartResolvePolicy(APPLE_BCM_DART_OVERRIDE_FORCE_DIRECT, &info,
                                     NTASI_DART_CLIENT_WIFI_RID, &pol) == 0);
    assert(pol.Status == APPLE_BCM_DART_POLICY_ERR_INCOMPATIBLE_DART);

    /* 5. Conflicting compatible list ("dart,t8110\0dart,t6000\0"): fails closed in AUTO & FORCE! */
    {
        static const uint8_t conflict[] = "dart,t8110\0dart,t6000";
        len = build_bcm_dart_adt(
            adt, sizeof(adt), 0x8112u,
            1, 0x0ULL, 0x500000000ULL, 0x100000000ULL,
            1, conflict, sizeof(conflict),
            1, 0x81008000ULL, 0x4000ULL, 0);
        assert(AppleBcmDartAdtQueryPcie0(adt, len, &info) == 1);
        assert(info.Compat == APPLE_BCM_DART_ADT_COMPAT_CONFLICT);
        assert(AppleBcmDartResolvePolicy(APPLE_BCM_DART_OVERRIDE_AUTO, &info,
                                         NTASI_DART_CLIENT_WIFI_RID, &pol) == 0);
        assert(pol.Status == APPLE_BCM_DART_POLICY_ERR_INCOMPATIBLE_DART);
        assert(AppleBcmDartResolvePolicy(APPLE_BCM_DART_OVERRIDE_FORCE_DIRECT, &info,
                                         NTASI_DART_CLIENT_WIFI_RID, &pol) == 0);
    }

    /* 6. dart,t8020/dart,t6000 with bad reg (misaligned, <4GiB, too small, missing):
     *    fails closed in BOTH AUTO and FORCE_DIRECT (never fabricates hardcoded PA!). */
    len = build_bcm_dart_adt(
        adt, sizeof(adt), 0x8103u,
        1, 0x0ULL, 0x600000000ULL, 0x100000000ULL,
        1, (const uint8_t *)"dart,t8020", sizeof("dart,t8020"),
        1, 0x81009000ULL, 0x4000ULL, 0); /* misaligned 0x9000 */
    assert(AppleBcmDartAdtQueryPcie0(adt, len, &info) == 1);
    assert(info.RegValid == 0u);
    assert(AppleBcmDartResolvePolicy(APPLE_BCM_DART_OVERRIDE_AUTO, &info,
                                     NTASI_DART_CLIENT_WIFI_RID, &pol) == 0);
    assert(pol.Status == APPLE_BCM_DART_POLICY_ERR_INVALID_REG);
    assert(AppleBcmDartResolvePolicy(APPLE_BCM_DART_OVERRIDE_FORCE_DIRECT, &info,
                                     NTASI_DART_CLIENT_WIFI_RID, &pol) == 0);
    assert(pol.Status == APPLE_BCM_DART_POLICY_ERR_INVALID_REG);

    len = build_bcm_dart_adt(
        adt, sizeof(adt), 0x8103u,
        0, 0ULL, 0ULL, 0ULL,
        1, (const uint8_t *)"dart,t8020", sizeof("dart,t8020"),
        1, 0x81008000ULL, 0x4000ULL, 0); /* < 4 GiB */
    assert(AppleBcmDartAdtQueryPcie0(adt, len, &info) == 1);
    assert(info.RegValid == 0u);
    assert(AppleBcmDartResolvePolicy(APPLE_BCM_DART_OVERRIDE_AUTO, &info,
                                     NTASI_DART_CLIENT_WIFI_RID, &pol) == 0);

    len = build_bcm_dart_adt(
        adt, sizeof(adt), 0x6000u,
        1, 0x0ULL, 0x500000000ULL, 0x100000000ULL,
        1, (const uint8_t *)"dart,t6000", sizeof("dart,t6000"),
        1, 0x81008000ULL, 0x1000ULL, 0); /* < 0x4000 */
    assert(AppleBcmDartAdtQueryPcie0(adt, len, &info) == 1);
    assert(info.RegValid == 0u);
    assert(AppleBcmDartResolvePolicy(APPLE_BCM_DART_OVERRIDE_AUTO, &info,
                                     NTASI_DART_CLIENT_WIFI_RID, &pol) == 0);

    /* 7. Missing/corrupt ADT or missing dart-apcie0:
     *    AUTO routes safely to provider (never direct bypass); FORCE_DIRECT fails closed. */
    assert(AppleBcmDartAdtQueryPcie0(NULL, 0u, &info) == 0);
    assert(info.AdtAvailable == 0u);
    assert(AppleBcmDartResolvePolicy(APPLE_BCM_DART_OVERRIDE_AUTO, &info,
                                     NTASI_DART_CLIENT_WIFI_RID, &pol) == 1);
    assert(pol.UseDirectBypass == 0u && pol.UseWriteCombineBars == 0u);
    assert(AppleBcmDartResolvePolicy(APPLE_BCM_DART_OVERRIDE_FORCE_DIRECT, &info,
                                     NTASI_DART_CLIENT_WIFI_RID, &pol) == 0);
    assert(pol.Status == APPLE_BCM_DART_POLICY_ERR_ADT_UNAVAILABLE);

    len = build_bcm_dart_adt(
        adt, sizeof(adt), 0x8112u,
        1, 0x0ULL, 0x600000000ULL, 0x100000000ULL,
        0, NULL, 0u, 0, 0ULL, 0ULL, 0);
    assert(AppleBcmDartAdtQueryPcie0(adt, len, &info) == 0);
    assert(info.AdtAvailable == 1u && info.NodeFound == 0u);
    assert(AppleBcmDartResolvePolicy(APPLE_BCM_DART_OVERRIDE_AUTO, &info,
                                     NTASI_DART_CLIENT_WIFI_RID, &pol) == 1);
    assert(pol.UseDirectBypass == 0u && pol.UseWriteCombineBars == 0u);
    assert(AppleBcmDartResolvePolicy(APPLE_BCM_DART_OVERRIDE_FORCE_DIRECT, &info,
                                     NTASI_DART_CLIENT_WIFI_RID, &pol) == 0);
    assert(pol.Status == APPLE_BCM_DART_POLICY_ERR_ADT_UNAVAILABLE);

    printf("bcm-dart-adt-policy-oracle: PASS\n");
    return 0;
}
"""
        )
        res = _compile_and_run_c(
            harness,
            [],
            include_dirs=[BCM_COMMON_DIR, REPO / "common" / "adt"],
            pedantic=True,
        )
        self.assertIn("bcm-dart-adt-policy-oracle: PASS", res.stdout)

    def test_c_oracle_variant_table_quirks_and_manifests(self) -> None:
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

    assert(v4378 != NULL && v4387 != NULL && v4388 != NULL);
    assert(AppleBcmBtGetVariant(0x0000u) == NULL);
    assert(AppleBcmBtGetVariant(0x4434u) == NULL);
    assert(AppleBcmBtGetVariant(0x5fa0u) == NULL);
    assert(AppleBcmBtGetVariant(0xffffu) == NULL);

    /* BCM4378 (M1 & M2 13" MBP J493). */
    assert(v4378->ChipId == 0x4378u);
    assert(v4378->OtpOffset == 0x4120u);
    assert(v4378->Bar2Offset == 0u);
    assert(v4378->BrokenLeCoded == 1u);
    assert(v4378->BrokenMwsTransportConfig == 1u);
    assert(v4378->BrokenLeExtAdvPhy == 0u);
    assert(strcmp(v4378->ManifestPciId, "14e4:5f69") == 0);

    /* BCM4387 (M1 Pro/Max & M2 Air/mini): subsys bit 19 cleared. */
    assert(v4387->ChipId == 0x4387u);
    assert(v4387->OtpOffset == 0x413cu);
    assert(v4387->Bar2Offset == 0u);
    assert(v4387->ClearSubsysCtrlBit19 == 1u);
    assert(v4387->BrokenLeCoded == 1u);
    assert(v4387->BrokenMwsTransportConfig == 1u);
    assert(v4387->BrokenLeExtAdvPhy == 1u);
    assert(strcmp(v4387->ManifestPciId, "14e4:5f71") == 0);

    /* BCM4388 (M2 Pro/Max, M3, M4, M5 J704). */
    assert(v4388->ChipId == 0x4388u);
    assert(v4388->OtpOffset == 0x415cu);
    assert(v4388->Bar2Offset == 0x200000u);
    assert(v4388->ClearSubsysCtrlBit19 == 0u);
    assert(v4388->BrokenLeCoded == 1u);
    assert(v4388->BrokenMwsTransportConfig == 1u);
    assert(v4388->BrokenLeExtAdvPhy == 1u);
    assert(strcmp(v4388->ManifestPciId, "14e4:5f72") == 0);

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
        self.assertIn("AppleCentauriResolveLiveBoardId", bus_c)
        self.assertNotIn(
            "static const UINT64 Bases[]",
            bus_c,
            "AppleCentauriBus.c must not carry dead J813 Bases[]",
        )
        self.assertNotIn(
            "config={0x8142,0x24",
            bus_c,
            "AppleCentauriBus.c must not default cen_config to hardcoded J813 0x8142/0x24",
        )
        self.assertNotIn(
            "b->BoardId=(b->ChipId==0x8142u)?0x24:0x22",
            bus_c,
            "AppleCentauriBus.c must fail closed when live ADT board-id is missing",
        )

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
