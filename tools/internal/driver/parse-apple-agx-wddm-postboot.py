#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Fail-closed parser for the read-only AppleAgxWddm post-boot harness."""

from __future__ import annotations

import argparse
import json
import os
import re
import sys
from pathlib import Path, PureWindowsPath

VALID_D3D11_BACKENDS = ("native", "triton")
BACKEND_UMD_DLL = {
    "native": "AuroraD3D11.dll",
    "triton": "AuroraD3D11Triton.dll",
}
NATIVE_FORBIDDEN_MODULES = (
    "aurorad3d11triton.dll",
    "dxvk_d3d11.dll",
    "dxvk_dxgi.dll",
    "vulkan-1.dll",
    "vulkan_asahi.dll",
)
TRITON_FORBIDDEN_MODULES = (
    "aurorad3d11.dll",
)


class ValidationError(RuntimeError):
    pass


def require(condition: bool, message: str) -> None:
    if not condition:
        raise ValidationError(message)


def read_text(path: Path) -> str:
    return path.read_text(encoding="utf-8", errors="replace").replace("\r", "")


def process_succeeded(text: str, name: str) -> None:
    timeout = re.findall(r"(?m)^AGXW_POSTBOOT_PROCESS_TIMED_OUT=(\d+)$", text)
    exits = re.findall(r"(?m)^AGXW_POSTBOOT_PROCESS_EXIT=(-?\d+)$", text)
    require(timeout == ["0"], f"{name}: missing or nonzero timeout marker")
    require(exits == ["0"], f"{name}: missing or nonzero process exit marker")


def parse_markers(text: str, prefix: str) -> dict[str, str]:
    values: dict[str, str] = {}
    for line in text.splitlines():
        if line.startswith(prefix) and "=" in line:
            key, value = line.split("=", 1)
            require(key not in values, f"state: duplicate marker {key}")
            values[key] = value
    return values


def parse_state(path: Path, expected_version: str,
                backend: str = "native") -> dict[str, str]:
    require(backend in VALID_D3D11_BACKENDS,
            f"state: invalid d3d11 backend {backend!r}")
    expected_umd = BACKEND_UMD_DLL[backend]
    text = read_text(path)
    values = parse_markers(text, "STATE_")
    if "STATE_D3D11_BACKEND" in values:
        require(values["STATE_D3D11_BACKEND"].lower() == backend,
                f"state: STATE_D3D11_BACKEND expected {backend!r}, "
                f"got {values['STATE_D3D11_BACKEND']!r}")
    expected = {
        "STATE_DEVICE_COUNT": "1",
        "STATE_DEVICE_STATUS": "OK",
        "STATE_DEVICE_PROBLEM": "0",
        "STATE_DEVICE_VERSION": expected_version,
        "STATE_DEVICE_SERVICE": "AppleAgxWddm",
        "STATE_SERVICE_STATUS": "Running",
        "STATE_SYSTEM_DRIVER_STATUS": "Running",
        "STATE_UMD_BASENAME": expected_umd,
        "STATE_INSTALLED_DISPLAY_DRIVERS_OK": "1",
        "STATE_UMD_FILES_OK": "1",
        "STATE_VULKAN_MANIFEST_OK": "1",
        "STATE_VULKAN_MACHINE_REGISTRATION_OK": "1",
    }
    for key, value in expected.items():
        require(values.get(key, "").lower() == value.lower(),
                f"state: {key} expected {value!r}, got {values.get(key)!r}")
    if "STATE_UMD_FORBIDDEN_FILES_ABSENT" in values:
        require(values["STATE_UMD_FORBIDDEN_FILES_ABSENT"] == "1",
                "state: forbidden cross-backend UMD files present in DriverStore")
    if "STATE_UMD_SLOTS_OK" in values:
        require(values["STATE_UMD_SLOTS_OK"] == "1",
                "state: UserModeDriverName slot layout mismatch")

    umd_path = values.get("STATE_UMD_PATH", "")
    vk_path = values.get("STATE_VULKAN_PATH", "")
    require(bool(umd_path), "state: STATE_UMD_PATH is empty")
    require(PureWindowsPath(umd_path).name.lower() == expected_umd.lower(),
            f"state: registered UMD path has the wrong leaf "
            f"(expected {expected_umd!r}, got {umd_path!r})")
    require(PureWindowsPath(vk_path).name.lower() == "asahi_d3dkmt_icd.json",
            "state: registered Vulkan manifest path has the wrong leaf")
    require(PureWindowsPath(umd_path).parent == PureWindowsPath(vk_path).parent,
            "state: UMD and Vulkan manifest are not in one DriverStore package")

    umd_count = values.get("STATE_UMD_COUNT", "")
    umd_unique = values.get("STATE_UMD_UNIQUE_COUNT", "")
    d3d12_path = values.get("STATE_D3D12_PATH", "")
    slots_verified = values.get("STATE_UMD_SLOTS_OK") == "1"
    if umd_count == "3":
        valid_unique = ("1", "2") if slots_verified else ("1",)
        require(umd_unique in valid_unique,
                f"state: STATE_UMD_UNIQUE_COUNT expected {valid_unique}, got {umd_unique!r}")
        require(not d3d12_path,
                f"state: unexpected STATE_D3D12_PATH {d3d12_path!r} with STATE_UMD_COUNT=3")
        if "STATE_D3D12_FILES_OK" in values:
            require(values["STATE_D3D12_FILES_OK"] == "1",
                    "state: orphaned D3D12 UMD files present in DriverStore")
    elif umd_count == "4":
        valid_unique = ("2", "3") if slots_verified else ("2",)
        require(umd_unique in valid_unique,
                f"state: STATE_UMD_UNIQUE_COUNT expected {valid_unique}, got {umd_unique!r}")
        require(bool(d3d12_path),
                "state: STATE_UMD_COUNT=4 requires STATE_D3D12_PATH")
        require(PureWindowsPath(d3d12_path).name.lower() in ("aurorad3d12.dll", "d3d12agx_umd.dll"),
                f"state: registered D3D12 UMD path has the wrong leaf ({d3d12_path!r})")
        require(PureWindowsPath(d3d12_path).parent == PureWindowsPath(umd_path).parent,
                "state: D3D12 UMD is not in the same DriverStore package")
        require(values.get("STATE_D3D12_FILES_OK") == "1",
                "state: D3D12 UMD files incomplete in DriverStore")
    else:
        require(False, f"state: STATE_UMD_COUNT expected '3' or '4', got {umd_count!r}")
    return values


