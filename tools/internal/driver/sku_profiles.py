#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Declarative Apple Silicon Mac SKU profile resolver and parallel build runner."""

from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
import difflib
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import time
from typing import Any


VALID_FORM_FACTORS = ("laptop", "desktop", "imac")
VALID_STATUSES = ("verified", "bringup", "untested")
VALID_NVME_BOOT_TRIPLES = {
    ("AppleNvmeSart2", "NTAS2002", "sart2"),
    ("AppleNvmeSart3", "NTAS2003", "sart3"),
    ("AppleNvmeSart4", "NTAS2004", "sart4"),
}
INSTALLER_STAGES = ("storage", "halext", "oobe", "post_setup")
OUT_ARG_DRIVERS = {"centauri-wireless", "centauri-platform"}
ARTIFACT_SUFFIXES = {".sys", ".dll", ".inf", ".exe", ".cat", ".cdf"}


def _is_buildable(repo: Path, drivers: dict[str, str], host_build: dict[str, str], name: str) -> bool:
    if name not in drivers:
        return False
    if name in host_build:
        return True
    return (repo / "drivers" / drivers[name] / "build-macos.sh").is_file()


def _dedup_ordered(items: list[str]) -> list[str]:
    seen: set[str] = set()
    out: list[str] = []
    for item in items:
        if item not in seen:
            seen.add(item)
            out.append(item)
    return out


