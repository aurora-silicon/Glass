#!/usr/bin/env python3
"""Repeatable E2E verification harness for all 21 Apple Silicon GPU profiles.

Compiles and runs the real C implementation across Glass (all 5 firmware
engines: agxw_g14_v27_2, agxw_g15, agxw_g16x, agxw_agx3, agxw_g18 + unified
resources + profiles + params) and Mesa (agx_chip.c, agx_d3dkmt_core.c),
audits clean-room/license hygiene, and verifies all 21 ACPI HWIDs (with
T6032 M3 Ultra excluded) in the built ARM64 AppleAgxWddm.inf.
"""
import configparser
import os
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]  # .../Glass
UNIF_ROOT = ROOT.parent                      # .../j804/work/unification
MESA_ROOT = Path(os.environ.get("AURORA_MESA_ROOT", UNIF_ROOT / "mesa"))
MESA_LIB = (
    MESA_ROOT / "src/aurora/lib"
    if (MESA_ROOT / "src/aurora/lib").is_dir()
    else MESA_ROOT / "src/asahi/lib"
)

C_SOURCES = [
    ROOT / "integration/agx-wddm-multi-gpu/e2e_verify.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_contract.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_profile.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_kernel_uat.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_agx3_graph.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_boot_common.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_rtkit_common.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_job_common.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_agx3_boot.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_g15_boot.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_g14_v27_2_boot.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_g16x_boot.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_g18_uma.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_g18_compute.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_g18_render.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_g18_boot.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_agx3_render.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_agx3_sksm.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_agx3_bundle.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_agx3_job.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_g15_job.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_g14_v27_2_job.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_g16x_job.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_g18_job.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_agx3_translate.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_agx3_compute.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_agx3_refusal.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_agx3_params.c",
    ROOT / "drivers/AppleAgxWddm/core/agxw_unified_resources.c",
    ROOT / "drivers/AppleAgxWddm/core/agx_uat.c",
    ROOT / "drivers/AppleDart/AppleDartCore.c",
    ROOT / "drivers/AppleDart/AppleDartHandoffCore.c",
    ROOT / "drivers/AppleDart/AppleDartT8110HandoffMmioCore.c",
    ROOT / "common/display/AppleDisplayDirectCore.c",
    MESA_LIB / "agx_chip.c",
    MESA_LIB / "agx_d3dkmt_core.c",
    MESA_LIB / "agx_va_runtime_hole.c",
    MESA_ROOT / "src/util/vma.c",
    *(
        [MESA_ROOT / "src/util/rb_tree.c"]
        if (MESA_ROOT / "src/util/rb_tree.c").is_file()
        else []
    ),
]

INCLUDES = [
    ROOT / "drivers/AppleAgxWddm/core",
    ROOT / "drivers/AppleAgxWddm/core",
    ROOT / "drivers/AppleAgxWddm/core",
    ROOT / "drivers/AppleDart",
    ROOT / "common/display",
    MESA_LIB,
    MESA_ROOT / "include",
    MESA_ROOT / "include/drm-uapi",
    MESA_ROOT / "src",
]

EXPECTED_INF_GPUS = {
    "ACPI\\AURA8101": "G13G",  # J313 M1
    "ACPI\\AURA8112": "G14G",  # T8112 M2
    "ACPI\\AURA6000": "G13S",  # T6000 M1 Pro
    "ACPI\\AURA6001": "G13C",  # T6001 M1 Max
    "ACPI\\AURA6002": "G13D",  # T6002 M1 Ultra
    "ACPI\\AURA6020": "G14S",  # T6020 M2 Pro
    "ACPI\\AURA6021": "G14C",  # T6021 M2 Max
    "ACPI\\AURA6022": "G14D",  # T6022 M2 Ultra
    "ACPI\\AURA8122": "G15G",  # T8122 M3
    "ACPI\\AURA6030": "G15S",  # T6030 M3 Pro
    "ACPI\\AURA6031": "G15C",  # J516c M3 Max
    "ACPI\\AURA8132": "G16G",  # T8132 M4
    "ACPI\\AURA6040": "G16S",  # T6040 M4 Pro
    "ACPI\\AURA6041": "G16C",  # T6041 M4 Max
    "ACPI\\AURA8140": "G17P",  # T8140 A18 Pro
    "ACPI\\AURA8171": "G17G",  # J813 M5 Air
    "ACPI\\AURA8174": "G17G",  # J704 M5 MBP
    "ACPI\\AURA6050": "G17S",  # T6050 M5 Pro
    "ACPI\\AURA6051": "G17C",  # T6050 M5 Max
    "ACPI\\AURA6052": "G17D",  # T6050 M5 Ultra
    "ACPI\\AURA8151": "G18G",  # J804 M6
}