def parse_qdc(path: Path) -> dict[str, int | str]:
    text = read_text(path)
    process_succeeded(text, "qdc")
    require("OOM" not in text, "qdc: probe allocation failed")

    lines = text.splitlines()
    query_index = -1
    path_count = mode_count = 0
    for index, line in enumerate(lines):
        match = re.fullmatch(
            r"QUERY flags=0x00000002 rc=0 paths=(\d+) modes=(\d+)", line)
        if match:
            query_index = index
            path_count, mode_count = map(int, match.groups())
            break
    require(query_index >= 0, "qdc: QDC_ONLY_ACTIVE_PATHS did not succeed")
    require(path_count > 0 and mode_count >= 2,
            "qdc: no complete active source/target topology")

    segment: list[str] = []
    for line in lines[query_index + 1:]:
        if line.startswith("BUFFER flags=") or line.startswith("QUERY flags="):
            break
        segment.append(line)

    active_paths = 0
    refresh_millihz = 0
    for line in segment:
        match = re.match(
            r"PATH\[\d+\] flags=0x([0-9a-fA-F]+) "
            r"src=([^/]+)/\d+ .* tgt=([^/]+)/\d+ .* avail=(\d+) .* "
            r"refresh=(\d+)/(\d+)", line)
        if not match:
            continue
        flags = int(match.group(1), 16)
        available = int(match.group(4))
        numerator = int(match.group(5))
        denominator = int(match.group(6))
        if flags & 1 and available == 1 and numerator > 0 and denominator > 0:
            require(match.group(2).lower() == match.group(3).lower(),
                    "qdc: active source/target adapter LUID mismatch")
            active_paths += 1
            refresh_millihz = (numerator * 1000) // denominator
    require(active_paths > 0, "qdc: no available DISPLAYCONFIG_PATH_ACTIVE path")
    require(any(re.fullmatch(r"\s+SOURCE rc=0 gdi=.+", line) for line in segment),
            "qdc: active source name query failed")
    require(any(re.fullmatch(r"\s+TARGET rc=0 .+", line) for line in segment),
            "qdc: active target name query failed")
    require(any(re.match(r"MODE\[\d+\] SOURCE .* \d+x\d+ ", line)
                for line in segment), "qdc: active source mode absent")
    require(any(re.match(r"MODE\[\d+\] TARGET .* active=\d+x\d+ ", line)
                for line in segment), "qdc: active target mode absent")
    return {
        "active_paths": active_paths,
        "path_count": path_count,
        "mode_count": mode_count,
        "refresh_millihz": refresh_millihz,
    }