def load_catalog(
    repo: Path,
    drivers_map: dict[str, str],
    host_build: dict[str, str],
) -> tuple[list[dict[str, Any]], dict[str, dict[str, Any]]]:
    """Load, validate, and resolve all Mac SKU profiles."""
    profiles_dir = repo / "tools" / "profiles"
    families_path = profiles_dir / "families.json"
    skus_path = profiles_dir / "skus.json"

    if not families_path.is_file() or not skus_path.is_file():
        raise ValueError(f"missing SKU profile definitions under {profiles_dir}")

    families_doc = json.loads(families_path.read_text(encoding="utf-8"))
    skus_doc = json.loads(skus_path.read_text(encoding="utf-8"))

    if families_doc.get("schema_version") != 1 or skus_doc.get("schema_version") != 1:
        raise ValueError("unsupported SKU profile schema_version (expected 1)")

    base_drivers: list[str] = list(families_doc["base"])
    form_factors: dict[str, list[str]] = families_doc["form_factors"]
    traits_map: dict[str, list[str]] = families_doc["traits"]
    soc_families: dict[str, dict[str, Any]] = families_doc["soc_families"]
    stages_doc = families_doc.get("installer_driver_stages")
    if not isinstance(stages_doc, dict) or set(stages_doc) != set(INSTALLER_STAGES):
        raise ValueError(f"families.json must define installer_driver_stages for {INSTALLER_STAGES}")
    stage_by_driver = {}
    for stage in INSTALLER_STAGES:
        ids = stages_doc[stage]
        if not isinstance(ids, list):
            raise ValueError(f"installer stage {stage} must be a list of driver IDs")
        for driver in ids:
            if not isinstance(driver, str) or driver not in drivers_map or driver in stage_by_driver:
                raise ValueError(f"unknown or duplicate installer driver {driver!r} in {stage}")
            stage_by_driver[driver] = stage
    if stages_doc["storage"] != ["nvme"] or stages_doc["halext"] != ["aic-hal"]:
        raise ValueError("WinPE requires nvme as storage and aic-hal as the HAL extension")

    # A build target can produce several signed driver packages. The signer
    # and the installer must expand the same components in the same order.
    groups = families_doc["installer_package_groups"]
    if not isinstance(groups, dict):
        raise ValueError("installer_package_groups must be a mapping")
    for driver, members in groups.items():
        if (driver not in stage_by_driver or not isinstance(members, list) or len(members) < 2
                or any(not isinstance(m, str) or m not in drivers_map or m in groups for m in members)):
            raise ValueError(f"invalid installer package group {driver!r}")

    for fam_id, fam in soc_families.items():
        nvme_triple = (
            fam.get("nvme_storage_service"),
            fam.get("nvme_storage_id"),
            fam.get("nvme_boot_sart"),
        )
        if nvme_triple not in VALID_NVME_BOOT_TRIPLES:
            raise ValueError(f"family {fam_id}: invalid NVMe boot metadata {nvme_triple!r}")
        if not isinstance(fam.get("aura_make_flags"), list) or "WINDOWS=1" not in fam["aura_make_flags"]:
            raise ValueError(f"family {fam_id}: aura_make_flags must be a list including WINDOWS=1")

    resolved_list: list[dict[str, Any]] = []
    lookup: dict[str, dict[str, Any]] = {}
    seen_skus: set[str] = set()

    for raw in skus_doc["skus"]:
        sku = raw["sku"]
        if not isinstance(sku, str) or sku != sku.lower() or not sku:
            raise ValueError(f"invalid SKU identifier: {sku!r}")
        if sku in seen_skus:
            raise ValueError(f"duplicate SKU: {sku}")
        seen_skus.add(sku)

        family_id = raw["family"]
        if family_id not in soc_families:
            raise ValueError(f"{sku}: unknown family {family_id!r}")
        family = soc_families[family_id]

        form_factor = raw["form_factor"]
        if form_factor not in VALID_FORM_FACTORS or form_factor not in form_factors:
            raise ValueError(f"{sku}: invalid form_factor {form_factor!r}")

        status = raw["status"]
        if status not in VALID_STATUSES:
            raise ValueError(f"{sku}: invalid status {status!r}")

        active_traits: list[str] = list(family.get("traits", []))
        if form_factor == "laptop":
            active_traits.extend(family.get("laptop_traits", []))
        elif form_factor == "imac":
            active_traits.extend(family.get("imac_traits", []))
        elif form_factor == "desktop":
            desktop_excl = set(family.get("desktop_exclude_traits", []))
            active_traits = [t for t in active_traits if t not in desktop_excl]
            active_traits.extend(family.get("desktop_traits", []))

        sku_excl_traits = list(raw.get("exclude_traits", []))
        for tr in sku_excl_traits:
            if tr not in traits_map:
                raise ValueError(f"{sku}: unknown exclude_trait {tr!r}")
            if tr not in active_traits:
                raise ValueError(f"{sku}: exclude_trait {tr!r} was not inherited")
        active_traits = [t for t in active_traits if t not in set(sku_excl_traits)]

        for tr in raw.get("traits", []):
            if tr not in traits_map:
                raise ValueError(f"{sku}: unknown trait {tr!r}")
            active_traits.append(tr)
        active_traits = _dedup_ordered(active_traits)

        for tr in active_traits:
            if tr not in traits_map:
                raise ValueError(f"{sku}: family {family_id} references unknown trait {tr!r}")

        drivers: list[str] = list(base_drivers)
        drivers.extend(form_factors[form_factor])
        for tr in active_traits:
            drivers.extend(traits_map[tr])
        drivers.extend(raw.get("include_drivers", []))
        drivers = _dedup_ordered(drivers)

        exclude_drivers = list(raw.get("exclude_drivers", []))
        for drv in exclude_drivers:
            if drv not in drivers_map:
                raise ValueError(f"{sku}: exclude_drivers references unknown driver {drv!r}")
            if drv not in drivers:
                raise ValueError(f"{sku}: exclude_drivers {drv!r} was not present")
        if exclude_drivers:
            excl_set = set(exclude_drivers)
            drivers = [d for d in drivers if d not in excl_set]

        for drv in drivers:
            if drv not in drivers_map:
                raise ValueError(f"{sku}: unknown driver {drv!r}")
            if not _is_buildable(repo, drivers_map, host_build, drv):
                raise ValueError(f"{sku}: driver {drv!r} has no native macOS build")

        mu_target = raw.get("mu_target")
        mu_hint = raw.get("mu_hint") or (f"Tools/mu-build {mu_target}" if mu_target else None)
        aliases = [str(a) for a in raw.get("aliases", [])]
        for alias in aliases:
            if alias != alias.lower():
                raise ValueError(f"{sku}: alias must be lowercase: {alias!r}")

        routing = {stage: [] for stage in INSTALLER_STAGES}
        packages = {}
        seen_packages: set[str] = set()
        for driver in drivers:
            if driver not in stage_by_driver:
                raise ValueError(f"{sku}: unclassified installer driver {driver!r}")
            routing[stage_by_driver[driver]].append(driver)
            packages[driver] = [drivers_map[m] for m in groups.get(driver, [driver])]
            for name in packages[driver]:
                if name.casefold() in seen_packages:
                    raise ValueError(f"{sku}: duplicate installer package {name!r}")
                seen_packages.add(name.casefold())
        if not routing["storage"] or not routing["halext"]:
            raise ValueError(f"{sku}: missing required WinPE boot driver")
        nvme = tuple(raw.get(key, family[key]) for key in
                     ("nvme_storage_service", "nvme_storage_id", "nvme_boot_sart"))
        if nvme not in VALID_NVME_BOOT_TRIPLES:
            raise ValueError(f"{sku}: invalid resolved NVMe boot metadata {nvme!r}")

        profile = {
            "sku": sku,
            "name": raw["name"],
            "family": family_id,
            "soc": raw.get("soc", family["soc"]),
            "marketing_chip": raw.get("marketing_chip", family["marketing_chip"]),
            "generation": family["generation"],
            "form_factor": form_factor,
            "status": status,
            "mu_target": mu_target,
            "mu_hint": mu_hint,
            "aura_make_flags": list(raw.get("aura_make_flags", family["aura_make_flags"])),
            "aura_hint": raw.get("aura_hint", family["aura_hint"]),
            "nvme_storage_service": nvme[0],
            "nvme_storage_id": nvme[1],
            "nvme_boot_sart": nvme[2],
            "aliases": aliases,
            "traits": active_traits,
            "driver_count": len(drivers),
            "drivers": drivers,
            "installer_plan_version": 1,
            "installer_packages": packages,
            **{f"installer_{stage}_drivers": ids for stage, ids in routing.items()},
            "driver_dirs": {drv: drivers_map[drv] for drv in drivers},
        }
        resolved_list.append(profile)

        if sku in lookup:
            raise ValueError(f"SKU {sku!r} collides with alias of {lookup[sku]['sku']!r}")
        lookup[sku] = profile
        for alias in aliases:
            if alias in lookup:
                raise ValueError(
                    f"alias {alias!r} for {sku!r} collides with {lookup[alias]['sku']!r}"
                )
            lookup[alias] = profile

    return resolved_list, lookup


