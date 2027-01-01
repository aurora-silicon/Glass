#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Defense-in-depth redactor, hardware-validation row renderer, and diff tool.

Consumes schema-v1 JSON reports produced by tools/glass-bringup-doctor.ps1,
validates schema integrity, recursively scrubs sensitive identifiers (Apple
serial numbers, MAC addresses, BSSIDs, SSIDs, IPv4/IPv6 literals, local/UNC
paths, email addresses, hostnames, usernames, and hex calibration blobs),
independently recomputes PASS/FAIL verdicts, and renders standardized Aurora
Markdown '**Tested:**' hardware-validation rows, tables, or baseline-vs-
candidate regression diffs.

Zero external dependencies (Python 3 standard library only).
"""

from __future__ import annotations

import argparse
import copy
import ipaddress
import json
from pathlib import Path
import re
import sys
from typing import Any


SCHEMA_VERSION = 1
TOOL_NAME = "glass-hw-row"

REQUIRED_TOP_SECTIONS = ("system", "memory", "pnp", "subsystems")
REQUIRED_SUBSYSTEMS = (
    "display_gpu",
    "storage_nvme",
    "networking",
    "audio_speaker_guard",
    "stability_power",
)

# Keys whose values are ALWAYS scrubbed regardless of pattern matching.
SENSITIVE_EXACT_KEYS = frozenset({
    "serial",
    "serial_number",
    "identifying_number",
    "uuid",
    "system_uuid",
    "hostname",
    "computer_name",
    "username",
    "user_name",
    "ssid",
    "bssid",
    "mac",
    "mac_address",
    "physical_address",
    "ip",
    "ip_address",
    "ipv4",
    "ipv4_address",
    "ipv6",
    "ipv6_address",
    "gateway",
    "default_gateway",
    "dns",
    "dns_servers",
    "calibration_hex",
    "calibration_blob",
    "msrk",
    "mesacal",
    "wifi_password",
    "psk",
    "passphrase",
    "private_key",
})

VERSION_FIELD_KEYS = frozenset({
    "driver_version",
    "os_version",
    "os_build",
    "firmware_version",
    "bios_version",
    "version",
    "agx_version",
    "nvme_version",
    "wifi_version",
})

COMMIT_FIELD_KEYS = frozenset({"glass", "aura", "mu", "mesa"})

# Patterns constructed to avoid embedding literal local user/volume paths.
POSIX_LOCAL_PATH_RE = re.compile(
    r"(?i)(?<![A-Za-z0-9_])/(?:Users|Volumes|home|private/var)/[^\s\"'<>|,;)\]}]+"
)
WIN_USER_PATH_RE = re.compile(
    r"(?i)\b[A-Z]:\\(?:Users|Documents and Settings)\\[^\s\"'<>|,;)\]}]+"
)
UNC_PATH_RE = re.compile(
    r"(?i)(?<![A-Za-z0-9_\\])\\\\(?!\.(?:\\))[A-Za-z0-9._-]+\\[^\s\"'<>|,;)\]}]+"
)
EMAIL_RE = re.compile(
    r"(?i)\b[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}\b"
)
MAC_COLON_DASH_RE = re.compile(
    r"(?i)\b(?:[0-9A-F]{2}[:-]){5}[0-9A-F]{2}\b"
)
MAC_CISCO_DOT_RE = re.compile(
    r"(?i)\b(?:[0-9A-F]{4}\.){2}[0-9A-F]{4}\b"
)
BTH_MAC_TOKEN_RE = re.compile(
    r"(?i)(DEV_|_|&)([0-9A-F]{12})(?=[\\&_]|$)"
)
LABELED_SSID_RE = re.compile(
    r"(?i)\b(ssid)\s*([:=])\s*(?!<redacted)([^,;|\"'\r\n]+?)(?=\s+[A-Za-z0-9_]+\s*[:=]|[,;|\"'\r\n]|$)"
)
LABELED_SECRET_RE = re.compile(
    r"(?i)\b(serial(?:_number)?|sn|bssid|mac|ip|ipv4|ipv6)\s*([:=])\s*([^\s,;\"'<>|]+)"
)
HEX_BLOB_CONTIGUOUS_RE = re.compile(r"\b[0-9A-Fa-f]{32,}\b")
HEX_BLOB_DELIMITED_RE = re.compile(r"\b(?:[0-9A-Fa-f]{2}[\s:-]){15,}[0-9A-Fa-f]{2}\b")
CLASSIC_APPLE_SERIAL_RE = re.compile(
    r"(?i)\b(?:C02|C07|C1M|C2Q|DLX|DMP|FVF|FVG|FVH|FVW|FX[A-Z]|G0[A-Z]|G8[A-Z]|H0[A-Z]|H2[A-Z]|YM[0-9])[A-HJ-NP-Z0-9]{8,10}\b"
)
RANDOMIZED_APPLE_SERIAL_RE = re.compile(
    r"\b(?=[A-Z0-9]{10}\b)(?=(?:[0-9]*[A-Z]){3})(?=(?:[A-Z]*[0-9]){2})[A-HJ-NP-Z0-9]{10}\b"
)
IPV4_CANDIDATE_RE = re.compile(
    r"(?<![\d.A-Za-z_])([1-9]\d{0,2}\.\d{1,3}\.\d{1,3}\.\d{1,3})(?![\d.])"
)
IPV6_CANDIDATE_RE = re.compile(
    r"(?<![0-9A-Fa-f:])([0-9A-Fa-f:]{2,39}(?:%[A-Za-z0-9._-]+)?)(?![0-9A-Fa-f:])"
)
VERSION_CONTEXT_RE = re.compile(
    r"(?i)(?:\b(?:Apple[A-Za-z0-9_]*|Aurora[A-Za-z0-9_]*|AgxWddm|AicHal|Centauri[A-Za-z0-9_]*|DriverVer|version|ver|fw|firmware|build|win11|windows)\s*[=:\s]\s*(?:[0-9.]+\s*->\s*|none\s*->\s*)?|\bv)$"
)

SAFE_10CHAR_TOKENS = frozenset({
    "WIN11ARM64",
    "SMBIOSBIOS",
    "APPLEAUDIO",
    "AURORAGPU0",
})


class DoctorError(Exception):
    """Raised on schema, input, or fail-closed redaction errors."""


def _is_int(value: Any) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


def _is_num(value: Any) -> bool:
    return isinstance(value, (int, float)) and not isinstance(value, bool)


def _ensure_list(container: dict[str, Any], key: str, context: str) -> list[Any]:
    val = container.get(key)
    if val is None:
        container[key] = []
        return container[key]
    if isinstance(val, list):
        return val
    # Tolerate PowerShell 5.1 ConvertTo-Json single-element unwrap if a dict was emitted.
    if isinstance(val, dict):
        container[key] = [val]
        return container[key]
    raise DoctorError(f"{context}.{key} must be a list (got {type(val).__name__})")


def validate_and_normalize_report(raw: Any, source_label: str) -> dict[str, Any]:
    """Validate schema-v1 structure and normalize optional fields."""
    if not isinstance(raw, dict):
        raise DoctorError(f"{source_label}: top-level JSON must be an object")

    ver = raw.get("schema_version")
    if not _is_int(ver) or ver != SCHEMA_VERSION:
        raise DoctorError(
            f"{source_label}: unsupported schema_version={ver!r} (expected {SCHEMA_VERSION})"
        )

    for sec in REQUIRED_TOP_SECTIONS:
        if not isinstance(raw.get(sec), dict):
            raise DoctorError(f"{source_label}: missing or invalid '{sec}' section")

    subs = raw["subsystems"]
    for sub_name in REQUIRED_SUBSYSTEMS:
        if not isinstance(subs.get(sub_name), dict):
            raise DoctorError(
                f"{source_label}: missing or invalid 'subsystems.{sub_name}' section"
            )

    report = copy.deepcopy(raw)
    if report.get("metadata") is None:
        report["metadata"] = {}
    if not isinstance(report["metadata"], dict):
        raise DoctorError(f"{source_label}: 'metadata' must be an object")
    if report["metadata"].get("commits") is None:
        report["metadata"]["commits"] = {}
    if not isinstance(report["metadata"]["commits"], dict):
        raise DoctorError(f"{source_label}: 'metadata.commits' must be an object")

    pnp = report["pnp"]
    _ensure_list(pnp, "devices", f"{source_label}.pnp")
    _ensure_list(pnp, "problem_devices", f"{source_label}.pnp")
    for idx, dev in enumerate(pnp["devices"]):
        if not isinstance(dev, dict):
            raise DoctorError(f"{source_label}.pnp.devices[{idx}] must be an object")
        if "problem_code" in dev and dev["problem_code"] is not None and not _is_int(dev["problem_code"]):
            raise DoctorError(f"{source_label}.pnp.devices[{idx}].problem_code must be an integer")

    mem = report["memory"]
    if "total_visible_mib" in mem and mem["total_visible_mib"] is not None and not _is_num(mem["total_visible_mib"]):
        raise DoctorError(f"{source_label}.memory.total_visible_mib must be numeric")

    stab = report["subsystems"]["stability_power"]
    if stab.get("sleep_states") is None:
        stab["sleep_states"] = {}
    for k in (
        "critical_bugcheck_count",
        "event_id_41_count",
        "event_id_1001_count",
        "event_id_6008_count",
        "whea_count",
        "display_tdr_count",
    ):
        v = stab.get(k)
        if v is None:
            continue
        if not _is_int(v) or v < 0:
            raise DoctorError(f"{source_label}.subsystems.stability_power.{k} must be a non-negative integer")

    return report


def _redact_ipv6_match(match: re.Match[str], findings: list[tuple[str, str]], path: str) -> str:
    token = match.group(1)
    if ":" not in token:
        return token
    base = token.split("%", 1)[0]
    # Require either compressed '::' with at least one hex digit or >= 3 colons
    # so HH:MM:SS timestamps and bare '::' operators are never misclassified.
    if "::" in base:
        if not any(ch in "0123456789abcdefABCDEF" for ch in base):
            return token
    else:
        if base.count(":") < 4:
            return token
    try:
        ipaddress.IPv6Address(base)
    except ValueError:
        return token
    findings.append((path, "ipv6"))
    return "<redacted-ip>"


def _is_version_context(text: str, start_idx: int, token: str) -> bool:
    if token.startswith(("192.168.", "169.254.")):
        return False
    prefix = text[max(0, start_idx - 48) : start_idx]
    return bool(VERSION_CONTEXT_RE.search(prefix))


def _redact_ipv4_match(text: str, match: re.Match[str], findings: list[tuple[str, str]], path: str) -> str:
    token = match.group(1)
    try:
        ipaddress.IPv4Address(token)
    except ValueError:
        return token
    if _is_version_context(text, match.start(1), token):
        return token
    findings.append((path, "ipv4"))
    return "<redacted-ip>"


def _redact_instance_id_segments(text: str, findings: list[tuple[str, str]], path: str) -> str:
    parts = text.split("\\")
    if len(parts) < 3:
        return text
    bus = parts[0].upper()
    if bus in (
        "USB",
        "USBSTOR",
        "HID",
        "BTH",
        "BTHENUM",
        "BTHLE",
        "BTHLEDEVICE",
        "STORAGE",
        "SCSI",
        "DISPLAY",
        "WPD",
    ):
        tail = parts[2]
        if tail and not tail.startswith("<redacted"):
            if "&" in tail:
                subparts = tail.split("&")
                changed = False
                for idx, sp in enumerate(subparts):
                    if sp.startswith("<redacted"):
                        continue
                    if re.fullmatch(r"[0-9A-Fa-f]{12}", sp):
                        subparts[idx] = "<redacted-mac>"
                        findings.append((path, "instance_id_mac"))
                        changed = True
                    elif RANDOMIZED_APPLE_SERIAL_RE.fullmatch(sp) or CLASSIC_APPLE_SERIAL_RE.fullmatch(sp):
                        subparts[idx] = "<redacted-serial>"
                        findings.append((path, "instance_id_serial"))
                        changed = True
                if changed:
                    parts[2] = "&".join(subparts)
                    return "\\".join(parts)
            elif len(tail) > 4:
                parts[2] = "<redacted-serial>"
                findings.append((path, "instance_id_serial"))
                return "\\".join(parts)
    return text


def redact_string(
    value: str,
    *,
    key: str,
    path: str,
    findings: list[tuple[str, str]],
    in_commits: bool = False,
) -> str:
    """Scrub sensitive tokens from a single string with field-context awareness."""
    if not value:
        return value

    key_lower = key.lower()
    if key_lower in SENSITIVE_EXACT_KEYS:
        if value.startswith("<redacted"):
            return value
        findings.append((path, f"sensitive_key:{key_lower}"))
        return "<redacted>"

    is_version = key_lower in VERSION_FIELD_KEYS
    is_commit = in_commits and key_lower in COMMIT_FIELD_KEYS

    if is_commit:
        trimmed = value.strip()
        if re.fullmatch(r"[0-9A-Fa-f]{7,40}", trimmed):
            return trimmed.lower()
        # Non-SHA string placed in commit field: still scrub paths/secrets!

    out = value

    if key_lower == "instance_id":
        out = _redact_instance_id_segments(out, findings, path)

    def _sub(pattern: re.Pattern[str], repl: str, rule: str) -> None:
        nonlocal out
        new_out, count = pattern.subn(repl, out)
        if count > 0:
            findings.append((path, rule))
            out = new_out

    _sub(POSIX_LOCAL_PATH_RE, "<redacted-path>", "posix_path")
    _sub(WIN_USER_PATH_RE, "<redacted-path>", "win_user_path")
    _sub(UNC_PATH_RE, "<redacted-path>", "unc_path")
    _sub(EMAIL_RE, "<redacted-email>", "email")
    _sub(MAC_COLON_DASH_RE, "<redacted-mac>", "mac_address")
    _sub(MAC_CISCO_DOT_RE, "<redacted-mac>", "mac_address")
    _sub(BTH_MAC_TOKEN_RE, r"\1<redacted-mac>", "bth_mac")

    # Scrub multi-word labeled SSID values and single-token labeled secrets
    def _ssid_repl(m: re.Match[str]) -> str:
        lbl, sep = m.group(1), m.group(2)
        findings.append((path, "labeled:ssid"))
        return f"{lbl}{sep}<redacted>"

    out = LABELED_SSID_RE.sub(_ssid_repl, out)

    def _labeled_repl(m: re.Match[str]) -> str:
        lbl, sep, raw_val = m.group(1), m.group(2), m.group(3)
        if raw_val.startswith("<redacted"):
            return m.group(0)
        findings.append((path, f"labeled:{lbl.lower()}"))
        return f"{lbl}{sep}<redacted>"

    out = LABELED_SECRET_RE.sub(_labeled_repl, out)

    if not is_version:
        out = IPV6_CANDIDATE_RE.sub(lambda m: _redact_ipv6_match(m, findings, path), out)
        src_for_v4 = out
        out = IPV4_CANDIDATE_RE.sub(lambda m: _redact_ipv4_match(src_for_v4, m, findings, path), src_for_v4)

    if not is_commit:
        _sub(HEX_BLOB_CONTIGUOUS_RE, "<redacted-hex>", "hex_blob")
        _sub(HEX_BLOB_DELIMITED_RE, "<redacted-hex>", "hex_blob")

    if not is_version and not is_commit:
        _sub(CLASSIC_APPLE_SERIAL_RE, "<redacted-serial>", "apple_serial_12")

        def _rand_serial_repl(m: re.Match[str]) -> str:
            tok = m.group(0)
            if tok in SAFE_10CHAR_TOKENS:
                return tok
            findings.append((path, "apple_serial_10"))
            return "<redacted-serial>"

        out = RANDOMIZED_APPLE_SERIAL_RE.sub(_rand_serial_repl, out)

    return out


def redact_tree(
    obj: Any,
    *,
    key: str = "",
    path: str = "$",
    findings: list[tuple[str, str]],
    in_commits: bool = False,
    force_redact: bool = False,
) -> Any:
    """Recursively sanitize every dict, list, and string in a report."""
    if isinstance(obj, dict):
        result: dict[str, Any] = {}
        child_in_commits = in_commits or (key == "commits" and path.endswith(".metadata.commits"))
        for k, v in obj.items():
            child_path = f"{path}.{k}"
            k_lower = str(k).lower()
            child_force = force_redact or (k_lower in SENSITIVE_EXACT_KEYS)
            if child_force and not isinstance(v, (dict, list)):
                if v is None or (isinstance(v, str) and (not v or v.startswith("<redacted"))):
                    result[k] = "<redacted>" if isinstance(v, str) and v else v
                else:
                    findings.append((child_path, f"sensitive_key:{k_lower}"))
                    result[k] = "<redacted>"
            else:
                result[k] = redact_tree(
                    v,
                    key=str(k),
                    path=child_path,
                    findings=findings,
                    in_commits=child_in_commits,
                    force_redact=child_force,
                )
        return result
    if isinstance(obj, list):
        return [
            redact_tree(
                item,
                key=key,
                path=f"{path}[{idx}]",
                findings=findings,
                in_commits=in_commits,
                force_redact=force_redact,
            )
            for idx, item in enumerate(obj)
        ]
    if force_redact:
        if obj is None or (isinstance(obj, str) and (not obj or obj.startswith("<redacted"))):
            return "<redacted>" if isinstance(obj, str) and obj else obj
        findings.append((path, f"sensitive_key:{key.lower()}"))
        return "<redacted>"
    if isinstance(obj, str):
        return redact_string(
            obj,
            key=key,
            path=path,
            findings=findings,
            in_commits=in_commits,
        )
    return obj


def verify_rendered_clean(
    rendered_text: str,
    *,
    allow_commit_40hex: bool = False,
    is_version_field: bool = False,
) -> None:
    """Fail-closed post-render check verifying zero sensitive patterns survived."""
    checks: list[tuple[str, re.Pattern[str]]] = [
        ("posix_path", POSIX_LOCAL_PATH_RE),
        ("win_user_path", WIN_USER_PATH_RE),
        ("unc_path", UNC_PATH_RE),
        ("email", EMAIL_RE),
        ("mac_address", MAC_COLON_DASH_RE),
        ("mac_address_dot", MAC_CISCO_DOT_RE),
        ("bth_mac", BTH_MAC_TOKEN_RE),
    ]
    if not is_version_field:
        checks.append(("apple_serial_12", CLASSIC_APPLE_SERIAL_RE))

    for rule_name, pattern in checks:
        if pattern.search(rendered_text):
            raise DoctorError(
                f"fail-closed redaction check rejected output: matched rule '{rule_name}'"
            )

    if not allow_commit_40hex and HEX_BLOB_CONTIGUOUS_RE.search(rendered_text):
        raise DoctorError(
            "fail-closed redaction check rejected output: matched rule 'hex_blob'"
        )

    if not is_version_field:
        for m in RANDOMIZED_APPLE_SERIAL_RE.finditer(rendered_text):
            if m.group(0) not in SAFE_10CHAR_TOKENS:
                raise DoctorError(
                    "fail-closed redaction check rejected output: matched rule 'apple_serial_10'"
                )

        for m in IPV4_CANDIDATE_RE.finditer(rendered_text):
            tok = m.group(1)
            try:
                ipaddress.IPv4Address(tok)
            except ValueError:
                continue
            if _is_version_context(rendered_text, m.start(1), tok):
                continue
            raise DoctorError(
                "fail-closed redaction check rejected output: matched rule 'ipv4'"
            )

    for m in IPV6_CANDIDATE_RE.finditer(rendered_text):
        tok = m.group(1)
        if ":" not in tok:
            continue
        base = tok.split("%", 1)[0]
        if "::" in base:
            if not any(ch in "0123456789abcdefABCDEF" for ch in base):
                continue
        elif base.count(":") < 4:
            continue
        try:
            ipaddress.IPv6Address(base)
        except ValueError:
            continue
        raise DoctorError(
            "fail-closed redaction check rejected output: matched rule 'ipv6'"
        )


def verify_json_payload_clean(obj: Any, *, key: str = "", in_commits: bool = False) -> None:
    """Recursively verify every decoded string in a JSON payload is leak-free."""
    if isinstance(obj, dict):
        child_in_commits = in_commits or (key == "commits")
        for k, v in obj.items():
            verify_json_payload_clean(v, key=str(k), in_commits=child_in_commits)
    elif isinstance(obj, list):
        for item in obj:
            verify_json_payload_clean(item, key=key, in_commits=in_commits)
    elif isinstance(obj, str):
        k_lower = key.lower()
        is_commit = in_commits and k_lower in COMMIT_FIELD_KEYS
        is_version = k_lower in VERSION_FIELD_KEYS or k_lower in ("before", "after")
        verify_rendered_clean(
            obj,
            allow_commit_40hex=is_commit,
            is_version_field=is_version,
        )


def recompute_verdict(report: dict[str, Any]) -> dict[str, Any]:
    """Independently compute authoritative PASS/FAIL verdict from report data."""
    failures: list[str] = []
    warnings: list[str] = []

    pnp = report["pnp"]
    mem = report["memory"]
    subs = report["subsystems"]
    gpu = subs["display_gpu"]
    nvme = subs["storage_nvme"]
    net = subs["networking"]
    audio = subs["audio_speaker_guard"]
    plat = subs.get("platform_subsystems", {})
    stab = subs["stability_power"]

    # Count unwaived PnP problems independently from both problem_devices and devices.
    seen_unwaived_ids: set[str] = set()
    for dev in list(pnp.get("problem_devices", [])) + list(pnp.get("devices", [])):
        if not isinstance(dev, dict):
            continue
        code = dev.get("problem_code", 0)
        if _is_int(code) and code != 0 and not bool(dev.get("allowed_problem", False)):
            iid = str(dev.get("instance_id") or f"unknown:{len(seen_unwaived_ids)}")
            seen_unwaived_ids.add(iid)

    reported_unwaived = pnp.get("unwaived_problem_count", 0)
    if not _is_int(reported_unwaived):
        reported_unwaived = 0
    unwaived_count = max(len(seen_unwaived_ids), reported_unwaived)
    pnp["unwaived_problem_count"] = unwaived_count

    if unwaived_count > 0:
        failures.append(f"PnP: {unwaived_count} unwaived problem device(s)")

    mem_status = str(mem.get("status", "PASS")).upper()
    vis_mib = mem.get("total_visible_mib")
    if mem_status == "FAIL" or (_is_num(vis_mib) and vis_mib < 2048):
        failures.append(f"Memory: {mem.get('summary') or 'critical failure'}")
    elif mem_status == "WARN":
        warnings.append(f"Memory: {mem.get('summary') or 'warning'}")

    gpu_status = str(gpu.get("status", "PASS")).upper()
    agx_prob = gpu.get("agx_problem_code")
    if gpu_status == "FAIL" or (gpu.get("agx_present") and _is_int(agx_prob) and agx_prob != 0):
        failures.append(f"Display/GPU: {gpu.get('summary') or 'failed'}")
    elif gpu_status == "WARN":
        warnings.append(f"Display/GPU: {gpu.get('summary') or 'warning'}")

    nvme_status = str(nvme.get("status", "PASS")).upper()
    is_dirty = nvme.get("dirty") is True or str(nvme.get("dirty_state", "")).lower() == "dirty"
    nvme_start_type = nvme.get("nvme_start_type")
    nvme_boot_misconfig = (
        bool(nvme.get("nvme_present", False))
        and nvme.get("os_on_internal_nvme") is True
        and _is_int(nvme_start_type)
        and nvme_start_type != 0
    )
    if is_dirty or nvme_boot_misconfig or nvme_status == "FAIL":
        reason = nvme.get("summary") or "dirty or failed"
        if nvme_boot_misconfig and "nvme_boot_start_misconfigured" not in str(reason):
            reason = f"{reason} (nvme_boot_start_misconfigured: Start={nvme_start_type}, expected 0)"
        failures.append(f"Storage/NVMe: {reason}")
    elif nvme_status == "WARN":
        warnings.append(f"Storage/NVMe: {nvme.get('summary') or 'warning'}")

    net_status = str(net.get("status", "N/A")).upper()
    wifi_irq = net.get("wifi_interrupt")
    wifi_irq_flags = (wifi_irq.get("flags") or []) if isinstance(wifi_irq, dict) else []
    if isinstance(wifi_irq_flags, str):
        wifi_irq_flags = [wifi_irq_flags]
    wifi_irq_warn = isinstance(wifi_irq, dict) and (
        str(wifi_irq.get("status") or "").upper() == "WARN"
        or bool(wifi_irq_flags)
    )
    if net_status == "FAIL":
        failures.append(f"Networking: {net.get('summary') or 'failed'}")
    elif net_status == "WARN" or wifi_irq_warn:
        irq_detail = ""
        if wifi_irq_warn and wifi_irq_flags:
            irq_detail = " (" + ", ".join(str(f) for f in wifi_irq_flags) + ")"
        warnings.append(f"Networking: {net.get('summary') or 'warning'}{irq_detail}")

    audio_status = str(audio.get("status") or "N/A").upper()
    speaker_hw = bool(audio.get("speaker_hardware_present", False))
    sg_status = str(audio.get("speaker_guard_status") or "Missing")
    sg_ok = bool(audio.get("speaker_guard_running", False)) and sg_status.lower() == "running"
    if speaker_hw and not sg_ok:
        failures.append(
            f"Audio/SpeakerGuard: SAFETY WARNING speaker hardware present with AuroraSpeakerGuard={sg_status}"
        )
    elif bool(audio.get("safety_warning", False)) or audio_status == "FAIL":
        failures.append(f"Audio/SpeakerGuard: {audio.get('summary') or 'failed'}")
    elif audio_status == "WARN":
        warnings.append(f"Audio/SpeakerGuard: {audio.get('summary') or 'warning'}")

    if isinstance(plat, dict):
        plat_failed = str(plat.get("status") or "N/A").upper() == "FAIL"
        plat_warned = str(plat.get("status") or "N/A").upper() == "WARN"
        pep_fail_reason = None
        for grp_name in ("input", "usb_typec", "smc_power", "media_codecs"):
            grp = plat.get(grp_name)
            if not isinstance(grp, dict):
                continue
            g_st = str(grp.get("status") or "N/A").upper()
            if g_st == "FAIL":
                plat_failed = True
            elif g_st == "WARN":
                plat_warned = True
            for svc in (grp.get("services") or []):
                if not isinstance(svc, dict):
                    continue
                svc_name_raw = str(svc.get("name") or "")
                if re.fullmatch(r"applecpufreq.*pep", svc_name_raw, re.IGNORECASE):
                    st_val = str(svc.get("state") or "")
                    et_val = svc.get("entry_trace_status")
                    if st_val != "Running" and _is_int(et_val) and et_val != 0:
                        plat_failed = True
                        pep_fail_reason = f"{svc_name_raw} stopped with entry_trace_status={et_val}"
                    elif str(svc.get("health") or "").upper() == "FAIL":
                        plat_failed = True
                        pep_fail_reason = f"{svc_name_raw} reported FAIL"
                    elif str(svc.get("health") or "").upper() == "WARN":
                        plat_warned = True
        if plat_failed:
            failures.append(
                f"Platform subsystems: {pep_fail_reason or 'driver or boot-service failure detected'}"
            )
        elif plat_warned:
            warnings.append("Platform subsystems: non-PnP boot service warning detected")

    id41 = int(stab.get("event_id_41_count") or 0)
    id1001 = int(stab.get("event_id_1001_count") or 0)
    id6008 = int(stab.get("event_id_6008_count") or 0)
    crit = max(int(stab.get("critical_bugcheck_count") or 0), id41 + id1001 + id6008)
    whea = int(stab.get("whea_count") or 0)
    tdr = int(stab.get("display_tdr_count") or 0)
    stab["critical_bugcheck_count"] = crit
    stab["whea_count"] = whea
    stab["display_tdr_count"] = tdr
    stab_status = str(stab.get("status") or "PASS").upper()
    if crit > 0 or whea > 0 or tdr > 0 or stab_status == "FAIL":
        failures.append(f"Stability: {crit} crit, {whea} WHEA, {tdr} TDR")
    elif stab_status == "WARN":
        warnings.append(f"Stability: {stab.get('summary') or 'warning'}")

    status = "FAIL" if failures else "PASS"
    verdict = {
        "status": status,
        "strict_exit_code": 1 if failures else 0,
        "failures": failures,
        "warnings": warnings,
    }
    report["verdict"] = verdict
    return verdict


def _short_sha(sha: Any) -> str | None:
    if not isinstance(sha, str):
        return None
    s = sha.strip()
    if not s or s.startswith("<redacted"):
        return None
    return s[:8] if re.fullmatch(r"[0-9A-Fa-f]{7,40}", s) else s


def apply_commit_overrides(report: dict[str, Any], args: argparse.Namespace) -> None:
    commits = report.setdefault("metadata", {}).setdefault("commits", {})
    for repo_key in ("glass", "aura", "mu", "mesa"):
        override = getattr(args, repo_key, None)
        if override:
            commits[repo_key] = override.strip()


def _format_repos(report: dict[str, Any]) -> str:
    commits = (report.get("metadata") or {}).get("commits") or {}
    pairs = []
    for label, key in (("Glass", "glass"), ("aura", "aura"), ("mu", "mu"), ("mesa", "mesa")):
        sha = _short_sha(commits.get(key))
        if sha:
            pairs.append(f"{label}@{sha}")
    return " ".join(pairs) if pairs else "unspecified"


def _format_drivers(report: dict[str, Any]) -> str:
    subs = report["subsystems"]
    parts = []
    gpu = subs["display_gpu"]
    if gpu.get("agx_present") and gpu.get("agx_version"):
        parts.append(f"AgxWddm={gpu['agx_version']}")
    nvme = subs["storage_nvme"]
    if nvme.get("nvme_present") and nvme.get("nvme_version"):
        svc = nvme.get("nvme_service") or "AppleNvme"
        parts.append(f"{svc}={nvme['nvme_version']}")
    net = subs["networking"]
    if net.get("wifi_present") and net.get("wifi_version"):
        svc = net.get("wifi_driver") or "Wifi"
        parts.append(f"{svc}={net['wifi_version']}")
    audio = subs["audio_speaker_guard"]
    for adev in (audio.get("audio_devices") or []):
        if isinstance(adev, dict) and adev.get("service") and adev.get("driver_version"):
            parts.append(f"{adev['service']}={adev['driver_version']}")
            break
    return " ".join(parts) if parts else "none"


def _format_ram(report: dict[str, Any]) -> str:
    mem = report["memory"]
    vis = mem.get("total_visible_gib")
    inst = mem.get("installed_smbios_gib")
    if _is_num(vis) and _is_num(inst) and inst > 0 and mem.get("smbios_installed_available", True):
        return f"{vis:.2f}/{inst:.2f} GiB"
    if _is_num(vis):
        return f"{vis:.2f} GiB"
    return "unknown"


def _format_network(report: dict[str, Any]) -> str:
    net = report["subsystems"]["networking"]
    if net.get("wifi_present"):
        st = net.get("wifi_status") or "Unknown"
        spd = net.get("wifi_link_speed_mbps")
        if _is_num(spd) and spd > 0:
            return f"Wi-Fi: {st} {spd:g} Mbps"
        return f"Wi-Fi: {st}"
    if net.get("ethernet_present"):
        st = net.get("best_link_status") or "Unknown"
        spd = net.get("best_link_speed_mbps")
        if _is_num(spd) and spd > 0:
            return f"Eth: {st} {spd:g} Mbps"
        return f"Eth: {st}"
    return "Net: N/A"


def _format_speaker_guard(report: dict[str, Any]) -> str:
    audio = report["subsystems"]["audio_speaker_guard"]
    if not audio.get("speaker_hardware_present", False):
        return "N/A"
    return str(audio.get("speaker_guard_status") or "Missing")


def _format_disk(report: dict[str, Any]) -> str:
    nvme = report["subsystems"]["storage_nvme"]
    drive = nvme.get("system_drive") or "C:"
    state = nvme.get("dirty_state")
    if not state:
        if nvme.get("dirty") is True:
            state = "dirty"
        elif nvme.get("dirty") is False:
            state = "clean"
        else:
            state = "unknown"
    return f"{drive} {state}"


def _format_events(report: dict[str, Any]) -> str:
    stab = report["subsystems"]["stability_power"]
    win = "boot" if stab.get("window_mode") == "since_boot" else f"{stab.get('window_hours') or 24}h"
    id41 = int(stab.get("event_id_41_count") or 0)
    id1001 = int(stab.get("event_id_1001_count") or 0)
    id6008 = int(stab.get("event_id_6008_count") or 0)
    crit = max(int(stab.get("critical_bugcheck_count") or 0), id41 + id1001 + id6008)
    whea = int(stab.get("whea_count") or 0)
    tdr = int(stab.get("display_tdr_count") or 0)
    return f"Events({win}): {crit} crit, {whea} WHEA, {tdr} TDR"


def _format_system_label(report: dict[str, Any]) -> str:
    sys_info = report["system"]
    model = sys_info.get("model") or "Mac"
    board = sys_info.get("board_id") or "UnknownBoard"
    chip = str(sys_info.get("chip") or "").strip()
    soc_id = str(sys_info.get("soc_id") or "").strip()
    if chip and soc_id:
        if soc_id.lower() not in chip.lower():
            chip_label = f"{chip} ({soc_id})"
        else:
            chip_label = chip
    else:
        chip_label = chip or soc_id or "Apple Silicon"
    os_build = sys_info.get("os_build") or sys_info.get("os_version") or "Win11"
    return f"{model} ({board}, {chip_label}, Win11 {os_build})"


def render_tested_row(report: dict[str, Any]) -> str:
    """Render a single standardized Aurora Markdown '**Tested:**' row."""
    verdict = report["verdict"]["status"]
    pnp = report["pnp"]
    ok_cnt = int(pnp.get("aurora_apple_ok_count") or 0)
    err_cnt = int(pnp.get("unwaived_problem_count") or 0)
    waived_cnt = int(pnp.get("waived_problem_count") or 0)
    pnp_str = f"{ok_cnt} ok, {err_cnt} err" + (f" ({waived_cnt} waived)" if waived_cnt else "")

    fields = [
        f"**Tested:** {verdict}",
        _format_system_label(report),
        f"repos: {_format_repos(report)}",
        f"drivers: {_format_drivers(report)}",
        f"RAM: {_format_ram(report)}",
        f"PnP: {pnp_str}",
        _format_network(report),
        f"SpeakerGuard: {_format_speaker_guard(report)}",
        _format_disk(report),
        _format_events(report),
    ]
    if verdict == "FAIL" and report["verdict"].get("failures"):
        fields.append("failures: " + "; ".join(report["verdict"]["failures"]))
    return " | ".join(fields)


def render_table(reports: list[dict[str, Any]]) -> str:
    """Render a multi-Mac Markdown table preceded by a '**Tested:**' summary line."""
    passed = sum(1 for r in reports if r["verdict"]["status"] == "PASS")
    overall = "PASS" if passed == len(reports) else "FAIL"
    lines = [
        f"**Tested:** {overall} ({passed}/{len(reports)} Mac report(s) passed)",
        "",
        "| Verdict | System | Repos | Drivers | RAM | PnP | Network | SpeakerGuard | Disk | Events |",
        "| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |",
    ]
    for r in reports:
        pnp = r["pnp"]
        pnp_str = f"{int(pnp.get('aurora_apple_ok_count') or 0)} ok, {int(pnp.get('unwaived_problem_count') or 0)} err"
        cols = [
            r["verdict"]["status"],
            _format_system_label(r),
            _format_repos(r),
            _format_drivers(r),
            _format_ram(r),
            pnp_str,
            _format_network(r),
            _format_speaker_guard(r),
            _format_disk(r),
            _format_events(r),
        ]
        escaped = [c.replace("|", "\\|") for c in cols]
        lines.append("| " + " | ".join(escaped) + " |")
    return "\n".join(lines) + "\n"


def _problem_counts_by_code(report: dict[str, Any]) -> dict[str, int]:
    counts: dict[str, int] = {}
    seen: set[str] = set()
    pnp = report["pnp"]
    for dev in list(pnp.get("problem_devices", [])) + list(pnp.get("devices", [])):
        if not isinstance(dev, dict):
            continue
        code = dev.get("problem_code", 0)
        if _is_int(code) and code != 0 and not bool(dev.get("allowed_problem", False)):
            iid = str(dev.get("instance_id") or "")
            if iid in seen:
                continue
            seen.add(iid)
            key = str(code)
            counts[key] = counts.get(key, 0) + 1
    if not counts and isinstance(pnp.get("problem_counts_by_code"), dict):
        for k, v in pnp["problem_counts_by_code"].items():
            if _is_int(v) and v > 0:
                counts[str(k)] = v
    return counts


def _driver_versions_map(report: dict[str, Any]) -> dict[str, str]:
    versions: dict[str, str] = {}
    for dev in report["pnp"].get("devices", []):
        if not isinstance(dev, dict):
            continue
        svc = dev.get("service")
        ver = dev.get("driver_version")
        if isinstance(svc, str) and svc and isinstance(ver, str) and ver:
            versions.setdefault(svc, ver)
    subs = report["subsystems"]
    if subs["display_gpu"].get("agx_version"):
        versions.setdefault("AppleAgxWddm", str(subs["display_gpu"]["agx_version"]))
    nvme_svc = subs["storage_nvme"].get("nvme_service") or "AppleNvme"
    if subs["storage_nvme"].get("nvme_version"):
        versions.setdefault(str(nvme_svc), str(subs["storage_nvme"]["nvme_version"]))
    wifi_svc = subs["networking"].get("wifi_driver")
    if wifi_svc and subs["networking"].get("wifi_version"):
        versions.setdefault(str(wifi_svc), str(subs["networking"]["wifi_version"]))
    return versions


def _device_problem_map(report: dict[str, Any]) -> dict[str, dict[str, Any]]:
    mapping: dict[str, dict[str, Any]] = {}
    pnp = report["pnp"]
    for dev in list(pnp.get("devices", [])) + list(pnp.get("problem_devices", [])):
        if not isinstance(dev, dict):
            continue
        iid = str(dev.get("instance_id") or "")
        if not iid:
            continue
        code = int(dev.get("problem_code", 0)) if _is_int(dev.get("problem_code")) else 0
        waived = bool(dev.get("allowed_problem", False))
        effective_code = 0 if waived else code
        prev = mapping.get(iid)
        if prev is None or effective_code > prev["problem_code"]:
            mapping[iid] = {
                "instance_id": iid,
                "friendly_name": str(dev.get("friendly_name") or "Unknown Device"),
                "problem_code": effective_code,
            }
    return mapping


def compute_diff(
    baseline: dict[str, Any],
    candidate: dict[str, Any],
    *,
    ram_regression_mib: int = 256,
) -> dict[str, Any]:
    """Compare baseline and candidate sanitized reports and detect regressions."""
    regressions: list[str] = []
    improvements: list[str] = []

    # 1. Memory delta
    b_mib = float(baseline["memory"].get("total_visible_mib") or 0)
    c_mib = float(candidate["memory"].get("total_visible_mib") or 0)
    mib_delta = round(c_mib - b_mib, 1)
    b_gib = round(b_mib / 1024.0, 2)
    c_gib = round(c_mib / 1024.0, 2)
    gib_delta = round(c_gib - b_gib, 2)

    if mib_delta <= -ram_regression_mib:
        regressions.append(
            f"RAM dropped: {b_gib:.2f} -> {c_gib:.2f} GiB ({gib_delta:+.2f} GiB)"
        )
    elif mib_delta >= 64:
        improvements.append(
            f"RAM recovered: {b_gib:.2f} -> {c_gib:.2f} GiB ({gib_delta:+.2f} GiB)"
        )

    # 2. PnP error deltas (total, per-code, per-device)
    b_err = int(baseline["pnp"].get("unwaived_problem_count", 0))
    c_err = int(candidate["pnp"].get("unwaived_problem_count", 0))
    b_codes = _problem_counts_by_code(baseline)
    c_codes = _problem_counts_by_code(candidate)
    code_deltas: dict[str, dict[str, int]] = {}
    for code in sorted(set(b_codes) | set(c_codes), key=lambda x: int(x) if x.isdigit() else 9999):
        bv = b_codes.get(code, 0)
        cv = c_codes.get(code, 0)
        code_deltas[code] = {"before": bv, "after": cv, "delta": cv - bv}
        if cv < bv:
            improvements.append(f"Problem={code}: {bv} -> {cv}")
        elif cv > bv:
            regressions.append(f"Problem={code}: {bv} -> {cv}")

    b_devs = _device_problem_map(baseline)
    c_devs = _device_problem_map(candidate)
    newly_broken: list[dict[str, Any]] = []
    newly_fixed: list[dict[str, Any]] = []
    for iid in sorted(set(b_devs) | set(c_devs)):
        b_code = b_devs[iid]["problem_code"] if iid in b_devs else 0
        c_code = c_devs[iid]["problem_code"] if iid in c_devs else 0
        fname = (c_devs.get(iid) or b_devs.get(iid))["friendly_name"]
        if c_code != 0 and b_code == 0:
            newly_broken.append(
                {"instance_id": iid, "friendly_name": fname, "before_code": b_code, "after_code": c_code}
            )
            regressions.append(f"Newly broken PnP device {iid} ({fname}): Problem=0 -> Problem={c_code}")
        elif b_code != 0 and c_code == 0:
            newly_fixed.append(
                {"instance_id": iid, "friendly_name": fname, "before_code": b_code, "after_code": c_code}
            )
        elif b_code != c_code and c_code != 0:
            newly_broken.append(
                {"instance_id": iid, "friendly_name": fname, "before_code": b_code, "after_code": c_code}
            )
            regressions.append(f"PnP device {iid} ({fname}) problem changed: {b_code} -> {c_code}")

    if c_err > b_err and not newly_broken:
        regressions.append(f"Unwaived PnP errors increased: {b_err} -> {c_err}")

    # 3. Driver version deltas
    b_vers = _driver_versions_map(baseline)
    c_vers = _driver_versions_map(candidate)
    driver_deltas: list[dict[str, Any]] = []
    for svc in sorted(set(b_vers) | set(c_vers)):
        bv = b_vers.get(svc)
        cv = c_vers.get(svc)
        if bv != cv:
            change = "changed"
            if bv is None:
                change = "added"
            elif cv is None:
                change = "removed"
            driver_deltas.append({"service": svc, "before": bv, "after": cv, "change": change})

    # 4. SpeakerGuard delta
    b_audio = baseline["subsystems"]["audio_speaker_guard"]
    c_audio = candidate["subsystems"]["audio_speaker_guard"]
    b_sg = _format_speaker_guard(baseline)
    c_sg = _format_speaker_guard(candidate)
    b_sg_ok = bool(b_audio.get("speaker_guard_running", False)) and str(b_audio.get("speaker_guard_status") or "").lower() == "running"
    c_sg_ok = bool(c_audio.get("speaker_guard_running", False)) and str(c_audio.get("speaker_guard_status") or "").lower() == "running"
    if c_audio.get("speaker_hardware_present") and not c_sg_ok:
        regressions.append(f"SpeakerGuard safety failure: {b_sg} -> {c_sg}")
    elif b_audio.get("speaker_hardware_present") and not b_sg_ok and c_sg_ok:
        improvements.append(f"SpeakerGuard restored: {b_sg} -> {c_sg}")

    # 5. Storage dirty bit & internal-boot NVMe StartType delta
    b_nvme = baseline["subsystems"]["storage_nvme"]
    c_nvme = candidate["subsystems"]["storage_nvme"]
    b_dirty = b_nvme.get("dirty") is True or str(b_nvme.get("dirty_state") or "").lower() == "dirty"
    c_dirty = c_nvme.get("dirty") is True or str(c_nvme.get("dirty_state") or "").lower() == "dirty"
    if c_dirty:
        regressions.append(f"System volume dirty: {_format_disk(baseline)} -> {_format_disk(candidate)}")
    elif b_dirty and not c_dirty:
        improvements.append(f"System volume cleaned: {_format_disk(baseline)} -> {_format_disk(candidate)}")

    b_nvme_start = b_nvme.get("nvme_start_type")
    c_nvme_start = c_nvme.get("nvme_start_type")
    if (
        bool(c_nvme.get("nvme_present", False))
        and c_nvme.get("os_on_internal_nvme") is True
        and _is_int(c_nvme_start)
        and c_nvme_start != 0
    ):
        regressions.append(
            f"Internal-boot NVMe StartType misconfigured (boot-brick risk): {b_nvme_start} -> {c_nvme_start}"
        )
    elif (
        _is_int(b_nvme_start)
        and b_nvme_start != 0
        and _is_int(c_nvme_start)
        and c_nvme_start == 0
    ):
        improvements.append(f"Internal-boot NVMe StartType fixed: {b_nvme_start} -> 0")

    # 6. Stability event deltas
    b_stab = baseline["subsystems"]["stability_power"]
    c_stab = candidate["subsystems"]["stability_power"]
    b_crit = max(
        int(b_stab.get("critical_bugcheck_count") or 0),
        int(b_stab.get("event_id_41_count") or 0)
        + int(b_stab.get("event_id_1001_count") or 0)
        + int(b_stab.get("event_id_6008_count") or 0),
    )
    c_crit = max(
        int(c_stab.get("critical_bugcheck_count") or 0),
        int(c_stab.get("event_id_41_count") or 0)
        + int(c_stab.get("event_id_1001_count") or 0)
        + int(c_stab.get("event_id_6008_count") or 0),
    )
    crit_delta = c_crit - b_crit
    whea_delta = int(c_stab.get("whea_count") or 0) - int(b_stab.get("whea_count") or 0)
    tdr_delta = int(c_stab.get("display_tdr_count") or 0) - int(b_stab.get("display_tdr_count") or 0)
    if crit_delta > 0:
        regressions.append(f"Critical/BugCheck events increased by +{crit_delta}")
    if whea_delta > 0:
        regressions.append(f"WHEA events increased by +{whea_delta}")
    if tdr_delta > 0:
        regressions.append(f"Display TDR events increased by +{tdr_delta}")

    # 7. Networking & Display deltas
    b_net = baseline["subsystems"]["networking"]
    c_net = candidate["subsystems"]["networking"]
    if b_net.get("wifi_status") == "Up" and c_net.get("wifi_present") and c_net.get("wifi_status") != "Up":
        regressions.append(f"Wi-Fi link regressed: {b_net.get('wifi_status')} -> {c_net.get('wifi_status')}")

    b_irq = b_net.get("wifi_interrupt") if isinstance(b_net.get("wifi_interrupt"), dict) else None
    c_irq = c_net.get("wifi_interrupt") if isinstance(c_net.get("wifi_interrupt"), dict) else None
    if b_irq is not None or c_irq is not None:
        b_irq_st = str((b_irq or {}).get("status") or "N/A").upper()
        c_irq_st = str((c_irq or {}).get("status") or "N/A").upper()
        b_irq_live = (b_irq or {}).get("irq_live")
        c_irq_live = (c_irq or {}).get("irq_live")
        b_irq_off = (b_irq or {}).get("irq_off")
        c_irq_off = (c_irq or {}).get("irq_off")
        c_irq_flags = (c_irq or {}).get("flags") or []
        if isinstance(c_irq_flags, str):
            c_irq_flags = [c_irq_flags]
        irq_regressed = (
            (b_irq_st == "PASS" and c_irq_st in ("WARN", "FAIL"))
            or (b_irq_off == 0 and c_irq_off == 1)
            or (b_irq_live == 1 and c_irq_live == 0)
        )
        if irq_regressed:
            flag_suffix = f" ({', '.join(str(f) for f in c_irq_flags)})" if c_irq_flags else ""
            regressions.append(
                f"Wi-Fi GSIV interrupt degraded: {b_irq_st} -> {c_irq_st}{flag_suffix}"
            )
        elif b_irq_st in ("WARN", "FAIL") and c_irq_st == "PASS":
            improvements.append(f"Wi-Fi GSIV interrupt restored: {b_irq_st} -> {c_irq_st}")

    b_gpu = baseline["subsystems"]["display_gpu"]
    c_gpu = candidate["subsystems"]["display_gpu"]
    if str(c_gpu.get("status") or "").upper() == "FAIL":
        regressions.append(f"Display/GPU failed: {c_gpu.get('summary')}")

    # 8. Sleep states delta
    b_sleep = set((b_stab.get("sleep_states") or {}).get("available") or [])
    c_sleep = set((c_stab.get("sleep_states") or {}).get("available") or [])
    sleep_added = sorted(c_sleep - b_sleep)
    sleep_removed = sorted(b_sleep - c_sleep)
    if sleep_added:
        improvements.append("Sleep states added: " + ", ".join(sleep_added))
    if sleep_removed:
        regressions.append("Sleep states lost: " + ", ".join(sleep_removed))

    # Candidate authoritative FAIL also blocks PASS diff verdict
    if candidate["verdict"]["status"] == "FAIL":
        for fail_msg in candidate["verdict"].get("failures", []):
            if not any(fail_msg in r for r in regressions):
                regressions.append(f"Candidate failure: {fail_msg}")

    overall = "FAIL" if regressions else "PASS"

    return {
        "schema_version": SCHEMA_VERSION,
        "tool": TOOL_NAME,
        "mode": "diff",
        "verdict": overall,
        "system": _format_system_label(candidate),
        "baseline_verdict": baseline["verdict"]["status"],
        "candidate_verdict": candidate["verdict"]["status"],
        "regressions": regressions,
        "improvements": improvements,
        "memory_delta": {
            "baseline_visible_mib": b_mib,
            "candidate_visible_mib": c_mib,
            "visible_mib_delta": mib_delta,
            "baseline_visible_gib": b_gib,
            "candidate_visible_gib": c_gib,
            "visible_gib_delta": gib_delta,
        },
        "pnp_delta": {
            "baseline_unwaived": b_err,
            "candidate_unwaived": c_err,
            "unwaived_delta": c_err - b_err,
            "problem_code_deltas": code_deltas,
            "newly_broken": newly_broken,
            "newly_fixed": newly_fixed,
        },
        "driver_version_deltas": driver_deltas,
        "subsystem_deltas": {
            "speaker_guard": {"before": b_sg, "after": c_sg},
            "disk": {"before": _format_disk(baseline), "after": _format_disk(candidate)},
            "network": {"before": _format_network(baseline), "after": _format_network(candidate)},
            "wifi_interrupt": {
                "before": b_net.get("wifi_interrupt"),
                "after": c_net.get("wifi_interrupt"),
            },
            "nvme_start_type": {
                "before": b_nvme_start,
                "after": c_nvme_start,
            },
            "display_gpu": {
                "before_status": b_gpu.get("status"),
                "after_status": c_gpu.get("status"),
                "before_resolution": b_gpu.get("resolution"),
                "after_resolution": c_gpu.get("resolution"),
            },
            "stability": {
                "crit_delta": crit_delta,
                "whea_delta": whea_delta,
                "tdr_delta": tdr_delta,
            },
            "sleep_states": {
                "added": sleep_added,
                "removed": sleep_removed,
            },
        },
        "candidate_row": render_tested_row(candidate),
    }


def render_diff_markdown(diff_obj: dict[str, Any]) -> str:
    mem = diff_obj["memory_delta"]
    pnp = diff_obj["pnp_delta"]
    subs = diff_obj["subsystem_deltas"]

    header_parts = [
        f"**Tested (Diff):** {diff_obj['verdict']}",
        diff_obj["system"],
        (
            f"RAM: {mem['baseline_visible_gib']:.2f} -> {mem['candidate_visible_gib']:.2f} GiB "
            f"({mem['visible_gib_delta']:+.2f} GiB)"
        ),
        f"PnP err: {pnp['baseline_unwaived']} -> {pnp['candidate_unwaived']}",
        f"SpeakerGuard: {subs['speaker_guard']['before']} -> {subs['speaker_guard']['after']}",
        f"Disk: {subs['disk']['before']} -> {subs['disk']['after']}",
    ]
    w_irq = subs.get("wifi_interrupt") or {}
    if isinstance(w_irq.get("before"), dict) or isinstance(w_irq.get("after"), dict):
        b_ist = str((w_irq.get("before") or {}).get("status") or "N/A").upper()
        c_ist = str((w_irq.get("after") or {}).get("status") or "N/A").upper()
        header_parts.append(f"Wi-Fi IRQ: {b_ist} -> {c_ist}")

    lines = [" | ".join(header_parts)]

    if diff_obj["improvements"]:
        lines.append("")
        lines.append("Improvements:")
        for imp in diff_obj["improvements"]:
            lines.append(f"- {imp}")

    if diff_obj["regressions"]:
        lines.append("")
        lines.append("Regressions:")
        for reg in diff_obj["regressions"]:
            lines.append(f"- {reg}")

    if diff_obj["driver_version_deltas"]:
        lines.append("")
        lines.append("Driver version changes:")
        for dd in diff_obj["driver_version_deltas"]:
            lines.append(f"- {dd['service']}: {dd['before'] or 'none'} -> {dd['after'] or 'none'}")

    lines.append("")
    lines.append(diff_obj["candidate_row"])
    return "\n".join(lines) + "\n"


def load_json_source(path_str: str) -> tuple[Any, str]:
    if path_str == "-":
        raw_text = sys.stdin.read()
        if raw_text.startswith("\ufeff"):
            raw_text = raw_text.lstrip("\ufeff")
        try:
            return json.loads(raw_text), "<stdin>"
        except json.JSONDecodeError as exc:
            raise DoctorError(f"<stdin>: invalid JSON: {exc}") from exc

    path = Path(path_str)
    if not path.is_file():
        raise DoctorError(f"report file not found: {path_str}")
    try:
        # utf-8-sig transparently strips UTF-8 BOM from PS 5.1 captured files
        raw_text = path.read_text(encoding="utf-8-sig")
        return json.loads(raw_text), path.name
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise DoctorError(f"{path.name}: invalid JSON: {exc}") from exc


def load_and_sanitize_report(
    path_str: str,
    args: argparse.Namespace,
) -> tuple[dict[str, Any], list[tuple[str, str]]]:
    raw, label = load_json_source(path_str)
    validated = validate_and_normalize_report(raw, label)
    claimed_redacted = bool(validated.get("redacted", False))
    findings: list[tuple[str, str]] = []
    sanitized = redact_tree(validated, findings=findings)
    sanitized["redacted"] = True

    if args.reject_leaks and claimed_redacted and findings:
        rules = sorted({rule for _, rule in findings})
        raise DoctorError(
            f"{label}: input claimed redacted=true but contained unredacted data ({', '.join(rules)})"
        )

    apply_commit_overrides(sanitized, args)
    # Re-redact metadata.commits in case CLI override passed anything unexpected
    post_findings: list[tuple[str, str]] = []
    sanitized["metadata"] = redact_tree(
        sanitized["metadata"],
        key="metadata",
        path="$.metadata",
        findings=post_findings,
    )
    recompute_verdict(sanitized)
    return sanitized, findings


def parse_args(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        prog="glass-hw-row.py",
        description=(
            "Validate, redact, render '**Tested:**' hardware rows, and diff "
            "glass-bringup-doctor.ps1 schema-v1 JSON reports."
        ),
    )
    parser.add_argument(
        "reports",
        nargs="*",
        help="Path(s) to glass-bringup-doctor.ps1 JSON report(s), or '-' for stdin.",
    )
    parser.add_argument("--baseline", help="Baseline JSON report path for diff mode.")
    parser.add_argument("--candidate", help="Candidate JSON report path for diff mode.")
    parser.add_argument(
        "--format",
        choices=("row", "table", "json"),
        default="row",
        help="Output format (default: row).",
    )
    parser.add_argument("--out", help="Write UTF-8 (no BOM) output artifact to this path.")
    parser.add_argument(
        "--strict",
        action="store_true",
        help="Exit non-zero (1) if any report verdict or diff verdict is FAIL.",
    )
    parser.add_argument(
        "--reject-leaks",
        action="store_true",
        help="Fail non-zero if an input report claiming redacted=true contains unredacted secrets.",
    )
    parser.add_argument(
        "--ram-regression-mib",
        type=int,
        default=256,
        help="RAM drop threshold in MiB flagged as a diff regression (default: 256).",
    )
    parser.add_argument("--glass", help="Override Glass commit SHA in output.")
    parser.add_argument("--aura", help="Override Aura commit SHA in output.")
    parser.add_argument("--mu", help="Override Project Mu commit SHA in output.")
    parser.add_argument("--mesa", help="Override Mesa commit SHA in output.")
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(sys.argv[1:] if argv is None else argv)

    try:
        if bool(args.baseline) ^ bool(args.candidate):
            raise DoctorError("--baseline and --candidate must be provided together")
        if args.baseline and args.reports:
            raise DoctorError("cannot combine positional report paths with --baseline/--candidate")
        if not args.baseline and not args.reports:
            raise DoctorError("provide one or more report paths (or '-'), or --baseline and --candidate")

        exit_code = 0
        if args.baseline:
            base_rep, _ = load_and_sanitize_report(args.baseline, args)
            cand_rep, _ = load_and_sanitize_report(args.candidate, args)
            diff_obj = compute_diff(
                base_rep,
                cand_rep,
                ram_regression_mib=max(1, args.ram_regression_mib),
            )
            if args.format == "json":
                verify_json_payload_clean(diff_obj)
                output = json.dumps(diff_obj, indent=2) + "\n"
            else:
                output = render_diff_markdown(diff_obj)
                verify_rendered_clean(output, allow_commit_40hex=False, is_version_field=False)
            if args.strict and diff_obj["verdict"] != "PASS":
                exit_code = 1
        else:
            sanitized_reports: list[dict[str, Any]] = []
            for rep_path in args.reports:
                rep, _ = load_and_sanitize_report(rep_path, args)
                sanitized_reports.append(rep)

            passed = sum(1 for r in sanitized_reports if r["verdict"]["status"] == "PASS")
            failed = len(sanitized_reports) - passed

            if args.format == "json":
                payload = {
                    "schema_version": SCHEMA_VERSION,
                    "tool": TOOL_NAME,
                    "summary": {
                        "total": len(sanitized_reports),
                        "passed": passed,
                        "failed": failed,
                    },
                    "reports": sanitized_reports,
                }
                verify_json_payload_clean(payload)
                output = json.dumps(payload, indent=2) + "\n"
            elif args.format == "table":
                output = render_table(sanitized_reports)
                verify_rendered_clean(output, allow_commit_40hex=False, is_version_field=False)
            else:
                output = "\n".join(render_tested_row(r) for r in sanitized_reports) + "\n"
                verify_rendered_clean(output, allow_commit_40hex=False, is_version_field=False)

            if args.strict and failed > 0:
                exit_code = 1

        if args.out:
            out_path = Path(args.out)
            out_path.parent.mkdir(parents=True, exist_ok=True)
            out_path.write_text(output, encoding="utf-8")

        sys.stdout.write(output)
        return exit_code

    except DoctorError as exc:
        sys.stderr.write(f"glass-hw-row: error: {exc}\n")
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