def fields_for(text: str, prefix: str) -> dict[str, str]:
    lines = [line for line in text.splitlines() if line.startswith(prefix + " ")]
    require(len(lines) == 1, f"paging: expected one {prefix} line, got {len(lines)}")
    fields: dict[str, str] = {}
    for token in lines[0][len(prefix) + 1:].split():
        if "=" in token:
            key, value = token.split("=", 1)
            fields[key] = value
    return fields


def number(value: str) -> int:
    return int(value, 0)


def parse_paging(path: Path, require_zero_anchor: bool) -> dict[str, int]:
    text = read_text(path)
    process_succeeded(text, "paging")
    require(not re.search(r"(?m)^FAIL ", text), "paging: probe printed FAIL")
    diag = fields_for(text, "PAGING_DIAG")
    update = fields_for(text, "PAGING_UPDATE")
    fallback = fields_for(text, "PAGING_FALLBACK")
    backing = fields_for(text, "BACKING_POOL")
    create_failure = fields_for(text, "CREATE_ALLOCATION_FAILURE")
    display = fields_for(text, "DISPLAY_SCANOUT")

    require(number(diag["version"]) == 52 and number(diag["size"]) == 7896,
            "paging: expected diagnostics v52/7896")
    failure = diag["failure"].split("/")
    require(len(failure) == 3 and all(number(item) == 0 for item in failure),
            "paging: nonzero paging failure tuple")
    for key in ("poison", "completion_poison", "shadow_failures"):
        require(number(diag[key]) == 0, f"paging: {key} is nonzero")
    require(number(fallback["exhaustions"]) == 0,
            "paging: fallback pool exhausted")

    lease_count = number(backing["leases"])
    leased_pages = number(backing["leased_pages"])
    high_water = number(backing["high_water"])
    lease_failures = number(backing["failures"])
    cached_used, cached_free, cached_largest = map(
        number, backing["cached"].split("/"))
    noncached_used, noncached_free, noncached_largest = map(
        number, backing["noncached"].split("/"))
    require(cached_used + cached_free == 32768 and
            noncached_used + noncached_free == 32768,
            "paging: backing-pool cache-class census is incomplete")
    require(cached_largest <= cached_free and
            noncached_largest <= noncached_free,
            "paging: backing-pool largest run exceeds free pages")
    require(leased_pages == cached_used + noncached_used and
            high_water >= leased_pages,
            "paging: backing-pool aggregate counters disagree with bitmap")
    require(lease_count <= leased_pages and lease_failures == 0,
            "paging: backing-pool lease failure or impossible lease count")
    require(number(create_failure["count"]) == 0 and
            number(create_failure["stage"]) == 0 and
            number(create_failure["status"]) == 0 and
            number(create_failure["requested"]) == 0 and
            number(create_failure["cache_class"]) == 0,
            "paging: CreateAllocation failure latch is nonzero")

    canonicalized = number(update["canonicalized"])
    if require_zero_anchor:
        require(number(update["driver_protection"]) == 4,
                "paging: fixed zero anchor raw DriverProtection is not USC (4)")
        require(number(update["effective_protection"]) == 0,
                "paging: fixed zero anchor effective DriverProtection is not zero")
        require(canonicalized > 0 and number(update["canonical_reason"]) == 1,
                "paging: fixed-zero canonicalization reason/count absent")
        require(number(update["first_va"]) == 0x100000000,
                "paging: last canonicalized update is not the fixed zero anchor")
        require(number(update["level"]) == 0 and number(update["start"]) == 0,
                "paging: fixed zero anchor is not a level-0 update at index zero")
        require(number(update["allocation"]) == 1 and number(update["zero"]) == 1,
                "paging: fixed zero anchor allocation/zero PTE evidence absent")

    mode = number(display["mode"])
    caps = number(display["caps"])
    completion_source = number(display["completion_source"])
    retirement_model = number(display["retirement_model"])
    maps = number(display["maps"])
    attempted, submitted = map(number, display["presents"].split("/"))
    uncertain = number(display["uncertain"])
    completions = number(display["completions"])
    completed = number(display["completed"])
    abandoned = number(display["abandoned"])
    retirements = number(display["retirements"])
    require((mode, caps, completion_source, retirement_model) == (2, 3, 1, 1),
            "paging: AppleDisplay v3 direct-scanout contract is not active")
    require(maps > 0 and attempted > 0 and submitted > 0,
            "paging: direct-scanout map/present counters did not advance")
    require(completions > 0 and completed > 0 and retirements > 0,
            "paging: direct-scanout completion/retirement counters did not advance")
    require(submitted <= attempted and completed <= completions,
            "paging: inconsistent direct-scanout counters")
    require(uncertain == 0 and abandoned == 0,
            "paging: uncertain or abandoned direct-scanout present")
    return {
        "canonicalized": canonicalized,
        "maps": maps,
        "attempted": attempted,
        "submitted": submitted,
        "completions": completions,
        "completed": completed,
        "retirements": retirements,
        "backing_pool_leased_pages": leased_pages,
        "backing_pool_cached_largest_free_run": cached_largest,
        "backing_pool_noncached_largest_free_run": noncached_largest,
    }