def resolve_sku(query: str, lookup: dict[str, dict[str, Any]]) -> dict[str, Any]:
    key = query.strip().lower()
    if key in lookup:
        return lookup[key]
    suggestions = difflib.get_close_matches(key, sorted(lookup.keys()), n=5, cutoff=0.5)
    hint = f" (did you mean: {', '.join(suggestions)}?)" if suggestions else ""
    raise SystemExit(
        f"unknown SKU or alias: {query!r}{hint}; run 'tools/driver profile list'"
    )


def filter_profiles(
    profiles: list[dict[str, Any]],
    soc: str | None = None,
    form_factor: str | None = None,
    status: str | None = None,
) -> list[dict[str, Any]]:
    out = profiles
    if soc:
        q = soc.strip().lower()
        out = [
            p
            for p in out
            if p["soc"].lower() == q
            or p["generation"].lower() == q
            or p["marketing_chip"].lower() == q
        ]
    if form_factor:
        ff = form_factor.strip().lower()
        out = [p for p in out if p["form_factor"] == ff]
    if status:
        st = status.strip().lower()
        out = [p for p in out if p["status"] == st]
    return out


def cmd_list(profiles: list[dict[str, Any]], args: argparse.Namespace) -> int:
    matched = filter_profiles(
        profiles,
        soc=args.soc,
        form_factor=args.form_factor,
        status=args.status,
    )
    if args.json:
        print(
            json.dumps(
                {
                    "schema_version": 1,
                    "count": len(matched),
                    "profiles": matched,
                },
                indent=2,
            )
        )
        return 0

    if not matched:
        print("No matching Mac SKU profiles.")
        return 0

    headers = ("SKU", "SOC", "CHIP", "FORM", "STATUS", "DRIVERS", "MU", "NAME")
    rows = [
        (
            p["sku"],
            p["soc"],
            p["marketing_chip"],
            p["form_factor"],
            p["status"],
            str(p["driver_count"]),
            p["mu_target"] or "-",
            p["name"],
        )
        for p in matched
    ]
    widths = [
        max(len(headers[i]), *(len(r[i]) for r in rows)) for i in range(len(headers))
    ]
    fmt = "  ".join(f"{{:<{w}}}" for w in widths[:-1]) + "  {}"
    print(fmt.format(*headers))
    print(fmt.format(*("-" * w for w in widths)))
    for row in rows:
        print(fmt.format(*row))
    print(f"\nTotal: {len(matched)} SKU profile(s)")
    return 0