def check_license_and_clean_room():
    forbidden = [
        "J804_PRIVATE_DATA",
        "tpmtfw-j804",
        "g18wddm.sys",
        "g18win.sys",
        "v25g83.rs",
        "data_segment.rs",
        "SPDX-License-Identifier: GPL-2.0-only",
    ]
    new_files = [
        ROOT / "drivers/AppleAgxWddm/core/agxw_g16x_boot.h",
        ROOT / "drivers/AppleAgxWddm/core/agxw_g16x_boot.c",
        ROOT / "drivers/AppleAgxWddm/core/agxw_g16x_job.h",
        ROOT / "drivers/AppleAgxWddm/core/agxw_g16x_job.c",
        ROOT / "drivers/AppleAgxWddm/core/agxw_agx3_generated_boards.h",
        ROOT / "drivers/AppleAgxWddm/core/agxw_g18_boot.h",
        ROOT / "drivers/AppleAgxWddm/core/agxw_g18_boot.c",
        ROOT / "drivers/AppleAgxWddm/core/agxw_g18_job.h",
        ROOT / "drivers/AppleAgxWddm/core/agxw_g18_job.c",
    ]
    for p in new_files:
        text = p.read_text(errors="ignore")
        if "SPDX-License-Identifier: MIT" not in text:
            raise SystemExit(f"MISSING MIT SPDX in {p}")
        for bad in forbidden:
            if bad in text:
                raise SystemExit(f"CLEAN-ROOM/LICENSE VIOLATION: '{bad}' found in {p}")
    print(f"[hygiene] PASS: verified MIT SPDX & zero GPL-2.0-only/private references across {len(new_files)} new core files")


def check_built_inf_and_sys():
    sys_path = ROOT / "build/apple-agx-wddm/AppleAgxWddm.sys"
    inf_path = ROOT / "build/apple-agx-wddm/AppleAgxWddm.inf"
    if not sys_path.is_file() or sys_path.stat().st_size == 0:
        raise SystemExit(f"MISSING ARTIFACT: {sys_path}")
    if not inf_path.is_file() or inf_path.stat().st_size == 0:
        raise SystemExit(f"MISSING ARTIFACT: {inf_path}")
    inf_text = inf_path.read_text(errors="ignore")
    # Mu publishes AURAAGX0 as _HID and the GPU-specific ID as _CID.
    # A tied feature score would let the generic hardware ID win again.
    inf = configparser.ConfigParser(interpolation=None, strict=False, allow_no_value=True)
    inf.read_string(inf_text)
    models = {}
    for token, entry in inf["Standard.NTarm64.10.0...26100"].items():
        section, hwid = (part.strip() for part in entry.split(","))
        name = inf["Strings"][token.strip("%")].strip('"')
        score = int(inf[section + ".NT"]["FeatureScore"], 16)
        if hwid.startswith(r"ACPI\NTAS6") and section != "AppleAgxWddm_Legacy":
            raise SystemExit(f"{hwid} must retain the legacy install path")
        models[hwid] = (name, score)
    generic = "Apple Silicon AGX GPU"
    fallback, fallback_score = models[r"ACPI\AURAAGX0"]
    if fallback != generic:
        raise SystemExit(f"Wrong fallback name: {fallback}")
    for hwid, gpu in EXPECTED_INF_GPUS.items():
        name, score = models[hwid]
        if name != f"{generic} {gpu}" or score >= fallback_score:
            raise SystemExit(f"{hwid}: expected {gpu} ahead of fallback, got {name} ({score:02X})")
    # The legacy NTAS0024 publisher must never pick the unified start path.
    legacy_name, legacy_score = models[r"ACPI\NTAS0024"]
    if legacy_name != generic:
        raise SystemExit(f"Wrong legacy fallback: {legacy_name}")
    for chip in ("6000", "6001", "6002", "6020", "6021", "6022"):
        name, score = models["ACPI\\NTAS" + chip]
        if name != models["ACPI\\AURA" + chip][0] or score >= legacy_score:
            raise SystemExit(f"Wrong legacy name or rank for T{chip}")
    for suffix in ("", ".Services", ".HW", ".SoftwareSettings"):
        legacy = dict(inf["AppleAgxWddm_Device.NT" + suffix])
        specific = dict(inf["AppleAgxWddm_Legacy.NT" + suffix])
        if not suffix:
            del legacy["featurescore"], specific["featurescore"]
        if specific != legacy:
            raise SystemExit(f"Legacy install settings diverged in {suffix}")
    if "AURA6032" in inf_text:
        raise SystemExit("SCOPE VIOLATION: T6032 (AURA6032) must not be listed in INF")
    print(f"[inf/sys] PASS: verified {len(EXPECTED_INF_GPUS)}/21 unified + 6 legacy ACPI model names and ranks (AURA6032 absent) & {sys_path.stat().st_size} B ARM64 .sys")


def run_c_e2e():
    with tempfile.TemporaryDirectory(prefix="multi_gpu_e2e_") as tmp:
        exe = Path(tmp) / "multi_gpu_e2e"
        cmd = [
            "clang",
            "-std=c11",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-Wno-unused-parameter",
            "-Wno-missing-field-initializers",
        ]
        for inc in INCLUDES:
            cmd.extend(["-I", str(inc)])
        cmd.extend(str(s) for s in C_SOURCES)
        cmd.extend(["-o", str(exe)])
        subprocess.run(cmd, check=True)
        subprocess.run([str(exe)], check=True)


def main():
    check_license_and_clean_room()
    run_c_e2e()
    check_built_inf_and_sys()


if __name__ == "__main__":
    main()