def module_entries(text: str) -> dict[str, list[str]]:
    result: dict[str, list[str]] = {}
    for match in re.finditer(r"(?mi)^\s*module\s+(\S+)\s+(.+?)\s*$", text):
        result.setdefault(match.group(1).lower(), []).append(match.group(2).strip())
    return result


def loaded_paths(entries: dict[str, list[str]], name: str) -> list[str]:
    return [
        value for value in entries.get(name.lower(), [])
        if value and value.upper() != "NOT LOADED"
    ]


def parse_d3d11(path: Path, state: dict[str, str],
                backend: str = "native") -> dict[str, str]:
    require(backend in VALID_D3D11_BACKENDS,
            f"d3d11: invalid d3d11 backend {backend!r}")
    text = read_text(path)
    process_succeeded(text, "d3d11")
    require(re.findall(r"(?m)^AGXW_POSTBOOT_D3D_SIBLING_RUNTIME=(\d+)$", text)
            == ["0"], "d3d11: app-local d3d11/dxgi could shadow System32")
    require("J414S_D3D11_SYSTEM_UMD_PASS" in text,
            "d3d11: system UMD pass marker absent")
    require("SYSTEM D3D11 runtime + registered Aurora UMD on AGX" in text,
            "d3d11: probe did not run in --system-hardware mode")
    require("IDXGIVkInteropDevice: PRESENT" not in text,
            "d3d11: DXVK interop interface present in system-hardware run")
    require(not re.search(r"(?m)^FAIL ", text), "d3d11: probe printed FAIL")
    require("VERIFIED Out[i] == 3i" in text and
            "VERIFIED all 8 sampled texels exact" in text,
            "d3d11: compute or raster readback oracle absent")
    # J414s can use the shared NTAS0024 description or a specific G14S ID.
    require(re.search(r"(?mi)^adapter \d+: (?:Apple M2\b|Apple Silicon AGX GPU(?: G14S)? +vendor=)",
                      text) is not None,
            "d3d11: Apple AGX hardware adapter absent")
    entries = module_entries(text)
    for name in ("dxgi.dll", "d3d11.dll"):
        paths = loaded_paths(entries, name)
        require(len(paths) == 1 and
                paths[0].lower().endswith("\\windows\\system32\\" + name),
                f"d3d11: {name} did not resolve from System32")
    expected_dir = PureWindowsPath(state["STATE_UMD_PATH"]).parent
    if backend == "native":
        expected = {
            "aurorad3d11.dll": state["STATE_UMD_PATH"],
        }
        forbidden = NATIVE_FORBIDDEN_MODULES
    else:
        expected = {
            "aurorad3d11triton.dll": state["STATE_UMD_PATH"],
            "dxvk_d3d11.dll": str(expected_dir / "dxvk_d3d11.dll"),
            "dxvk_dxgi.dll": str(expected_dir / "dxvk_dxgi.dll"),
            "vulkan_asahi.dll": str(expected_dir / "vulkan_asahi.dll"),
        }
        forbidden = TRITON_FORBIDDEN_MODULES
    for name, wanted in expected.items():
        paths = loaded_paths(entries, name)
        require(len(paths) == 1 and paths[0].lower() == wanted.lower(),
                f"d3d11: loaded {name} paths {paths!r}, expected {wanted!r}")
    for name in (*forbidden, "d3d10warp.dll"):
        paths = loaded_paths(entries, name)
        require(not paths,
                f"d3d11: {backend} backend unexpectedly loaded {name} ({paths!r})")
    return expected