def cmd_show(lookup: dict[str, dict[str, Any]], args: argparse.Namespace) -> int:
    profile = resolve_sku(args.sku, lookup)
    if args.json:
        print(json.dumps(profile, indent=2))
        return 0

    print(f"SKU:        {profile['sku']} ({profile['name']})")
    print(f"SoC:        {profile['soc']} ({profile['marketing_chip']}, {profile['generation']})")
    print(f"Form:       {profile['form_factor']}")
    print(f"Status:     {profile['status']}")
    if profile["aliases"]:
        print(f"Aliases:    {', '.join(profile['aliases'])}")
    print(f"Mu target:  {profile['mu_hint'] or '(none)'}")
    print(
        f"NVMe boot:  {profile['nvme_storage_service']} "
        f"({profile['nvme_storage_id']}, boot_sart={profile['nvme_boot_sart']})"
    )
    print(f"Aura hint:  {profile['aura_hint']}")
    print(f"Traits:     {', '.join(profile['traits'])}")
    print(f"\nDrivers ({profile['driver_count']}):")
    for idx, drv in enumerate(profile["drivers"], 1):
        dname = profile["driver_dirs"][drv]
        extra = " [builds Bus + WiFi + BT bundle]" if drv == "centauri-wireless" else ""
        print(f"  {idx:2d}. {drv:<20s} drivers/{dname}{extra}")
    return 0


def _sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def _collect_artifacts(out_dir: Path) -> dict[str, str]:
    artifacts: dict[str, str] = {}
    if not out_dir.is_dir():
        return artifacts
    for path in sorted(out_dir.rglob("*")):
        if not path.is_file():
            continue
        if path.suffix.lower() in ARTIFACT_SUFFIXES:
            artifacts[str(path.relative_to(out_dir))] = _sha256(path)
    return artifacts


def _plan_step(
    repo: Path,
    base_out: Path,
    drv: str,
    profile: dict[str, Any],
) -> dict[str, Any]:
    driver_out = base_out / drv
    driver_cli = str(repo / "tools" / "driver")
    if drv in OUT_ARG_DRIVERS:
        cmd = [sys.executable, driver_cli, "build", drv, "--out", str(driver_out)]
        env_overrides: dict[str, str] = {}
        display = f"tools/driver build {drv} --out {driver_out}"
    else:
        cmd = [sys.executable, driver_cli, "build", drv]
        env_overrides = {"OUT_DIR": str(driver_out)}
        if drv == "nvme" and profile.get("nvme_boot_sart"):
            env_overrides["NTASI_APPLE_NVME_INTERNAL_BOOT"] = "1"
            env_overrides["NTASI_APPLE_NVME_BOOT_SART"] = str(profile["nvme_boot_sart"])
        env_prefix = " ".join(f"{k}={v}" for k, v in env_overrides.items())
        display = f"{env_prefix} tools/driver build {drv}"
    return {
        "driver": drv,
        "out_dir": str(driver_out),
        "command": cmd,
        "env_overrides": env_overrides,
        "display": display,
    }


