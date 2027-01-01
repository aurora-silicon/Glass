# SPDX-License-Identifier: MIT
from __future__ import annotations

import json
from dataclasses import dataclass
from pathlib import Path
from typing import TYPE_CHECKING

if TYPE_CHECKING:
    from .config import Config


@dataclass(frozen=True, slots=True)
class AcceptanceCandidate:
    profile: str
    mu_artifacts: Path
    firmware_sha256: str


@dataclass(frozen=True, slots=True)
class TargetSpec:
    schema: str
    name: str
    description: str
    boot_runner: Path
    mu_build_script: Path
    mu_firmware_name: str
    m1n1_build_script: Path
    mu_output: Path
    m1n1_output: Path
    default_profile: str
    required_features: frozenset[str]
    left_usb3_acceptance: AcceptanceCandidate | None
    usb_left_port: int
    usb_right_port: int
    usb_xhci_aliases: tuple[tuple[str, int, int, int], ...]
    mtp_staging_alias: tuple[int, int, int]
    usb4_down_adapter: int
    usb4_lane_adapters: tuple[int, ...]
    usb4_ports: tuple[int, ...]

    @classmethod
    def load(cls, config: "Config") -> "TargetSpec":
        manifest = config.drivers / "targets" / config.target / "target.json"
        raw = json.loads(manifest.read_text(encoding="utf-8"))
        schema = raw.get("schema")
        if schema not in {"aurora.target.v1", "aurora.target.v2"} or raw.get("name") != config.target:
            raise RuntimeError(f"invalid Aurora target manifest: {manifest}")

        def relative(root: Path, key: str) -> Path:
            value = Path(raw[key])
            if value.is_absolute() or ".." in value.parts:
                raise RuntimeError(f"target manifest {key} must be a safe relative path")
            return root / value

        def integer(value, label: str) -> int:
            if isinstance(value, str):
                try:
                    value = int(value, 0)
                except ValueError as error:
                    raise RuntimeError(f"target manifest {label} is not an integer") from error
            if not isinstance(value, int) or value < 0:
                raise RuntimeError(f"target manifest {label} is not a non-negative integer")
            return value

        if schema == "aurora.target.v2":
            hardware = raw.get("hardware")
            if not isinstance(hardware, dict) or set(hardware) != {"usb", "usb4"}:
                raise RuntimeError("target manifest hardware must define usb and usb4")
            usb = hardware["usb"]
            usb4 = hardware["usb4"]
            if not isinstance(usb, dict) or set(usb) != {"left_port", "right_port", "xhci_aliases", "mtp_staging_alias"}:
                raise RuntimeError("target manifest hardware.usb has invalid fields")
            if not isinstance(usb4, dict) or set(usb4) != {"ports", "down_adapter", "lane_adapters"}:
                raise RuntimeError("target manifest hardware.usb4 has invalid fields")
            aliases = []
            for index, alias in enumerate(usb["xhci_aliases"]):
                if not isinstance(alias, dict) or set(alias) != {"label", "guest", "physical", "size"}:
                    raise RuntimeError(f"target manifest xhci_aliases[{index}] has invalid fields")
                aliases.append((
                    alias["label"],
                    integer(alias["guest"], f"xhci_aliases[{index}].guest"),
                    integer(alias["physical"], f"xhci_aliases[{index}].physical"),
                    integer(alias["size"], f"xhci_aliases[{index}].size"),
                ))
            mtp = usb["mtp_staging_alias"]
            if not isinstance(mtp, dict) or set(mtp) != {"guest", "physical", "size"}:
                raise RuntimeError("target manifest mtp_staging_alias has invalid fields")
            usb_left_port = integer(usb["left_port"], "hardware.usb.left_port")
            usb_right_port = integer(usb["right_port"], "hardware.usb.right_port")
            usb_xhci_aliases = tuple(aliases)
            mtp_staging_alias = (
                integer(mtp["guest"], "mtp_staging_alias.guest"),
                integer(mtp["physical"], "mtp_staging_alias.physical"),
                integer(mtp["size"], "mtp_staging_alias.size"),
            )
            usb4_down_adapter = integer(usb4["down_adapter"], "hardware.usb4.down_adapter")
            usb4_lane_adapters = tuple(
                integer(value, f"hardware.usb4.lane_adapters[{index}]")
                for index, value in enumerate(usb4["lane_adapters"])
            )
            usb4_ports = tuple(
                integer(value, f"hardware.usb4.ports[{index}]")
                for index, value in enumerate(usb4["ports"])
            )
            if not usb_xhci_aliases or not usb4_lane_adapters or not usb4_ports:
                raise RuntimeError("target manifest USB alias/adapter lists must not be empty")
        else:
            # v1 target manifests predate target-owned handoff data. Preserve
            # their historical J414s behavior while new manifests must be v2.
            usb_left_port, usb_right_port = 1, 2
            usb_xhci_aliases = (
                ("left / boot", 0x60000000, 0xB02280000, 0x10000),
                ("right", 0x61000000, 0xF02280000, 0x10000),
            )
            mtp_staging_alias = (0x1800000, 0x10020000000, 0x100000)
            usb4_down_adapter, usb4_lane_adapters, usb4_ports = 4, (1, 2), (0, 1, 2)

        mu_firmware_name = raw.get("mu_firmware_name")
        if mu_firmware_name is None and schema == "aurora.target.v1":
            mu_firmware_name = "MACBOOKPROEARLY2023_EFI.fd"
        if (
            not isinstance(mu_firmware_name, str)
            or not mu_firmware_name
            or Path(mu_firmware_name).name != mu_firmware_name
            or mu_firmware_name in (".", "..")
        ):
            raise RuntimeError("target manifest mu_firmware_name must be a bare file name")

        acceptance = raw.get("acceptance_candidates", {}).get("left_usb3_only")
        left_usb3_acceptance = None
        if acceptance is not None:
            if set(acceptance) != {"profile", "mu_artifacts", "firmware_sha256"}:
                raise RuntimeError("left_usb3_only acceptance candidate has invalid fields")
            value = Path(acceptance["mu_artifacts"])
            digest = acceptance["firmware_sha256"]
            if value.is_absolute() or ".." in value.parts:
                raise RuntimeError("left_usb3_only mu_artifacts must be a safe relative path")
            if not isinstance(digest, str) or len(digest) != 64 or any(
                character not in "0123456789abcdef" for character in digest
            ):
                raise RuntimeError("left_usb3_only firmware_sha256 is invalid")
            left_usb3_acceptance = AcceptanceCandidate(
                profile=acceptance["profile"],
                mu_artifacts=config.drivers / value,
                firmware_sha256=digest,
            )

        return cls(
            schema=schema,
            name=raw["name"],
            description=raw["description"],
            boot_runner=relative(config.drivers, "boot_runner"),
            mu_build_script=relative(config.mu, "mu_build_script"),
            mu_firmware_name=mu_firmware_name,
            m1n1_build_script=(
                relative(config.m1n1, "m1n1_build_script")
                if schema == "aurora.target.v2"
                else config.m1n1 / "tools" / "build-j414s-windows-unified.py"
            ),
            mu_output=relative(config.drivers, "mu_output"),
            m1n1_output=relative(config.drivers, "m1n1_output"),
            default_profile=raw["default_profile"],
            required_features=frozenset(raw.get("required_features", ())),
            left_usb3_acceptance=left_usb3_acceptance,
            usb_left_port=usb_left_port,
            usb_right_port=usb_right_port,
            usb_xhci_aliases=usb_xhci_aliases,
            mtp_staging_alias=mtp_staging_alias,
            usb4_down_adapter=usb4_down_adapter,
            usb4_lane_adapters=usb4_lane_adapters,
            usb4_ports=usb4_ports,
        )
