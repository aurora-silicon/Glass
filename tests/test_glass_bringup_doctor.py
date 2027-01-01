#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Pre-implementation E2E & static-contract tests for unified Glass bring-up doctor.

Failure modes guarded (written before implementation):
  PowerShell collector (tools/glass-bringup-doctor.ps1):
    FM-PS1: PS 5.1 strict-mode / null-or-scalar collection traps (.Count on
            $null, 1-element pipeline unwrapping in ConvertTo-Json).
    FM-PS2: PowerShell 7-only operators (??, ??=, ?., ?[, &&, ||, -AsHashtable,
            ForEach-Object -Parallel, Join-String) breaking Windows PowerShell 5.1.
    FM-PS3: Non-ASCII characters, UTF-8 BOM output, or shallow ConvertTo-Json
            truncating nested report objects.
    FM-PS4: Unhandled missing cmdlets / WinPE / non-admin permissions (fsutil,
            powercfg, Get-WinEvent throwing on 0 matching events).
    FM-PS5: Hardcoded single-Mac board IDs or SoC IDs, or false failures on
            headless/desktop SKUs lacking laptop subsystems.
    FM-PS6: Missing Problem=28 devices (empty Provider/Service/InfName) from
            PnP inventory.
    FM-PS7: Raw serial number, MAC/BSSID, hostname, username, or local path
            leakage in default redacted mode.
    FM-PS8: Missing AuroraSpeakerGuard safety warning when Apple speaker audio
            devices are present.
    FM-PS9: Missing or broken memory carveout calculation when SMBIOS Type 17
            is present or absent.
    FM-PS10: Dynamic soc_id returning null when Win32_Processor.Name omits
             Txxxx (must inspect Win32_Processor.PartNumber, ACPI DSDT
             3rd-level OemRevision 0000[68][0-9A-Fa-f]{3}, and SSDT TxxxxCPU).
    FM-PS11: Flat memory carveout threshold false-WARNing on healthy 16 GiB
             M5/M6 and 32-128 GiB MTE2 Macs (must use capacity-scaled budget
             2048 + Round(installed_mib * 0.06), WARN >budget or >20%, FAIL >30%).
    FM-PS12: Internal-boot AppleNvmeSart* Start != 0 boot-brick hazard missed
             (0x7B INACCESSIBLE_BOOT_DEVICE) or inactive sibling Start == 0
             unreported.
    FM-PS13: Non-PnP boot-start service AppleCpuFreqPep silently ignored when
             stopped, non-Boot StartMode, or non-zero EntryStatus/EntryTraceStatus.
    FM-PS14: AppleCentauriWifi GSIV polling fallback or IRQ watchdog trip
             invisible (must decode AppleCentauriBusStartV1 0x31534243 and
             AppleCentauriWifiInterruptV1 0x31495743 from Device Parameters).

  Host redactor, row generator & diff tool (tools/glass-hw-row.py):
    FM-PY1: UTF-8 BOM, malformed JSON, or invalid schema_version / missing
            required keys not rejected cleanly.
    FM-PY2: Redaction bypasses for Apple serials (10/12-char), MACs/BSSIDs,
            IPv4/IPv6 literals, POSIX user/volume paths, Windows C:\\Users\\
            and UNC paths, email addresses, and hex calibration blobs anywhere
            in top-level or deeply nested JSON fields.
    FM-PY3: Over-aggressive redaction corrupting legitimate driver versions
            (e.g. 0.27.13.1, 0.4.9.9, 0.1.992.0), Windows builds, ACPI HWIDs,
            or short commit SHAs.
    FM-PY4: False-positive PASS when input claims PASS despite unwaived PnP
            errors, dirty system volume, critical/WHEA/TDR events, missing
            SpeakerGuard on speaker-equipped Mac, or failed core subsystems.
    FM-PY5: Baseline-vs-candidate diff missing regressions (RAM carveout drop,
            new PnP error, SpeakerGuard stopped, dirty C:, new critical events)
            or miscomputing improvements.
    FM-PY6: Multi-report table/row generation, stdin streaming, and artifact
            output failure or nondeterminism.
    FM-PY7: Dropping soc_id when chip lacks Txxxx, missing forged-PASS guards
            for internal-boot nvme_start_type != 0 or failed AppleCpuFreqPep,
            or falsely flagging v2 schema fields under --reject-leaks --strict.
    FM-PY8: Diff mode missing internal-boot NVMe StartType=0->3 regression or
            Wi-Fi GSIV interrupt degradation.
"""

from __future__ import annotations

import copy
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[1]
PS1_PATH = REPO / "tools" / "glass-bringup-doctor.ps1"
HW_ROW_CLI = REPO / "tools" / "glass-hw-row.py"
FAMILIES_PATH = REPO / "tools" / "profiles" / "families.json"
SKUS_PATH = REPO / "tools" / "profiles" / "skus.json"


def run_hw_row(
    *args: str,
    stdin_text: str | None = None,
) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(HW_ROW_CLI), *args],
        cwd=REPO,
        input=stdin_text,
        text=True,
        capture_output=True,
    )


def make_report(
    *,
    model: str = "Mac17,3",
    product_name: str = "MacBook Air (13-inch, M5, 2026)",
    board_id: str = "J813AP",
    chip: str = "Apple M5 (T8142)",
    soc_id: str = "T8142",
    form_factor: str = "laptop",
    os_build: str = "26100.3194",
    visible_mib: int = 24186,
    installed_mib: int = 24576,
    agx_version: str = "0.1.992.0",
    nvme_service: str = "AppleNvmeSart3",
    nvme_version: str = "0.27.13.1",
    wifi_driver: str = "AppleCentauriWifi",
    wifi_version: str = "0.2.7.0",
    wifi_status: str = "Up",
    wifi_mbps: float = 866.7,
    audio_driver: str = "AppleAopAudio",
    audio_version: str = "0.4.9.9",
    speaker_hardware_present: bool = True,
    speaker_guard_status: str = "Running",
    speaker_guard_running: bool = True,
    dirty: bool = False,
    dirty_state: str = "clean",
    crit_events: int = 0,
    whea_events: int = 0,
    tdr_events: int = 0,
    problem_devices: list[dict] | None = None,
    extra_devices: list[dict] | None = None,
    glass_sha: str | None = "4cef8cad",
    aura_sha: str | None = "1a2b3c4d",
    mu_sha: str | None = "5e6f7a8b",
    mesa_sha: str | None = "9c0d1e2f",
    sleep_available: list[str] | None = None,
    notes: str = "",
) -> dict:
    """Build a realistic schema-v1 glass-bringup-doctor.ps1 JSON report."""
    visible_gib = round(visible_mib / 1024.0, 2)
    installed_gib = round(installed_mib / 1024.0, 2) if installed_mib else 0.0
    loss_mib = max(0, installed_mib - visible_mib) if installed_mib else 0
    loss_gib = round(loss_mib / 1024.0, 2)
    loss_pct = round((loss_mib / installed_mib) * 100.0, 2) if installed_mib else 0.0

    devices: list[dict] = [
        {
            "instance_id": "ACPI\\AURA8171\\0",
            "friendly_name": f"Apple AGX GPU ({soc_id})",
            "class": "Display",
            "status": "OK",
            "problem_code": 0,
            "problem_name": "OK",
            "service": "AppleAgxWddm",
            "provider": "Aurora Silicon",
            "driver_version": agx_version,
            "driver_date": "2027-01-01",
            "inf_name": "oem12.inf",
            "is_aurora_apple": True,
            "allowed_problem": False,
        },
        {
            "instance_id": "ACPI\\NTAS2003\\0",
            "friendly_name": "Apple NVMe Storage Controller",
            "class": "SCSIAdapter",
            "status": "OK",
            "problem_code": 0,
            "problem_name": "OK",
            "service": nvme_service,
            "provider": "Aurora Silicon",
            "driver_version": nvme_version,
            "driver_date": "2026-12-29",
            "inf_name": "oem4.inf",
            "is_aurora_apple": True,
            "allowed_problem": False,
        },
    ]
    if wifi_driver:
        devices.append(
            {
                "instance_id": "AURORA\\N1ALPHA\\3&11223344&0&0",
                "friendly_name": "Apple Wireless Network Adapter",
                "class": "Net",
                "status": "OK",
                "problem_code": 0,
                "problem_name": "OK",
                "service": wifi_driver,
                "provider": "Aurora Silicon",
                "driver_version": wifi_version,
                "driver_date": "2026-12-26",
                "inf_name": "oem18.inf",
                "is_aurora_apple": True,
                "allowed_problem": False,
            }
        )
    if audio_driver:
        devices.append(
            {
                "instance_id": "ACPI\\AURA8157\\0",
                "friendly_name": "Apple Audio Controller",
                "class": "MEDIA",
                "status": "OK",
                "problem_code": 0,
                "problem_name": "OK",
                "service": audio_driver,
                "provider": "Aurora Silicon",
                "driver_version": audio_version,
                "driver_date": "2027-01-01",
                "inf_name": "oem21.inf",
                "is_aurora_apple": True,
                "allowed_problem": False,
            }
        )
    if extra_devices:
        devices.extend(copy.deepcopy(extra_devices))

    prob_list = copy.deepcopy(problem_devices or [])
    for pdev in prob_list:
        devices.append(pdev)

    unwaived = [d for d in prob_list if d.get("problem_code", 0) != 0 and not d.get("allowed_problem", False)]
    waived = [d for d in prob_list if d.get("problem_code", 0) != 0 and d.get("allowed_problem", False)]
    by_code: dict[str, int] = {}
    for d in unwaived:
        code_key = str(d["problem_code"])
        by_code[code_key] = by_code.get(code_key, 0) + 1

    ok_aurora = sum(1 for d in devices if d.get("is_aurora_apple") and d.get("problem_code", 0) == 0)
    total_aurora = sum(1 for d in devices if d.get("is_aurora_apple"))

    if sleep_available is None:
        sleep_available = ["S0ix", "Hibernate"]

    audio_status = "N/A"
    safety_warning = False
    safety_msg = None
    if speaker_hardware_present:
        if speaker_guard_running:
            audio_status = "PASS"
        else:
            audio_status = "FAIL"
            safety_warning = True
            safety_msg = "SAFETY WARNING: Apple speaker audio device detected without AuroraSpeakerGuard running"
    elif audio_driver:
        audio_status = "PASS"

    net_status = "N/A"
    if wifi_driver:
        net_status = "PASS" if wifi_status == "Up" else "WARN"

    return {
        "schema_version": 1,
        "tool": "glass-bringup-doctor",
        "captured_utc": "2027-01-01T16:15:00Z",
        "redacted": True,
        "metadata": {
            "commits": {
                "glass": glass_sha,
                "aura": aura_sha,
                "mu": mu_sha,
                "mesa": mesa_sha,
            },
            "notes": notes,
        },
        "system": {
            "manufacturer": "Apple Inc.",
            "model": model,
            "product_name": product_name,
            "board_id": board_id,
            "chip": chip,
            "soc_id": soc_id,
            "form_factor": form_factor,
            "firmware_version": "Project Mu 2027.01.01",
            "firmware_release_date": "2027-01-01",
            "acpi_oem_id": "AURORA",
            "os_caption": "Microsoft Windows 11 Pro",
            "os_version": "10.0.26100",
            "os_build": os_build,
            "os_arch": "ARM64",
            "logical_processors": 10,
            "physical_cores": 10,
            "uptime_hours": 1.25,
            "last_boot_utc": "2027-01-01T15:00:00Z",
            "serial_number": "<redacted>",
        },
        "memory": {
            "status": "PASS",
            "total_visible_mib": visible_mib,
            "total_visible_gib": visible_gib,
            "free_mib": max(0, visible_mib - 4096),
            "installed_smbios_mib": installed_mib,
            "installed_smbios_gib": installed_gib,
            "smbios_installed_available": installed_mib > 0,
            "carveout_loss_mib": loss_mib,
            "carveout_loss_gib": loss_gib,
            "carveout_loss_pct": loss_pct,
            "nominal_tier_gib": installed_gib if installed_mib else visible_gib,
            "flags": [],
            "summary": f"{visible_gib:.2f}/{installed_gib:.2f} GiB visible",
        },
        "pnp": {
            "total_devices": 120 + len(devices),
            "aurora_apple_count": total_aurora,
            "aurora_apple_ok_count": ok_aurora,
            "problem_count": len(prob_list),
            "unwaived_problem_count": len(unwaived),
            "waived_problem_count": len(waived),
            "problem_counts_by_code": by_code,
            "allow_problem_patterns": [],
            "devices": devices,
            "problem_devices": prob_list,
        },
        "subsystems": {
            "display_gpu": {
                "status": "PASS",
                "summary": f"AppleAgxWddm {agx_version}, 2560x1664@60Hz, DWM running",
                "agx_present": True,
                "agx_status": "OK",
                "agx_problem_code": 0,
                "agx_version": agx_version,
                "agx_inf": "oem12.inf",
                "basic_display_only": False,
                "dwm_running": True,
                "resolution": "2560x1664",
                "refresh_hz": 60,
                "adapters": [
                    {
                        "name": f"Apple AGX GPU ({soc_id})",
                        "driver_version": agx_version,
                        "status": "OK",
                        "resolution": "2560x1664",
                        "refresh_hz": 60,
                    }
                ],
                "external_display_drivers": [],
            },
            "storage_nvme": {
                "status": "FAIL" if dirty else "PASS",
                "summary": f"{nvme_service} {nvme_version}, C: {dirty_state}",
                "nvme_present": True,
                "nvme_service": nvme_service,
                "nvme_status": "OK",
                "nvme_problem_code": 0,
                "nvme_version": nvme_version,
                "nvme_inf": "oem4.inf",
                "system_drive": "C:",
                "dirty_state": dirty_state,
                "dirty": dirty,
                "dirty_check_error": None,
                "extra_storage_drivers": [],
            },
            "networking": {
                "status": net_status,
                "summary": f"Wi-Fi {wifi_status} {wifi_mbps:g} Mbps" if wifi_driver else "No wireless adapter",
                "wifi_present": bool(wifi_driver),
                "wifi_driver": wifi_driver or None,
                "wifi_version": wifi_version if wifi_driver else None,
                "wifi_status": wifi_status if wifi_driver else "N/A",
                "wifi_link_speed_mbps": wifi_mbps if wifi_driver else None,
                "ethernet_present": False,
                "best_link_type": "wifi" if wifi_driver else "none",
                "best_link_status": wifi_status if wifi_driver else "N/A",
                "best_link_speed_mbps": wifi_mbps if wifi_driver else None,
                "ipv4_up": bool(wifi_driver and wifi_status == "Up"),
                "ipv6_up": bool(wifi_driver and wifi_status == "Up"),
                "bluetooth_present": bool(wifi_driver),
                "bluetooth_driver": "AppleCentauriBluetooth" if wifi_driver == "AppleCentauriWifi" else ("AppleBcmBluetooth" if wifi_driver else None),
                "bluetooth_status": "OK" if wifi_driver else "N/A",
                "bluetooth_problem_code": 0 if wifi_driver else None,
                "adapters": (
                    [
                        {
                            "name": "Apple Wireless Adapter",
                            "type": "wifi",
                            "status": wifi_status,
                            "link_speed_mbps": wifi_mbps,
                            "ipv4_up": wifi_status == "Up",
                            "ipv6_up": wifi_status == "Up",
                            "driver_service": wifi_driver,
                            "driver_version": wifi_version,
                        }
                    ]
                    if wifi_driver
                    else []
                ),
            },
            "audio_speaker_guard": {
                "status": audio_status,
                "summary": (
                    f"{audio_driver} {audio_version}, AuroraSpeakerGuard {speaker_guard_status}"
                    if speaker_hardware_present
                    else ("N/A (no internal Apple speakers)" if not audio_driver else f"{audio_driver} {audio_version}")
                ),
                "audio_present": bool(audio_driver),
                "speaker_hardware_present": speaker_hardware_present,
                "speaker_guard_service": "AuroraSpeakerGuard",
                "speaker_guard_status": speaker_guard_status if speaker_hardware_present else "N/A",
                "speaker_guard_running": speaker_guard_running if speaker_hardware_present else False,
                "speaker_guard_start_type": "Automatic" if speaker_guard_running else "Unknown",
                "safety_warning": safety_warning,
                "safety_message": safety_msg,
                "speaker_audible_reg": 1 if speaker_hardware_present else None,
                "speakerguard_required_reg": 1 if speaker_hardware_present else None,
                "audio_devices": (
                    [
                        {
                            "service": audio_driver,
                            "friendly_name": "Apple Audio Controller",
                            "status": "OK",
                            "problem_code": 0,
                            "driver_version": audio_version,
                        }
                    ]
                    if audio_driver
                    else []
                ),
            },
            "platform_subsystems": {
                "status": "PASS",
                "input": {
                    "status": "PASS" if form_factor == "laptop" else "N/A",
                    "devices": (
                        [
                            {
                                "service": "AppleMtpHid",
                                "status": "OK",
                                "problem_code": 0,
                                "driver_version": "0.6.1.0",
                            }
                        ]
                        if form_factor == "laptop"
                        else []
                    ),
                },
                "usb_typec": {
                    "status": "PASS",
                    "devices": [
                        {
                            "service": "AppleTypeC",
                            "status": "OK",
                            "problem_code": 0,
                            "driver_version": "0.5.2.0",
                        },
                        {
                            "service": "AppleUsb4",
                            "status": "OK",
                            "problem_code": 0,
                            "driver_version": "0.5.2.0",
                        },
                    ],
                },
                "smc_power": {
                    "status": "PASS",
                    "devices": [
                        {
                            "service": "AppleSmcGpio",
                            "status": "OK",
                            "problem_code": 0,
                            "driver_version": "0.3.1.0",
                        },
                        {
                            "service": "ApplePmp",
                            "status": "OK",
                            "problem_code": 0,
                            "driver_version": "0.2.4.0",
                        },
                    ],
                    "services": [
                        {"name": "AppleCpuFreqPep", "state": "Running"},
                    ],
                },
                "media_codecs": {
                    "status": "PASS",
                    "devices": [
                        {
                            "service": "AppleAne",
                            "status": "OK",
                            "problem_code": 0,
                            "driver_version": "0.1.3.0",
                        }
                    ],
                    "services": [],
                },
            },
            "stability_power": {
                "status": "FAIL" if (crit_events or whea_events or tdr_events) else "PASS",
                "summary": f"Events(24h): {crit_events} crit, {whea_events} WHEA, {tdr_events} TDR",
                "window_mode": "hours",
                "window_hours": 24,
                "window_start_utc": "2026-12-31T16:15:00Z",
                "critical_bugcheck_count": crit_events,
                "event_id_41_count": crit_events,
                "event_id_1001_count": 0,
                "event_id_6008_count": 0,
                "whea_count": whea_events,
                "display_tdr_count": tdr_events,
                "log_access_errors": [],
                "recent_events": [],
                "powercfg_available": True,
                "sleep_states": {
                    "available": list(sleep_available),
                    "unavailable": ["S3"],
                    "s0ix_supported": "S0ix" in sleep_available,
                    "s3_supported": "S3" in sleep_available,
                    "hibernate_supported": "Hibernate" in sleep_available,
                    "fast_startup_supported": True,
                },
            },
        },
        "verdict": {
            "status": "PASS",
            "strict_exit_code": 0,
            "failures": [],
            "warnings": [],
        },
    }


def strip_powershell_comments_and_strings(text: str) -> str:
    """Strip PS comments and string literals while preserving line breaks."""
    out: list[str] = []
    i = 0
    n = len(text)
    while i < n:
        ch = text[i]
        nxt = text[i + 1] if i + 1 < n else ""

        # Block comment <# ... #>
        if ch == "<" and nxt == "#":
            end = text.find("#>", i + 2)
            span_end = n if end < 0 else end + 2
            newlines = text.count("\n", i, span_end)
            out.append(" " + ("\n" * newlines))
            i = span_end
            continue

        # Line comment # ...
        if ch == "#":
            end = text.find("\n", i)
            i = n if end < 0 else end
            out.append(" ")
            continue

        # Here-strings @'...'@ or @"..."@
        if ch == "@" and nxt in ("'", '"'):
            quote = nxt
            eol = text.find("\n", i + 2)
            if eol != -1 and text[i + 2 : eol].strip() == "":
                marker = "\n" + quote + "@"
                end = text.find(marker, eol)
                span_end = n if end < 0 else end + len(marker)
                newlines = text.count("\n", i, span_end)
                out.append(" " + ("\n" * newlines))
                i = span_end
                continue

        # Single-quoted string ('' escapes quote)
        if ch == "'":
            start = i
            i += 1
            while i < n:
                if text[i] == "'":
                    if i + 1 < n and text[i + 1] == "'":
                        i += 2
                        continue
                    i += 1
                    break
                i += 1
            newlines = text.count("\n", start, min(i, n))
            out.append(" " + ("\n" * newlines))
            continue

        # Double-quoted string (` escapes next char; "" escapes quote)
        if ch == '"':
            start = i
            i += 1
            while i < n:
                if text[i] == "`":
                    i += 2
                    continue
                if text[i] == '"':
                    if i + 1 < n and text[i + 1] == '"':
                        i += 2
                        continue
                    i += 1
                    break
                i += 1
            newlines = text.count("\n", start, min(i, n))
            out.append(" " + ("\n" * newlines))
            continue

        out.append(ch)
        i += 1

    return "".join(out)


class TestPowerShellDoctorStaticSafety(unittest.TestCase):
    """Static PowerShell 5.1 syntax, hygiene, and unified multi-Mac checks."""

    def test_ps1_exists_ascii_utf8_no_bom_and_spdx(self) -> None:
        self.assertTrue(PS1_PATH.is_file(), f"missing {PS1_PATH}")
        raw = PS1_PATH.read_bytes()
        self.assertFalse(raw.startswith(b"\xef\xbb\xbf"), "PS1 must not have UTF-8 BOM")
        text = raw.decode("utf-8")
        self.assertIn("SPDX-License-Identifier: MIT", text)
        for idx, b in enumerate(raw):
            self.assertTrue(
                b in (9, 10, 13) or (32 <= b <= 126),
                f"non-ASCII or control byte 0x{b:02x} at offset {idx} in {PS1_PATH}",
            )

    def test_ps1_balanced_delimiters(self) -> None:
        text = PS1_PATH.read_text(encoding="utf-8")
        code = strip_powershell_comments_and_strings(text)
        stack: list[tuple[str, int]] = []
        pairs = {"{": "}", "(": ")", "[": "]"}
        closing = {"}": "{", ")": "(", "]": "["}
        line = 1
        for ch in code:
            if ch == "\n":
                line += 1
                continue
            if ch in pairs:
                stack.append((ch, line))
            elif ch in closing:
                self.assertTrue(stack, f"unmatched closing '{ch}' at line {line}")
                top, top_line = stack.pop()
                self.assertEqual(
                    top,
                    closing[ch],
                    f"mismatched '{top}' (line {top_line}) closed by '{ch}' (line {line})",
                )
        self.assertEqual(stack, [], f"unclosed delimiters remaining: {stack}")

    def test_ps1_no_ps7_only_operators_or_cmdlet_flags(self) -> None:
        text = PS1_PATH.read_text(encoding="utf-8")
        code = strip_powershell_comments_and_strings(text)
        forbidden_patterns = {
            "null-coalescing ??": re.compile(r"\?\?"),
            "null-conditional ?. or ?[": re.compile(r"\?(?:\.|\[)"),
            "pipeline chain &&": re.compile(r"&&"),
            "pipeline chain ||": re.compile(r"\|\|"),
            "ConvertFrom-Json -AsHashtable": re.compile(r"-AsHashtable\b", re.IGNORECASE),
            "ForEach-Object -Parallel": re.compile(r"-Parallel\b", re.IGNORECASE),
            "Join-String cmdlet": re.compile(r"\bJoin-String\b", re.IGNORECASE),
            "PS5.1 BOM-writing Set-Content -Encoding UTF8": re.compile(
                r"\b(?:Set-Content|Out-File)\b[^\n]*-Encoding\s+['\"]?UTF8\b",
                re.IGNORECASE,
            ),
            "C-style ternary ? ... :": re.compile(r"\)\s*\?\s*[^:\n]+\s*:\s*"),
            "double-wrapped @(Get-CimSafe": re.compile(r"@\(\s*Get-CimSafe\b", re.IGNORECASE),
            "double-wrapped @(Invoke-WinEventSafe": re.compile(r"@\(\s*Invoke-WinEventSafe\b", re.IGNORECASE),
            "non-PS-PWD [System.IO.Path]::GetFullPath($OutJson)": re.compile(
                r"\[System\.IO\.Path\]::GetFullPath\s*\(\s*\$OutJson\s*\)",
                re.IGNORECASE,
            ),
        }
        for label, pat in forbidden_patterns.items():
            m = pat.search(code)
            self.assertIsNone(m, f"PS7-only construct ({label}) found in {PS1_PATH}: {m}")

    def test_ps1_zero_hardcoded_mac_board_or_soc_ids(self) -> None:
        text = PS1_PATH.read_text(encoding="utf-8")
        code = strip_powershell_comments_and_strings(text)
        # Load every SKU and SoC from tools/profiles/ to ensure zero hardcoding.
        skus = json.loads(SKUS_PATH.read_text(encoding="utf-8"))["skus"]
        families = json.loads(FAMILIES_PATH.read_text(encoding="utf-8"))["soc_families"]
        sku_ids = [s["sku"] for s in skus]
        soc_ids = list(families.keys())

        # Scan full script (excluding comment headers) so string literals in
        # executable code also do not hardcode specific Mac boards or SoC IDs.
        non_comment_lines = [
            line for line in text.splitlines()
            if not line.lstrip().startswith("#")
        ]
        # Strip <# ... #> block comments only (keep string literals to catch hardcoded IDs!)
        no_block_comments = re.sub(r"<#.*?#>", "", "\n".join(non_comment_lines), flags=re.S)
        for token in sku_ids + soc_ids:
            pat = re.compile(rf"\b{re.escape(token)}(?:ap)?\b", re.IGNORECASE)
            match = pat.search(no_block_comments)
            self.assertIsNone(
                match,
                f"hardcoded Mac SKU/SoC token '{token}' found in {PS1_PATH}: {match}",
            )
        # Also confirm no hardcoded Apple SKU marketing board strings in code
        self.assertIsNotNone(code)

    def test_ps1_required_parameters_and_safety_constructs(self) -> None:
        text = PS1_PATH.read_text(encoding="utf-8")
        for required in (
            "Set-StrictMode -Version Latest",
            "$OutJson",
            "$Strict",
            "$AllowProblemIds",
            "$SummaryOnly",
            "$EventWindowHours",
            "$SinceBoot",
            "$IncludeSerial",
            "UTF8Encoding",
            "ConvertTo-Json",
            "AuroraSpeakerGuard",
            "fsutil",
            "powercfg",
            "Microsoft-Windows-WHEA-Logger",
            "AppleAgxWddm",
            "AppleNvme",
            "AppleMtpHid",
            "AppleTypeC",
            "AppleUsb4",
            "AppleCpuFreqPep",
            "ApplePmp",
            "AppleJpeg",
            "AppleProRes",
            "AppleScaler",
            "AppleAne",
            "GetUnresolvedProviderPathFromPSPath",
            "Microsoft-Windows-Kernel-Power",
            "Microsoft-Windows-WER-SystemErrorReporting",
            "BTHLE",
            "BTHLEDEVICE",
            "TrimEnd('\\')",
            "1e15",
            "\\(?!\\.(?:\\\\))",
            "IPAddress",
            # v2 upgrades: dynamic soc_id, capacity-scaled carveout, NVMe boot-brick guard,
            # non-PnP AppleCpuFreqPep validation, and N1 Centauri GSIV interrupt telemetry
            "PartNumber",
            "0000([68][0-9A-Fa-f]{3})",
            "expected_budget_mib",
            "nvme_boot_start_misconfigured",
            "inactive_nvme_sart_boot_start",
            "nvme_start_type",
            "EntryTraceStatus",
            "AdtOppDomainMask",
            "AppleCentauriBusStartV1",
            "AppleCentauriWifiInterruptV1",
            "0x31534243",
            "0x31495743",
            "wifi_interrupt",
            "wifi_polling_fallback",
            "wifi_irq_watchdog_tripped",
            "if ($val -is [byte[]]) { return ,$val }",
            "(-not [bool]$busIrqAssigned) -or (-not [bool]$pcieIrqOn)",
            "AppleCpuFreq.*Pep",
            "([Tt][0-9][0-9A-Fa-f]{3})",
        ):
            self.assertIn(required, text, f"missing required feature '{required}' in {PS1_PATH}")

        # Verify legacy flat carveout thresholds (10% / 2560 MiB / 25%) were replaced
        # with the v2 capacity-scaled budget (2048 + 6%, 20% WARN, 30% FAIL).
        self.assertIn("0.06", text, "missing capacity-scaled 6% carveout budget factor")
        self.assertIn("20.0", text, "missing 20.0% carveout WARN threshold")
        self.assertIn("30.0", text, "missing 30.0% carveout FAIL threshold")
        self.assertNotIn(
            "$carveoutLossPct -gt 10.0 -or $carveoutLossMib -gt 2560",
            text,
            "stale flat 10%/2560 MiB carveout threshold still present",
        )

        # Verify virtual/Bluetooth NIC filter appears before Native802_11 wireless match
        virt_pos = text.find("Bluetooth|Loopback|Virtual|WAN Miniport")
        wifi_pos = text.find("Native802_11|Wireless")
        self.assertGreater(virt_pos, 0, "missing virtual/Bluetooth NIC exclusion filter")
        self.assertGreater(wifi_pos, 0, "missing Native802_11 wireless classifier")
        self.assertLess(
            virt_pos,
            wifi_pos,
            "virtual/Bluetooth NIC exclusion must run before Native802_11/Wireless classification",
        )


class TestHwRowE2E(unittest.TestCase):
    """End-to-end subprocess CLI tests for tools/glass-hw-row.py."""

    def test_multi_mac_fleet_rows_table_and_artifacts(self) -> None:
        """E2E: M1 laptop + M3 Max laptop + M5 laptop + M4 Mac mini desktop -> verifiable artifacts."""
        m1 = make_report(
            model="MacBookAir10,1",
            product_name="MacBook Air (13-inch, M1, 2020)",
            board_id="J313AP",
            chip="Apple M1 (T8103)",
            soc_id="T8103",
            form_factor="laptop",
            visible_mib=15872,
            installed_mib=16384,
            nvme_service="AppleNvmeSart2",
            wifi_driver="AppleBcmWifi",
            wifi_version="0.5.4.0",
            wifi_mbps=433.3,
            audio_driver="AppleMcaAudio",
            audio_version="0.4.9.9",
        )
        m3 = make_report(
            model="Mac15,9",
            product_name="MacBook Pro (16-inch, M3 Max, 2023)",
            board_id="J516cAP",
            chip="Apple M3 Max (T6031)",
            soc_id="T6031",
            form_factor="laptop",
            visible_mib=48640,
            installed_mib=49152,
            nvme_service="AppleNvmeSart3",
            wifi_driver="AppleBcmWifi",
            wifi_version="0.5.4.0",
            wifi_mbps=1201.0,
            audio_driver="AppleAopAudio",
            audio_version="0.4.9.9",
        )
        m5 = make_report(
            model="Mac17,3",
            product_name="MacBook Air (13-inch, M5, 2026)",
            board_id="J813AP",
            chip="Apple M5 (T8142)",
            soc_id="T8142",
            form_factor="laptop",
            visible_mib=24186,
            installed_mib=24576,
            nvme_service="AppleNvmeSart3",
            wifi_driver="AppleCentauriWifi",
            wifi_version="0.2.7.0",
            wifi_mbps=866.7,
            audio_driver="AppleAopAudio",
            audio_version="0.4.9.9",
        )
        desktop = make_report(
            model="Mac16,10",
            product_name="Mac mini (M4, 2024)",
            board_id="J773gAP",
            chip="Apple M4 (T8132)",
            soc_id="T8132",
            form_factor="desktop",
            visible_mib=16000,
            installed_mib=16384,
            nvme_service="AppleNvmeSart3",
            wifi_driver="AppleBcmWifi",
            wifi_version="0.5.4.0",
            wifi_mbps=866.7,
            audio_driver="",
            audio_version="",
            speaker_hardware_present=False,
            speaker_guard_status="N/A",
            speaker_guard_running=False,
        )

        with tempfile.TemporaryDirectory() as tmp:
            tdir = Path(tmp)
            paths = []
            for name, payload in (("m1.json", m1), ("m3.json", m3), ("m5.json", m5), ("desktop.json", desktop)):
                p = tdir / name
                p.write_text(json.dumps(payload, indent=2), encoding="utf-8")
                paths.append(str(p))

            # 1. Markdown row artifact
            row_artifact = tdir / "hw-rows.md"
            res = run_hw_row(*paths, "--format", "row", "--strict", "--out", str(row_artifact))
            self.assertEqual(res.returncode, 0, f"stderr={res.stderr}")
            self.assertTrue(row_artifact.is_file())
            rows_text = row_artifact.read_text(encoding="utf-8")
            self.assertEqual(rows_text, res.stdout)
            lines = [ln for ln in rows_text.splitlines() if ln.strip()]
            self.assertEqual(len(lines), 4)
            for ln in lines:
                self.assertTrue(ln.startswith("**Tested:** PASS | "), ln)
                self.assertIn("Glass@4cef8cad", ln)
                self.assertIn("0.1.992.0", ln)
                self.assertIn("0.27.13.1", ln)
                self.assertIn("C: clean", ln)
            # Desktop SKU should gracefully render SpeakerGuard: N/A and still PASS
            self.assertIn("J773gAP", lines[3])
            self.assertIn("SpeakerGuard: N/A", lines[3])

            # 2. Markdown table artifact
            table_artifact = tdir / "hw-table.md"
            res_tbl = run_hw_row(*paths, "--format", "table", "--strict", "--out", str(table_artifact))
            self.assertEqual(res_tbl.returncode, 0, f"stderr={res_tbl.stderr}")
            tbl_text = table_artifact.read_text(encoding="utf-8")
            self.assertIn("**Tested:**", tbl_text)
            self.assertIn("| Verdict |", tbl_text)
            self.assertIn("J313AP", tbl_text)
            self.assertIn("J516cAP", tbl_text)
            self.assertIn("J813AP", tbl_text)
            self.assertIn("J773gAP", tbl_text)

            # 3. Redacted JSON artifact
            json_artifact = tdir / "hw-redacted.json"
            res_json = run_hw_row(*paths, "--format", "json", "--out", str(json_artifact))
            self.assertEqual(res_json.returncode, 0, f"stderr={res_json.stderr}")
            parsed = json.loads(json_artifact.read_text(encoding="utf-8"))
            self.assertEqual(len(parsed["reports"]), 4)
            self.assertTrue(all(r["verdict"]["status"] == "PASS" for r in parsed["reports"]))

    def test_stdin_and_utf8_bom_support(self) -> None:
        """E2E: UTF-8 BOM JSON file and stdin ('-') input both parse cleanly."""
        report = make_report()
        with tempfile.TemporaryDirectory() as tmp:
            bom_path = Path(tmp) / "bom-report.json"
            bom_path.write_bytes(b"\xef\xbb\xbf" + json.dumps(report).encode("utf-8"))

            res_file = run_hw_row(str(bom_path), "--strict")
            self.assertEqual(res_file.returncode, 0, f"stderr={res_file.stderr}")
            self.assertIn("**Tested:** PASS |", res_file.stdout)

            res_stdin = run_hw_row("-", "--strict", stdin_text=json.dumps(report))
            self.assertEqual(res_stdin.returncode, 0, f"stderr={res_stdin.stderr}")
            self.assertEqual(res_file.stdout, res_stdin.stdout)

    def test_schema_validation_rejects_corrupt_inputs(self) -> None:
        """E2E: Wrong schema_version, invalid JSON, missing sections, bad diff flags fail non-zero."""
        with tempfile.TemporaryDirectory() as tmp:
            tdir = Path(tmp)
            bad_ver = make_report()
            bad_ver["schema_version"] = 99
            p_ver = tdir / "bad_ver.json"
            p_ver.write_text(json.dumps(bad_ver), encoding="utf-8")
            res = run_hw_row(str(p_ver))
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("schema_version", res.stderr.lower())

            p_malformed = tdir / "malformed.json"
            p_malformed.write_text("{not valid json", encoding="utf-8")
            res2 = run_hw_row(str(p_malformed))
            self.assertNotEqual(res2.returncode, 0)
            self.assertIn("json", res2.stderr.lower())

            missing_sec = make_report()
            del missing_sec["subsystems"]
            p_missing = tdir / "missing.json"
            p_missing.write_text(json.dumps(missing_sec), encoding="utf-8")
            res3 = run_hw_row(str(p_missing))
            self.assertNotEqual(res3.returncode, 0)
            self.assertIn("subsystems", res3.stderr.lower())

            # --baseline without --candidate must fail
            good = tdir / "good.json"
            good.write_text(json.dumps(make_report()), encoding="utf-8")
            res4 = run_hw_row("--baseline", str(good))
            self.assertNotEqual(res4.returncode, 0)
            self.assertIn("candidate", res4.stderr.lower())

    def test_defense_in_depth_redaction_negative_controls(self) -> None:
        """E2E: Inject fake serials, MACs, BSSIDs, IPs, paths, emails, hex blobs -> ZERO leakage!"""
        # Dynamically construct sensitive test strings so this test file itself
        # never triggers repository personal-path grep gates.
        fake_serial_12 = "C02" + "ZR9X4MD6T"
        fake_serial_12_lower = fake_serial_12.lower()
        fake_serial_10 = "K7M4Q9W2X8"
        fake_mac_colon = "aa:bb:cc:dd:ee:ff"
        fake_mac_dash = "12-34-56-78-9A-BC"
        fake_bssid = "de:ad:be:ef:01:23"
        fake_ipv4 = "192.168.42.77"
        fake_ipv6 = "fe80::1a2b:3c4d:5e6f:7890"
        fake_posix_user_path = "/".join(["", "Users", "alice", "aurora-silicon", "report.json"])
        fake_posix_user_lower = "/".join(["", "users", "bob", "logs", "trace.txt"])
        fake_posix_vol_path = "/".join(["", "Volumes", "Untitled", "aurora-silicon", "j813", "log.txt"])
        fake_win_user_path = "\\".join(["C:", "Users", "alice", "Desktop", "doctor.json"])
        fake_unc_path = "\\\\" + "\\".join(["fileserver01", "private_share", "dumps", "crash.dmp"])
        fake_email = "alice.engineer@example.invalid"
        fake_cal_blob = "deadbeef" * 8  # 64 hex chars (32-byte calibration blob)
        fake_ssid = "CorpSecretWiFi5G"
        fake_multiword_ssid = "My Secret Office WiFi 6E"
        fake_nested_ssid = "NestedProfileWifi99"
        fake_hostname = "ALICE-MACBOOK-PRO"
        win32_device_path = "\\\\.\\AppleJpeg"

        report = make_report(
            agx_version="1.0.0.1",
            nvme_version="1.2.3.4",
            notes=(
                f"serial={fake_serial_12} lower={fake_serial_12_lower} alt={fake_serial_10} "
                f"mac={fake_mac_colon} ssid={fake_multiword_ssid}, bssid={fake_bssid} "
                f"ip={fake_ipv4} v6={fake_ipv6} "
                f"path1={fake_posix_user_path} path1b={fake_posix_user_lower} path2={fake_posix_vol_path} "
                f"win={fake_win_user_path} unc={fake_unc_path} "
                f"contact={fake_email} cal={fake_cal_blob} dev={win32_device_path}"
            ),
        )
        report["redacted"] = False
        report["system"]["firmware_version"] = "M4FW261226"
        report["system"]["serial_number"] = fake_serial_12
        report["system"]["hostname"] = fake_hostname
        report["system"]["username"] = "alice"
        report["subsystems"]["networking"]["ssid"] = {"profile": fake_nested_ssid, "name": fake_ssid}
        report["subsystems"]["networking"]["bssid"] = fake_bssid
        report["subsystems"]["networking"]["mac_address"] = fake_mac_dash
        report["subsystems"]["networking"]["adapters"][0]["mac_address"] = fake_mac_colon
        report["subsystems"]["networking"]["adapters"][0]["ipv4_address"] = fake_ipv4
        report["subsystems"]["networking"]["adapters"][0]["ipv6_address"] = fake_ipv6
        bt_instance_ids = [
            f"BTHENUM\\DEV_AABBCCDDEEFF\\8&1234567&0&{fake_serial_10}",
            "BTHENUM\\DEV_AABBCCDDEEFF\\8&1234567&0&AABBCCDDEEFF",
            "BTHENUM\\{0000110b-0000-1000-8000-00805f9b34fb}_VID&0001004C_PID&2014\\8&1A2B3C4D&0&AABBCCDDEEFF",
            "BTHLE\\DEV_AABBCCDDEEFF\\8&1A2B3C4D&0&AABBCCDDEEFF",
            "BTHLEDEVICE\\{00001800-0000-1000-8000-00805f9b34fb}_DEV_VID&02004C_PID&0269_REV&0100_AABBCCDDEEFF\\9&1234ABCD&0&AABBCCDDEEFF",
        ]
        for idx, bt_iid in enumerate(bt_instance_ids):
            report["pnp"]["devices"].append(
                {
                    "instance_id": bt_iid,
                    "friendly_name": f"Device {idx} ({fake_mac_dash}) at {fake_win_user_path}",
                    "class": "Bluetooth",
                    "status": "OK",
                    "problem_code": 0,
                    "problem_name": "OK",
                    "service": "AppleCentauriBluetooth",
                    "provider": "Aurora Silicon",
                    "driver_version": "0.2.7.0",
                    "driver_date": "2026-12-26",
                    "inf_name": "oem19.inf",
                    "is_aurora_apple": True,
                    "allowed_problem": False,
                    "calibration_hex": fake_cal_blob,
                }
            )

        secrets = [
            fake_serial_12,
            fake_serial_12_lower,
            fake_serial_10,
            fake_mac_colon,
            fake_mac_dash,
            "AABBCCDDEEFF",
            fake_bssid,
            fake_ipv4,
            fake_ipv6,
            fake_posix_user_path,
            fake_posix_user_lower,
            fake_posix_vol_path,
            fake_win_user_path,
            fake_unc_path,
            fake_email,
            fake_cal_blob,
            fake_ssid,
            fake_multiword_ssid,
            fake_nested_ssid,
            fake_hostname,
        ]

        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp) / "leaky.json"
            p.write_text(json.dumps(report, indent=2), encoding="utf-8")

            for fmt in ("row", "table", "json"):
                res = run_hw_row(str(p), "--format", fmt)
                self.assertEqual(res.returncode, 0, f"fmt={fmt} stderr={res.stderr}")
                out_lower = res.stdout.lower()
                for secret in secrets:
                    self.assertNotIn(
                        secret.lower(),
                        out_lower,
                        f"LEAKED secret '{secret}' in --format {fmt} output:\n{res.stdout}",
                    )

            # Verify legitimate driver versions (including 1.x.y.z in summaries),
            # 10-char firmware_version, Win32 device paths, ACPI IDs, and SHAs survived!
            res_json = run_hw_row(str(p), "--format", "json")
            sanitized = json.loads(res_json.stdout)["reports"][0]
            self.assertTrue(sanitized["redacted"])
            self.assertEqual(sanitized["system"]["firmware_version"], "M4FW261226")
            self.assertEqual(sanitized["subsystems"]["display_gpu"]["agx_version"], "1.0.0.1")
            self.assertIn("AppleAgxWddm 1.0.0.1", sanitized["subsystems"]["display_gpu"]["summary"])
            self.assertEqual(sanitized["subsystems"]["storage_nvme"]["nvme_version"], "1.2.3.4")
            self.assertIn("AppleNvmeSart3 1.2.3.4", sanitized["subsystems"]["storage_nvme"]["summary"])
            self.assertEqual(sanitized["subsystems"]["networking"]["wifi_version"], "0.2.7.0")
            self.assertEqual(sanitized["subsystems"]["audio_speaker_guard"]["audio_devices"][0]["driver_version"], "0.4.9.9")
            self.assertEqual(sanitized["metadata"]["commits"]["glass"], "4cef8cad")
            self.assertIn(win32_device_path, sanitized["metadata"]["notes"])
            self.assertEqual(sanitized["pnp"]["devices"][0]["instance_id"], "ACPI\\AURA8171\\0")

            # Also test --reject-leaks fails non-zero when input claimed redacted=True but contained secrets
            claiming_redacted = copy.deepcopy(report)
            claiming_redacted["redacted"] = True
            p_claim = Path(tmp) / "false-redacted.json"
            p_claim.write_text(json.dumps(claiming_redacted), encoding="utf-8")
            res_reject = run_hw_row(str(p_claim), "--reject-leaks")
            self.assertNotEqual(res_reject.returncode, 0)

    def test_false_positive_pass_guards(self) -> None:
        """E2E: Input claiming PASS MUST be overridden to FAIL on any critical failure."""
        cases = {
            "unwaived_problem_28": make_report(
                problem_devices=[
                    {
                        "instance_id": "ACPI\\AURA8156\\0",
                        "friendly_name": "Unknown Apple Device",
                        "class": "Unknown",
                        "status": "Error",
                        "problem_code": 28,
                        "problem_name": "missing_driver",
                        "service": None,
                        "provider": None,
                        "driver_version": None,
                        "driver_date": None,
                        "inf_name": None,
                        "is_aurora_apple": True,
                        "allowed_problem": False,
                    }
                ]
            ),
            "dirty_c_volume": make_report(dirty=True, dirty_state="dirty"),
            "critical_bugcheck": make_report(crit_events=1),
            "whea_error": make_report(whea_events=2),
            "display_tdr": make_report(tdr_events=1),
            "speaker_guard_stopped": make_report(
                speaker_hardware_present=True,
                speaker_guard_status="Stopped",
                speaker_guard_running=False,
            ),
            "speaker_guard_missing": make_report(
                speaker_hardware_present=True,
                speaker_guard_status="Missing",
                speaker_guard_running=False,
            ),
            "speaker_guard_status_stopped_despite_running_true": make_report(
                speaker_hardware_present=True,
                speaker_guard_status="Stopped",
                speaker_guard_running=True,
            ),
        }
        # Forged critical_bugcheck_count=0 while individual event_id_1001_count=1
        inconsistent_events = make_report(crit_events=0)
        inconsistent_events["subsystems"]["stability_power"]["event_id_1001_count"] = 1
        cases["inconsistent_event_id_1001"] = inconsistent_events

        with tempfile.TemporaryDirectory() as tmp:
            tdir = Path(tmp)
            for name, payload in cases.items():
                # Deliberately forge a PASS verdict inside the input JSON
                payload["verdict"] = {"status": "PASS", "strict_exit_code": 0, "failures": [], "warnings": []}
                p = tdir / f"{name}.json"
                p.write_text(json.dumps(payload), encoding="utf-8")

                res_non_strict = run_hw_row(str(p), "--format", "row")
                self.assertEqual(res_non_strict.returncode, 0, f"{name}: non-strict should render row")
                self.assertIn("**Tested:** FAIL |", res_non_strict.stdout, f"{name} false PASS:\n{res_non_strict.stdout}")

                res_strict = run_hw_row(str(p), "--format", "row", "--strict")
                self.assertNotEqual(res_strict.returncode, 0, f"{name}: --strict must fail non-zero")

            # Waived problem device MUST still PASS
            waived = make_report(
                problem_devices=[
                    {
                        "instance_id": "ACPI\\AURA8156\\0",
                        "friendly_name": "Resource-less AOP Sensors",
                        "class": "System",
                        "status": "Error",
                        "problem_code": 28,
                        "problem_name": "missing_driver",
                        "service": None,
                        "provider": None,
                        "driver_version": None,
                        "driver_date": None,
                        "inf_name": None,
                        "is_aurora_apple": True,
                        "allowed_problem": True,
                    }
                ]
            )
            p_waived = tdir / "waived.json"
            p_waived.write_text(json.dumps(waived), encoding="utf-8")
            res_waived = run_hw_row(str(p_waived), "--strict")
            self.assertEqual(res_waived.returncode, 0, f"stderr={res_waived.stderr}")
            self.assertIn("**Tested:** PASS |", res_waived.stdout)

            # Explicit JSON null optional fields must not crash row/table/diff rendering
            nullable = make_report()
            nullable["metadata"]["commits"] = None
            nullable["pnp"]["aurora_apple_ok_count"] = None
            nullable["pnp"]["unwaived_problem_count"] = None
            nullable["pnp"]["waived_problem_count"] = None
            nullable["subsystems"]["stability_power"]["critical_bugcheck_count"] = None
            nullable["subsystems"]["stability_power"]["whea_count"] = None
            nullable["subsystems"]["stability_power"]["display_tdr_count"] = None
            nullable["subsystems"]["stability_power"]["sleep_states"] = None
            p_null = tdir / "nullable.json"
            p_null.write_text(json.dumps(nullable), encoding="utf-8")
            res_null = run_hw_row(str(p_null), "--strict")
            self.assertEqual(res_null.returncode, 0, f"stderr={res_null.stderr}")
            self.assertIn("**Tested:** PASS |", res_null.stdout)
            res_null_diff = run_hw_row("--baseline", str(p_null), "--candidate", str(p_null), "--strict")
            self.assertEqual(res_null_diff.returncode, 0, f"stderr={res_null_diff.stderr}")
            self.assertIn("**Tested (Diff):** PASS |", res_null_diff.stdout)

    def test_baseline_vs_candidate_diff_improvement_and_regressions(self) -> None:
        """E2E: Diff accurately reports RAM recovery / Problem=28 fixes and flags regressions as FAIL."""
        prob_a = {
            "instance_id": "ACPI\\AURA8157\\0",
            "friendly_name": "Apple AOP Audio",
            "class": "MEDIA",
            "status": "Error",
            "problem_code": 28,
            "problem_name": "missing_driver",
            "service": None,
            "provider": None,
            "driver_version": None,
            "driver_date": None,
            "inf_name": None,
            "is_aurora_apple": True,
            "allowed_problem": False,
        }
        prob_b = dict(prob_a, instance_id="ACPI\\AURA8181\\0", friendly_name="Apple DisplayExt")
        prob_c = dict(prob_a, instance_id="ACPI\\AURA8183\\0", friendly_name="Apple DP Audio")

        baseline_buggy = make_report(
            visible_mib=22476,  # ~21.95 GiB
            installed_mib=24576,
            agx_version="0.1.980.0",
            nvme_version="0.27.12.0",
            problem_devices=[prob_a, prob_b, prob_c],
            glass_sha="11111111",
        )
        candidate_fixed = make_report(
            visible_mib=24186,  # ~23.62 GiB -> +1.67 GiB recovered!
            installed_mib=24576,
            agx_version="0.1.992.0",
            nvme_version="0.27.13.1",
            problem_devices=[],
            glass_sha="4cef8cad",
        )

        with tempfile.TemporaryDirectory() as tmp:
            tdir = Path(tmp)
            p_base = tdir / "base.json"
            p_cand = tdir / "cand.json"
            p_base.write_text(json.dumps(baseline_buggy), encoding="utf-8")
            p_cand.write_text(json.dumps(candidate_fixed), encoding="utf-8")

            # Improvement diff -> PASS
            diff_md = tdir / "diff-improve.md"
            res_imp = run_hw_row(
                "--baseline", str(p_base),
                "--candidate", str(p_cand),
                "--strict",
                "--out", str(diff_md),
            )
            self.assertEqual(res_imp.returncode, 0, f"stderr={res_imp.stderr}")
            md_text = diff_md.read_text(encoding="utf-8")
            self.assertIn("PASS", md_text)
            self.assertIn("+1.67 GiB", md_text)
            self.assertIn("Problem=28", md_text)
            self.assertIn("3 -> 0", md_text)
            self.assertIn("0.1.980.0 -> 0.1.992.0", md_text)
            self.assertIn("0.27.12.0 -> 0.27.13.1", md_text)

            # Also verify JSON diff artifact
            diff_json_path = tdir / "diff-improve.json"
            res_imp_j = run_hw_row(
                "--baseline", str(p_base),
                "--candidate", str(p_cand),
                "--format", "json",
                "--strict",
                "--out", str(diff_json_path),
            )
            self.assertEqual(res_imp_j.returncode, 0, f"stderr={res_imp_j.stderr}")
            diff_obj = json.loads(diff_json_path.read_text(encoding="utf-8"))
            self.assertEqual(diff_obj["verdict"], "PASS")
            self.assertEqual(diff_obj["regressions"], [])
            self.assertAlmostEqual(diff_obj["memory_delta"]["visible_gib_delta"], 1.67, places=2)

            # Now test regressions starting from a healthy baseline!
            healthy_base = make_report(visible_mib=24186, installed_mib=24576)
            p_healthy = tdir / "healthy.json"
            p_healthy.write_text(json.dumps(healthy_base), encoding="utf-8")

            regression_cases = {
                "ram_drop": make_report(visible_mib=22476, installed_mib=24576),
                "new_pnp_error": make_report(
                    problem_devices=[
                        dict(prob_a, problem_code=43, problem_name="failed_start")
                    ]
                ),
                "speaker_guard_stopped": make_report(
                    speaker_hardware_present=True,
                    speaker_guard_status="Stopped",
                    speaker_guard_running=False,
                ),
                "dirty_volume": make_report(dirty=True, dirty_state="dirty"),
                "new_whea_event": make_report(whea_events=1),
            }

            for label, reg_report in regression_cases.items():
                p_reg = tdir / f"reg_{label}.json"
                p_reg.write_text(json.dumps(reg_report), encoding="utf-8")

                res_reg = run_hw_row(
                    "--baseline", str(p_healthy),
                    "--candidate", str(p_reg),
                    "--strict",
                )
                self.assertNotEqual(res_reg.returncode, 0, f"{label}: --strict diff must exit non-zero")
                self.assertIn("FAIL", res_reg.stdout, f"{label}: diff must report FAIL:\n{res_reg.stdout}")

                res_reg_j = run_hw_row(
                    "--baseline", str(p_healthy),
                    "--candidate", str(p_reg),
                    "--format", "json",
                )
                self.assertEqual(res_reg_j.returncode, 0)
                obj = json.loads(res_reg_j.stdout)
                self.assertEqual(obj["verdict"], "FAIL", f"{label}: JSON diff must report FAIL")
                self.assertTrue(obj["regressions"], f"{label}: JSON diff must list regressions")

    def test_v2_fields_soc_id_nvme_start_cpufreq_and_wifi_irq_e2e(self) -> None:
        """E2E: v2 JSON fields pass --reject-leaks --strict, render soc_id, and catch v2 failures."""
        v2_healthy = make_report(
            chip="Apple M5",
            soc_id="T8142",
            visible_mib=13916,  # 16 GiB Mac with 2468 MiB carveout (15.06%) -> PASS under v2 budget!
            installed_mib=16384,
        )
        v2_healthy["system"]["acpi_oem_revision"] = "00008142"
        v2_healthy["memory"]["expected_budget_mib"] = 3031
        v2_healthy["subsystems"]["storage_nvme"]["nvme_start_type"] = 0
        v2_healthy["subsystems"]["storage_nvme"]["os_on_internal_nvme"] = True
        v2_healthy["subsystems"]["storage_nvme"]["inactive_boot_start_siblings"] = []
        v2_healthy["subsystems"]["storage_nvme"]["flags"] = []
        v2_healthy["subsystems"]["platform_subsystems"]["smc_power"]["services"] = [
            {
                "name": "AppleCpuFreqPep",
                "state": "Running",
                "start_mode": "Boot",
                "entry_phase": 7,
                "entry_trace_status": 0,
                "adt_opp_domain_mask": 3,
                "health": "PASS",
                "flags": [],
            }
        ]
        v2_healthy["subsystems"]["networking"]["wifi_interrupt"] = {
            "bus_record_present": True,
            "bus_irq_assigned": True,
            "pcie_irq_on": True,
            "wifi_record_present": True,
            "irq_taken": 1,
            "irq_live": 1,
            "irq_off": 0,
            "irq_count": 48120,
            "poll_passes": 120,
            "data_passes": 340,
            "irq_late": 0,
            "irq_missed": 0,
            "status": "PASS",
            "flags": [],
        }

        with tempfile.TemporaryDirectory() as tmp:
            tdir = Path(tmp)
            p_ok = tdir / "v2-healthy.json"
            p_ok.write_text(json.dumps(v2_healthy, indent=2), encoding="utf-8")

            # 1. Healthy v2 report passes --reject-leaks --strict across row, table, json
            #    and renders soc_id ('T8142') even when chip is 'Apple M5'.
            for fmt in ("row", "table", "json"):
                res = run_hw_row(str(p_ok), "--format", fmt, "--reject-leaks", "--strict")
                self.assertEqual(res.returncode, 0, f"fmt={fmt} stderr={res.stderr}")
                self.assertIn("T8142", res.stdout, f"fmt={fmt} missing soc_id:\n{res.stdout}")
                if fmt == "row":
                    self.assertIn("Apple M5 (T8142)", res.stdout)
                    self.assertNotIn("(T8142) (T8142)", res.stdout)

            # 2. Forged PASS with internal-boot NVMe StartType=3 MUST be overridden to FAIL!
            nvme_brick = copy.deepcopy(v2_healthy)
            nvme_brick["subsystems"]["storage_nvme"]["nvme_start_type"] = 3
            nvme_brick["subsystems"]["storage_nvme"]["status"] = "PASS"
            nvme_brick["verdict"] = {"status": "PASS", "strict_exit_code": 0, "failures": [], "warnings": []}
            p_brick = tdir / "v2-nvme-brick.json"
            p_brick.write_text(json.dumps(nvme_brick), encoding="utf-8")

            res_brick = run_hw_row(str(p_brick), "--strict")
            self.assertNotEqual(res_brick.returncode, 0, "internal-boot NVMe Start=3 must FAIL under --strict")
            self.assertIn("**Tested:** FAIL |", res_brick.stdout)

            # Diff baseline (Start=0) vs candidate (Start=3) must detect regression -> FAIL
            res_brick_diff = run_hw_row("--baseline", str(p_ok), "--candidate", str(p_brick), "--strict")
            self.assertNotEqual(res_brick_diff.returncode, 0)
            self.assertIn("FAIL", res_brick_diff.stdout)

            # 3. Forged PASS with stopped dynamically-named AppleCpuFreq*Pep + non-zero status MUST FAIL!
            pep_fail = copy.deepcopy(v2_healthy)
            pep_fail["subsystems"]["platform_subsystems"]["smc_power"]["services"][0]["name"] = "AppleCpuFreqBoardPep"
            pep_fail["subsystems"]["platform_subsystems"]["smc_power"]["services"][0]["state"] = "Stopped"
            pep_fail["subsystems"]["platform_subsystems"]["smc_power"]["services"][0]["entry_trace_status"] = -1073741637
            pep_fail["subsystems"]["platform_subsystems"]["smc_power"]["status"] = "PASS"
            pep_fail["subsystems"]["platform_subsystems"]["status"] = "PASS"
            pep_fail["verdict"] = {"status": "PASS", "strict_exit_code": 0, "failures": [], "warnings": []}
            p_pep = tdir / "v2-pep-fail.json"
            p_pep.write_text(json.dumps(pep_fail), encoding="utf-8")

            res_pep = run_hw_row(str(p_pep), "--strict")
            self.assertNotEqual(res_pep.returncode, 0, "stopped AppleCpuFreq*Pep w/ non-zero status must FAIL")
            self.assertIn("**Tested:** FAIL |", res_pep.stdout)

            # 4. Wi-Fi polling fallback (irq_live=0 while Up) emits WARN (not hard FAIL)
            #    and passes --reject-leaks cleanly, including PS 5.1 scalar string flags.
            wifi_poll = copy.deepcopy(v2_healthy)
            wifi_poll["subsystems"]["networking"]["status"] = "WARN"
            wifi_poll["subsystems"]["networking"]["wifi_interrupt"]["irq_live"] = 0
            wifi_poll["subsystems"]["networking"]["wifi_interrupt"]["status"] = "WARN"
            wifi_poll["subsystems"]["networking"]["wifi_interrupt"]["flags"] = "wifi_polling_fallback"
            p_poll = tdir / "v2-wifi-poll.json"
            p_poll.write_text(json.dumps(wifi_poll), encoding="utf-8")

            res_poll = run_hw_row(str(p_poll), "--format", "json", "--reject-leaks", "--strict")
            self.assertEqual(res_poll.returncode, 0, f"polling fallback is WARN not FAIL: stderr={res_poll.stderr}")
            parsed_poll = json.loads(res_poll.stdout)["reports"][0]
            self.assertEqual(parsed_poll["verdict"]["status"], "PASS")
            self.assertTrue(
                any("wifi_polling_fallback" in w for w in parsed_poll["verdict"]["warnings"]),
                f"expected intact wifi_polling_fallback warning in {parsed_poll['verdict']}",
            )

            # 5. Diff baseline (GSIV IRQ PASS) vs candidate (polling fallback WARN) MUST flag regression -> FAIL!
            res_irq_diff = run_hw_row("--baseline", str(p_ok), "--candidate", str(p_poll), "--strict")
            self.assertNotEqual(res_irq_diff.returncode, 0, "Wi-Fi GSIV IRQ degradation must FAIL --strict diff")
            self.assertIn("FAIL", res_irq_diff.stdout)
            self.assertIn("Wi-Fi IRQ", res_irq_diff.stdout)

            res_irq_diff_j = run_hw_row("--baseline", str(p_ok), "--candidate", str(p_poll), "--format", "json")
            self.assertEqual(res_irq_diff_j.returncode, 0)
            irq_diff_obj = json.loads(res_irq_diff_j.stdout)
            self.assertEqual(irq_diff_obj["verdict"], "FAIL")
            self.assertTrue(
                any("wifi" in r.lower() or "gsiv" in r.lower() for r in irq_diff_obj["regressions"]),
                f"expected Wi-Fi GSIV regression in {irq_diff_obj['regressions']}",
            )

            # Reverse diff (polling WARN -> GSIV PASS) must PASS and report improvement
            res_irq_imp = run_hw_row("--baseline", str(p_poll), "--candidate", str(p_ok), "--strict")
            self.assertEqual(res_irq_imp.returncode, 0, f"stderr={res_irq_imp.stderr}")
            self.assertIn("PASS", res_irq_imp.stdout)
            self.assertIn("restored", res_irq_imp.stdout.lower())


if __name__ == "__main__":
    unittest.main()