def _check_toolchain_env(env: dict[str, str]) -> None:
    ws = env.get("AURORA_ASAHI_WORKSPACE")
    wdk = env.get("WDK_ROOT")
    sdk = env.get("SDK_ROOT")
    if ws:
        if not Path(ws).is_dir():
            raise SystemExit(
                f"AURORA_ASAHI_WORKSPACE does not exist: {ws}\n"
                "Set AURORA_ASAHI_WORKSPACE to your toolchain workspace, or pass --dry-run."
            )
        return
    if wdk and sdk:
        if not Path(wdk).is_dir() or not Path(sdk).is_dir():
            raise SystemExit(
                f"WDK_ROOT ({wdk}) or SDK_ROOT ({sdk}) does not exist; pass --dry-run to inspect the plan."
            )
        return
    raise SystemExit(
        "AURORA_ASAHI_WORKSPACE is not set (and WDK_ROOT/SDK_ROOT are not both set).\n"
        "Set AURORA_ASAHI_WORKSPACE=/path/to/asahi-workspace to cross-build ARM64 drivers, "
        "or pass --dry-run to print the build plan."
    )


def cmd_build(
    repo: Path,
    lookup: dict[str, dict[str, Any]],
    base_env: dict[str, str],
    args: argparse.Namespace,
) -> int:
    profile = resolve_sku(args.sku, lookup)
    if args.jobs < 1:
        raise SystemExit(f"--jobs must be >= 1 (got {args.jobs})")

    drivers = list(profile["drivers"])
    if args.only:
        requested = [item.strip() for item in args.only.split(",") if item.strip()]
        if not requested:
            raise SystemExit("--only must list at least one driver")
        invalid = [d for d in requested if d not in profile["drivers"]]
        if invalid:
            raise SystemExit(
                f"--only driver(s) not in profile '{profile['sku']}': {', '.join(invalid)}"
            )
        drivers = _dedup_ordered(requested)

    out_root = (
        Path(args.out).expanduser().resolve()
        if args.out
        else (repo / "build" / "profiles" / profile["sku"]).resolve()
    )
    steps = [_plan_step(repo, out_root, drv, profile) for drv in drivers]

    if args.dry_run:
        if args.json:
            print(
                json.dumps(
                    {
                        "schema_version": 1,
                        "dry_run": True,
                        "sku": profile["sku"],
                        "name": profile["name"],
                        "soc": profile["soc"],
                        "jobs": args.jobs,
                        "out_dir": str(out_root),
                        "driver_count": len(steps),
                        "steps": steps,
                    },
                    indent=2,
                )
            )
            return 0
        print(
            f"[dry-run] {profile['sku']} ({profile['name']} — {profile['soc']}, "
            f"{len(steps)} drivers, jobs={args.jobs})"
        )
        print(f"Output: {out_root}")
        for idx, step in enumerate(steps, 1):
            print(f"  {idx:2d}. {step['display']}")
        return 0

    _check_toolchain_env(base_env)

    logs_dir = out_root / "logs"
    logs_dir.mkdir(parents=True, exist_ok=True)

    wall_start = time.monotonic()
    total = len(steps)

    if not args.json:
        print(
            f"Building {total} driver(s) for {profile['sku']} "
            f"({profile['name']}, {profile['soc']}) with --jobs {args.jobs}"
        )
        print(f"Output: {out_root}")

    def run_one(step: dict[str, Any]) -> dict[str, Any]:
        drv = step["driver"]
        drv_out = Path(step["out_dir"])
        log_path = logs_dir / f"{drv}.log"
        # build-apple-centauri.py refuses an existing output directory.
        if drv in OUT_ARG_DRIVERS and drv_out.exists():
            shutil.rmtree(drv_out)
        child_env = base_env.copy()
        child_env.update(step["env_overrides"])

        t0 = time.monotonic()
        proc = subprocess.run(
            step["command"],
            cwd=repo,
            env=child_env,
            text=True,
            capture_output=True,
        )
        elapsed = round(time.monotonic() - t0, 3)
        log_text = f"$ {step['display']}\n{proc.stdout}{proc.stderr}"
        log_path.write_text(log_text, encoding="utf-8")

        artifacts = _collect_artifacts(drv_out) if proc.returncode == 0 else {}
        return {
            "driver": drv,
            "status": "pass" if proc.returncode == 0 else "fail",
            "exit_code": proc.returncode,
            "duration_seconds": elapsed,
            "out_dir": str(drv_out),
            "log_path": str(log_path),
            "artifacts": artifacts,
            "stderr_tail": (proc.stdout + proc.stderr).splitlines()[-25:] if proc.returncode != 0 else [],
        }

    results_by_driver: dict[str, dict[str, Any]] = {}
    completed = 0
    failed = 0
    first_failure_seen = False

    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        future_map = {pool.submit(run_one, step): step for step in steps}
        for future in as_completed(future_map):
            step = future_map[future]
            if future.cancelled():
                continue
            res = future.result()
            results_by_driver[res["driver"]] = res
            completed += 1
            if res["status"] == "pass":
                if not args.json:
                    print(
                        f"  [{completed:2d}/{total}] PASS  {res['driver']:<20s} "
                        f"({res['duration_seconds']:.2f}s)"
                    )
            else:
                failed += 1
                if not args.json:
                    print(
                        f"  [{completed:2d}/{total}] FAIL  {res['driver']:<20s} "
                        f"(exit {res['exit_code']}, {res['duration_seconds']:.2f}s) "
                        f"— {res['log_path']}",
                        file=sys.stderr,
                    )
                if not args.keep_going and not first_failure_seen:
                    first_failure_seen = True
                    for pending in future_map:
                        pending.cancel()

    ordered_results: list[dict[str, Any]] = []
    skipped = 0
    for step in steps:
        drv = step["driver"]
        if drv in results_by_driver:
            ordered_results.append(results_by_driver[drv])
        else:
            skipped += 1
            ordered_results.append(
                {
                    "driver": drv,
                    "status": "skipped",
                    "exit_code": None,
                    "duration_seconds": 0.0,
                    "out_dir": step["out_dir"],
                    "log_path": None,
                    "artifacts": {},
                }
            )

    wall_seconds = round(time.monotonic() - wall_start, 3)
    passed = sum(1 for r in ordered_results if r["status"] == "pass")

    summary = {
        "schema_version": 1,
        "dry_run": False,
        "sku": profile["sku"],
        "name": profile["name"],
        "soc": profile["soc"],
        "jobs": args.jobs,
        "out_dir": str(out_root),
        "total": total,
        "passed": passed,
        "failed": failed,
        "skipped": skipped,
        "wall_seconds": wall_seconds,
        "results": [
            {k: v for k, v in r.items() if k != "stderr_tail"} for r in ordered_results
        ],
    }
    summary_path = out_root / "profile-build-summary.json"
    summary_path.write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")

    if args.json:
        print(json.dumps(summary, indent=2))
    else:
        print(
            f"\nSummary ({profile['sku']}): {passed} passed, {failed} failed, "
            f"{skipped} skipped in {wall_seconds:.2f}s wall time"
        )
        ran = [r for r in ordered_results if r["status"] in ("pass", "fail")]
        if ran:
            slowest = sorted(ran, key=lambda r: r["duration_seconds"], reverse=True)[:3]
            slow_str = ", ".join(
                f"{r['driver']} ({r['duration_seconds']:.2f}s)" for r in slowest
            )
            print(f"Slowest: {slow_str}")
        print(f"Receipt: {summary_path}")
        if failed:
            print("\nFailure details:", file=sys.stderr)
            for r in ordered_results:
                if r["status"] == "fail":
                    print(f"--- {r['driver']} ({r['log_path']}) ---", file=sys.stderr)
                    for line in r.get("stderr_tail", []):
                        print(f"  {line}", file=sys.stderr)

    return 0 if failed == 0 else 1