def parse_vulkan(path: Path) -> dict[str, str]:
    text = read_text(path)
    process_succeeded(text, "vulkan")
    require(not re.search(r"(?m)^(?:FAIL:|VKFAULT)", text),
            "vulkan: probe printed a failure/fault marker")
    require(re.search(r"(?mi)^loader: .*\\windows\\system32\\vulkan-1\.dll$", text)
            is not None, "vulkan: loader did not resolve from System32")
    device = re.search(r"(?mi)^device: (.+?) \(apiVersion", text)
    require(device is not None and
            ("apple m2" in device.group(1).lower() or
             "g14s" in device.group(1).lower()),
            "vulkan: first execution device is not Apple AGX")
    require("logical device: created" in text,
            "vulkan: logical device creation evidence absent")
    require(re.search(r"(?m)^PASS: all \d+ elements correct \(mode=full\)$", text)
            is not None, "vulkan: numerical compute pass marker absent")
    return {"device": device.group(1)}


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--state", type=Path, required=True)
    parser.add_argument("--qdc", type=Path, required=True)
    parser.add_argument("--paging", type=Path, required=True)
    parser.add_argument("--post-paging", type=Path, required=True)
    parser.add_argument("--d3d11", type=Path, required=True)
    parser.add_argument("--vulkan", type=Path, required=True)
    parser.add_argument("--expected-version", default="0.1.325.0")
    parser.add_argument(
        "--d3d11-backend",
        default=None,
        help="Expected D3D11 UMD backend: native (default) or triton "
             "(defaults to AGX_WDDM_D3D11_BACKEND when set, else native)",
    )
    args = parser.parse_args()

    backend = (
        args.d3d11_backend
        if args.d3d11_backend is not None
        else os.environ.get("AGX_WDDM_D3D11_BACKEND", "native")
    )
    if backend not in VALID_D3D11_BACKENDS:
        parser.error(
            f"AGX_WDDM_D3D11_BACKEND / --d3d11-backend must be one of "
            f"{', '.join(VALID_D3D11_BACKENDS)} (got {backend!r})"
        )

    summary: dict[str, object] = {
        "schema": "aurora.apple-agx-wddm.postboot.v1",
        "expected_version": args.expected_version,
        "d3d11_backend": backend,
        "passed": False,
    }
    try:
        state = parse_state(args.state, args.expected_version, backend)
        state_summary: dict[str, str] = {
            "driver_version": state["STATE_DEVICE_VERSION"],
            "umd_path": state["STATE_UMD_PATH"],
            "vulkan_path": state["STATE_VULKAN_PATH"],
        }
        if state.get("STATE_D3D12_PATH"):
            state_summary["d3d12_path"] = state["STATE_D3D12_PATH"]
        summary["state"] = state_summary
        summary["qdc"] = parse_qdc(args.qdc)
        pre = parse_paging(args.paging, require_zero_anchor=True)
        summary["paging"] = pre
        summary["d3d11"] = parse_d3d11(args.d3d11, state, backend)
        summary["vulkan"] = parse_vulkan(args.vulkan)
        post = parse_paging(args.post_paging, require_zero_anchor=False)
        require(post["canonicalized"] >= pre["canonicalized"],
                "post-paging: canonicalization count regressed")
        for key in ("maps", "attempted", "submitted", "completions",
                    "completed", "retirements"):
            require(post[key] >= pre[key],
                    f"post-paging: direct-scanout counter {key} regressed")
        summary["post_paging"] = post
        summary["passed"] = True
    except (KeyError, ValueError, ValidationError) as error:
        summary["error"] = str(error)

    print(json.dumps(summary, indent=2, sort_keys=True))
    return 0 if summary["passed"] else 1


if __name__ == "__main__":
    sys.exit(main())