def register_subparser(subparsers: Any) -> None:
    profile_parser = subparsers.add_parser(
        "profile",
        help="list, inspect, or cross-build declarative Mac SKU driver profiles",
    )
    profile_sub = profile_parser.add_subparsers(dest="profile_action", required=True)

    list_p = profile_sub.add_parser("list", help="list Apple Silicon Mac SKU profiles")
    list_p.add_argument("--soc", help="filter by SoC (e.g. T6031), generation (e.g. M5), or chip")
    list_p.add_argument("--form-factor", choices=VALID_FORM_FACTORS, help="filter by form factor")
    list_p.add_argument("--status", choices=VALID_STATUSES, help="filter by bring-up status")
    list_p.add_argument("--json", action="store_true", help="emit JSON")

    show_p = profile_sub.add_parser("show", help="show resolved drivers and hints for one Mac SKU")
    show_p.add_argument("sku", help="board SKU (e.g. j516c, j813) or alias (case-insensitive)")
    show_p.add_argument("--json", action="store_true", help="emit JSON")

    default_jobs = min(max(os.cpu_count() or 1, 1), 8)
    build_p = profile_sub.add_parser(
        "build",
        help="parallel macOS ARM64 cross-build for a Mac SKU's driver set",
    )
    build_p.add_argument("sku", help="board SKU (e.g. j516c, j813) or alias (case-insensitive)")
    build_p.add_argument(
        "--jobs",
        "-j",
        type=int,
        default=default_jobs,
        help=f"parallel build workers (default: {default_jobs})",
    )
    build_p.add_argument("--dry-run", action="store_true", help="print build plan without compiling")
    build_p.add_argument("--out", help="output directory (default: build/profiles/<sku>)")
    build_p.add_argument(
        "--only",
        help="comma-separated subset of drivers from the SKU profile to build",
    )
    build_p.add_argument(
        "--keep-going",
        action="store_true",
        help="continue building remaining drivers after a failure",
    )
    build_p.add_argument("--json", action="store_true", help="emit JSON build plan or summary")

    sign_p = profile_sub.add_parser(
        "sign",
        help="batch embed-sign and catalog all built drivers for a Mac SKU",
    )
    sign_p.add_argument("sku", help="board SKU (e.g. j516c, j813) or alias (case-insensitive)")
    sign_p.add_argument("arguments", nargs=argparse.REMAINDER)


def dispatch(
    repo: Path,
    drivers_map: dict[str, str],
    host_build: dict[str, str],
    env: dict[str, str],
    args: argparse.Namespace,
) -> int:
    try:
        profiles, lookup = load_catalog(repo, drivers_map, host_build)
    except (OSError, ValueError, KeyError, json.JSONDecodeError) as err:
        raise SystemExit(f"invalid Mac SKU profile catalog: {err}") from None

    if args.profile_action == "list":
        return cmd_list(profiles, args)
    if args.profile_action == "show":
        return cmd_show(lookup, args)
    if args.profile_action == "build":
        return cmd_build(repo, lookup, env, args)
    if args.profile_action == "sign":
        profile = resolve_sku(args.sku, lookup)
        tool = repo / "tools" / "internal" / "driver" / "batch-sign-and-catalog.py"
        if not tool.is_file():
            raise SystemExit(f"missing batch signing tool: {tool}")
        cmd = [sys.executable, str(tool), "--sku", profile["sku"], *args.arguments]
        return subprocess.run(cmd, cwd=repo, env=env).returncode
    raise SystemExit(f"unknown profile action: {args.profile_action}")
