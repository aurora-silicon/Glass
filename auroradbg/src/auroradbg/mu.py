# SPDX-License-Identifier: MIT
from __future__ import annotations

import hashlib
import json
import os
import platform
import re
import shutil
import subprocess
from dataclasses import dataclass
from pathlib import Path
from typing import Callable

from .config import Config
from .source_state import SourceState, git_source_state
from .target import TargetSpec


MANIFEST_SCHEMA = "aurora.mu-firmware.v1"
HEX40 = re.compile(r"[0-9a-f]{40}")
SHA256_HEX = re.compile(r"[0-9a-f]{64}")
HID_DEFINE = "BLD_*_NTASI_GPU_ACPI_HID"

# ABG keeps its logical profile names for CLI/RPC compatibility, but current
# Mu (Tools/seal.py) has no profile table: a build is a device plus features.
# Each ABG profile below is therefore a thin, fail-closed preset over Mu's
# Tools/mu-build --with/--without feature flags. The resolved configuration
# slug (j414s, j414s-gpu-acpi, ...) is computed with the same stable ordering
# as Platform/Features.py::slug, and the sealed manifest must prove the same
# feature membership and derived defines before ABG treats it as runnable.
#
# Mu v1 deliberately cannot express the old profiles with a custom USB3 pipe
# mask (the *-usb3-dual presets) or a non-zero routed USB4 mask
# (internal-storage-usb4): Platform/Features.py derives those defines itself.
# Those profiles fail closed instead of silently building a different image.


@dataclass(frozen=True, slots=True)
class MuProfileSpec:
    with_features: tuple[str, ...] = ()
    without_features: tuple[str, ...] = ()
    ans: bool = True
    storage: bool = True
    gpu: bool = True
    gpu_acpi: bool = True
    wireless: bool = True
    xhc2: bool = True
    extra_features: frozenset[str] = frozenset()

    @property
    def gpu_acpi_hid(self) -> str:
        return "NTAS0024" if self.gpu_acpi else "NTAS0023"

    def configuration(self, device: str) -> str:
        parts = [device]
        parts += [f"+{name}" for name in self.with_features]
        parts += [f"-{name}" for name in self.without_features]
        return "".join(parts)

    def feature_membership(self) -> dict[str, bool]:
        return {
            "ans": self.ans,
            "ans-acpi": self.ans,
            "ans-dxe": self.ans and self.storage,
            "ans-block-io": self.ans and self.storage,
            "ans-preserve": self.ans and self.storage,
            "gpu": self.gpu,
            "gpu-acpi": self.gpu_acpi,
            "wireless": self.wireless,
            "xhc2": self.xhc2,
            **{name: True for name in self.extra_features},
        }

    def expected_defines(self) -> dict[str, str]:
        storage_on = self.ans and self.storage
        bool_value = lambda enabled: "TRUE" if enabled else "FALSE"  # noqa: E731
        flag_value = lambda enabled: "1" if enabled else "0"  # noqa: E731
        return {
            "BLD_*_NTASI_ENABLE_ANS": bool_value(self.ans),
            "BLD_*_NTASI_ANS_PUBLISH_ACPI": bool_value(self.ans),
            "BLD_*_NTASI_ANS_DXE_BRINGUP": bool_value(storage_on),
            "BLD_*_NTASI_ANS_PUBLISH_BLOCK_IO": bool_value(storage_on),
            "BLD_*_NTASI_ANS_PRESERVE_FOR_OS": bool_value(storage_on),
            "BLD_*_NTASI_GPU_RESOURCE_PROFILE": flag_value(self.gpu),
            "BLD_*_NTASI_ENABLE_GPU_ACPI_PUBLICATION": flag_value(self.gpu_acpi),
            "BLD_*_NTASI_ENABLE_WIRELESS_DART_HANDOFF": flag_value(self.wireless),
            "BLD_*_NTASI_ENABLE_XHC2": flag_value(self.xhc2),
            "BLD_*_NTASI_ENABLE_DISPLAY_INTERRUPTS": flag_value(
                "display-interrupts" in self.extra_features
            ),
            "BLD_*_NTASI_ENABLE_AOP_PUBLICATION": flag_value(
                "aop" in self.extra_features
            ),
            HID_DEFINE: "24" if self.gpu_acpi else "23",
            "BLD_*_NTASI_USB3_PIPE_SWITCH_PORT_MASK": "0x4" if self.xhc2 else "0x2",
            "BLD_*_NTASI_USB4_ROUTED_PIPE_SWITCH_PORT_MASK": "0x0",
        }


def _make_profile(
    *,
    ans: bool = True,
    storage: bool = True,
    gpu: bool = True,
    gpu_acpi: bool = True,
    wireless: bool = True,
    xhc2: bool = True,
    with_features: tuple[str, ...] = (),
) -> MuProfileSpec:
    if not gpu:
        raise ValueError("GPU is mandatory for every ABG Mu profile")
    if not ans and storage:
        raise ValueError("ANS storage features require ans=True")
    extras = frozenset(with_features)
    without: list[str] = []
    if not ans:
        without.extend(("ans", "ans-acpi", "ans-dxe", "ans-block-io", "ans-preserve"))
    elif not storage:
        without.extend(("ans-dxe", "ans-block-io", "ans-preserve"))
    if not gpu_acpi:
        without.append("gpu-acpi")
    if not wireless:
        without.append("wireless")
    if not xhc2:
        without.append("xhc2")
    if extras & set(without):
        raise ValueError("a Mu profile cannot both enable and disable a feature")
    return MuProfileSpec(
        with_features=tuple(sorted(extras)),
        without_features=tuple(sorted(without)),
        ans=ans,
        storage=ans and storage,
        gpu=gpu,
        gpu_acpi=gpu_acpi,
        wireless=wireless,
        xhc2=xhc2,
        extra_features=extras,
    )


DEFAULT_PROFILE = "internal-storage"

# Logical feature decisions preserved by abg boot / mu CLI. The final
# "--with"/"--without" flags are the only thing handed to Tools/mu-build.
SAFE_PROFILES = {
    (True, True, True): "internal-storage",
    (True, False, True): "ans-gpu",
    (False, True, True): "gpu-wireless",
    (False, False, True): "gpu",
    (True, True, False): "ans-gpu-wireless-no-xhc2",
    (True, False, False): "ans-gpu-no-xhc2",
    (False, True, False): "gpu-wireless-no-xhc2",
    (False, False, False): "gpu-no-xhc2",
}

PROFILE_SPECS: dict[str, MuProfileSpec] = {
    "internal-storage": _make_profile(),
    "internal-storage-dcpirq": _make_profile(with_features=("display-interrupts",)),
    "internal-storage-aop-mic": _make_profile(with_features=("aop",)),
    "internal-storage-gpu-noacpi": _make_profile(gpu_acpi=False),
    "internal-storage-gpu-noacpi-no-wireless": _make_profile(
        gpu_acpi=False, wireless=False
    ),
    "gpu-noacpi": _make_profile(
        ans=False, storage=False, gpu_acpi=False, wireless=False
    ),
    "ans-gpu-wireless": _make_profile(storage=False),
    "ans-gpu": _make_profile(storage=False, wireless=False),
    "gpu-wireless": _make_profile(ans=False, storage=False),
    "gpu": _make_profile(ans=False, storage=False, wireless=False),
    "gpu-no-xhc2": _make_profile(
        ans=False, storage=False, wireless=False, xhc2=False
    ),
    "ans-gpu-no-xhc2": _make_profile(storage=False, wireless=False, xhc2=False),
    "gpu-wireless-no-xhc2": _make_profile(
        ans=False, storage=False, xhc2=False
    ),
    "ans-gpu-wireless-no-xhc2": _make_profile(storage=False, xhc2=False),
}

UNSUPPORTED_V1_PROFILES = {
    "internal-storage-usb4": (
        "Mu v1 always derives BLD_*_NTASI_USB4_ROUTED_PIPE_SWITCH_PORT_MASK "
        "as 0x0 and has no routed-USB4 feature"
    ),
    "ans-gpu-wireless-usb3-dual": (
        "Mu v1 derives the USB3 pipe mask from xhc2 only and cannot express "
        "the dual-port 0x6 mask"
    ),
    "ans-gpu-usb3-dual": (
        "Mu v1 derives the USB3 pipe mask from xhc2 only and cannot express "
        "the dual-port 0x6 mask"
    ),
    "gpu-wireless-usb3-dual": (
        "Mu v1 derives the USB3 pipe mask from xhc2 only and cannot express "
        "the dual-port 0x6 mask"
    ),
    "gpu-usb3-dual": (
        "Mu v1 derives the USB3 pipe mask from xhc2 only and cannot express "
        "the dual-port 0x6 mask"
    ),
}

COMMON_TOOL_DIRS = (
    Path("/opt/homebrew/bin"),
    Path("/opt/homebrew/sbin"),
    Path("/usr/local/bin"),
    Path("/usr/bin"),
    Path("/bin"),
)


def profile_spec(profile: str) -> MuProfileSpec:
    if profile in UNSUPPORTED_V1_PROFILES:
        raise ValueError(
            f"Mu profile {profile!r} is not buildable as {MANIFEST_SCHEMA}: "
            f"{UNSUPPORTED_V1_PROFILES[profile]}"
        )
    spec = PROFILE_SPECS.get(profile)
    if spec is None:
        raise ValueError(
            f"unknown Mu profile {profile!r}: GPU is mandatory for every "
            f"{MANIFEST_SCHEMA} configuration"
        )
    return spec


def _find_tool(name: str, *preferred: Path) -> Path | None:
    """Find build tools even when launchd supplies its minimal default PATH."""
    for candidate in preferred:
        if candidate.is_file():
            return candidate
    if found := shutil.which(name):
        return Path(found)
    for directory in COMMON_TOOL_DIRS:
        candidate = directory / name
        if candidate.is_file():
            return candidate
    return None


class MuBuilder:
    def __init__(self, config: Config):
        self.config = config
        self.target = TargetSpec.load(config)

    def profiles(self) -> list[str]:
        return sorted(PROFILE_SPECS)

    def resolve_profile(
        self, *, ans=True, wireless=True, xhc2=True, usb3_left=False,
        usb4_left=False,
    ) -> str:
        """Map the requested port decisions onto one ABG profile preset.

        Mu v1 derives its USB3 pipe mask solely from the xhc2 feature: 0x4
        when XHC2 is visible, 0x2 when it is hidden. There is no feature for
        the old dual-port 0x6 mask, so `usb3_left` together with visible XHC2
        is refused rather than silently launching an image that omits the
        left-port switch. A USB4-left tunnel is brought up by m1n1, not Mu;
        it selects the same preset as before but has its own sealed-mask
        contract at boot validation.
        """
        if usb3_left and usb4_left:
            raise ValueError(
                "left port cannot be both direct USB3 and a USB4 tunnel: "
                "they are different PIPE mux values on the same PHY"
            )
        if xhc2 and usb3_left:
            raise ValueError(
                "left direct USB3 with visible XHC2 needs a dual-port 0x6 "
                f"Mu build, which {MANIFEST_SCHEMA} cannot express; use "
                "--no-xhc2 for left-only USB3"
            )
        profile = SAFE_PROFILES[(bool(ans), bool(wireless), bool(xhc2))]
        return self.require_safe_profile(profile)

    def require_safe_profile(self, profile: str) -> str:
        spec = profile_spec(profile)
        if not spec.gpu:
            raise ValueError(
                f"refusing unsafe Mu profile {profile!r}: GPU is mandatory"
            )
        if profile.startswith("internal-storage") and not (
            spec.ans and spec.storage
        ):
            raise ValueError(
                f"refusing unsafe Mu profile {profile!r}: internal storage "
                "additionally requires ANS DXE, ACPI, Block I/O, and live handoff"
            )
        return profile

    @property
    def output_root(self) -> Path:
        return self.target.mu_output

    def configuration(self, profile: str) -> str:
        return profile_spec(profile).configuration(self.target.name)

    def _commit(self) -> str:
        return subprocess.check_output(
            ["git", "-C", str(self.config.mu), "rev-parse", "HEAD"], text=True
        ).strip()

    def _validate_v1_manifest(
        self,
        manifest: dict,
        *,
        profile: str,
        spec: MuProfileSpec,
        commit: str,
        manifest_path: Path,
    ) -> tuple[Path, str]:
        if not isinstance(manifest, dict):
            raise ValueError("Mu manifest must be a JSON object")
        if manifest.get("schema") != MANIFEST_SCHEMA:
            raise ValueError(f"unsupported Mu manifest schema {manifest.get('schema')!r}")
        if manifest.get("device") != self.target.name:
            raise ValueError(
                f"Mu manifest device {manifest.get('device')!r} does not match "
                f"target {self.target.name!r}"
            )
        configuration = spec.configuration(self.target.name)
        if manifest.get("configuration") != configuration:
            raise ValueError(
                f"Mu manifest configuration {manifest.get('configuration')!r} "
                f"does not match {configuration!r}"
            )
        source = manifest.get("source")
        if not isinstance(source, dict):
            raise ValueError("Mu manifest has no source record")
        source_commit = source.get("commit")
        if not isinstance(source_commit, str) or not HEX40.fullmatch(source_commit):
            raise ValueError("Mu manifest source.commit is not lowercase 40-hex")
        if source_commit != commit:
            raise ValueError(
                f"Mu manifest source.commit {source_commit} does not match "
                f"checkout commit {commit}"
            )
        if not isinstance(source.get("clean"), bool):
            raise ValueError("Mu manifest source.clean is not a boolean")

        features_on = manifest.get("features_on")
        features_off = manifest.get("features_off")
        if not isinstance(features_on, list) or not all(
            isinstance(name, str) and name for name in features_on
        ):
            raise ValueError("Mu manifest features_on is not a list of names")
        if not isinstance(features_off, list) or not all(
            isinstance(name, str) and name for name in features_off
        ):
            raise ValueError("Mu manifest features_off is not a list of names")
        if len(set(features_on)) != len(features_on) or len(set(features_off)) != len(features_off):
            raise ValueError("Mu manifest feature lists contain duplicates")
        if set(features_on) & set(features_off):
            raise ValueError("Mu manifest features_on and features_off overlap")
        on = set(features_on)
        off = set(features_off)
        for feature, expected in spec.feature_membership().items():
            if expected:
                if feature not in on or feature in off:
                    raise ValueError(
                        f"Mu manifest does not prove required feature {feature!r} "
                        f"for profile {profile!r}"
                    )
            else:
                if feature in on or feature not in off:
                    raise ValueError(
                        f"Mu manifest unexpectedly has feature {feature!r} "
                        f"for profile {profile!r}"
                    )
        required = {"gpu"} | set(self.target.required_features)
        missing = sorted(feature for feature in required if feature not in on)
        if missing:
            raise ValueError(
                f"Mu manifest lacks mandatory target features: {', '.join(missing)}"
            )

        defines = manifest.get("defines")
        if not isinstance(defines, dict) or not all(
            isinstance(key, str) and isinstance(value, str)
            for key, value in defines.items()
        ):
            raise ValueError("Mu manifest defines is not a string map")
        if HID_DEFINE not in defines:
            raise ValueError(f"Mu manifest lacks {HID_DEFINE}")
        expected_hid = "24" if spec.gpu_acpi else "23"
        if defines[HID_DEFINE] != expected_hid:
            raise ValueError(
                f"Mu manifest {HID_DEFINE}={defines[HID_DEFINE]!r}, "
                f"expected {expected_hid!r} for profile {profile!r}"
            )
        for key, expected in spec.expected_defines().items():
            if key not in defines:
                raise ValueError(f"Mu manifest lacks define {key}")
            if defines[key] != expected:
                raise ValueError(
                    f"Mu manifest define {key}={defines[key]!r} does not match "
                    f"expected {expected!r}"
                )

        record = manifest.get("firmware")
        if not isinstance(record, dict):
            raise ValueError("Mu manifest omits its firmware record")
        firmware_name = record.get("name")
        if (
            not isinstance(firmware_name, str)
            or not firmware_name
            or Path(firmware_name).name != firmware_name
            or firmware_name in (".", "..")
        ):
            raise ValueError("Mu manifest firmware.name is not a bare file name")
        expected_name = self.target.mu_firmware_name
        if firmware_name != expected_name:
            raise ValueError(
                f"Mu manifest firmware.name {firmware_name!r} does not match "
                f"{expected_name!r}"
            )
        artifacts_dir = manifest_path.parent.resolve()
        firmware = manifest_path.parent / firmware_name
        if firmware.is_symlink():
            raise ValueError(f"Mu manifest firmware must not be a symlink: {firmware}")
        try:
            firmware.resolve(strict=False).relative_to(artifacts_dir)
        except ValueError as exc:
            raise ValueError(
                f"Mu manifest firmware escapes artifact directory: {firmware}"
            ) from exc
        if not firmware.is_file():
            raise ValueError(f"Mu manifest firmware is missing: {firmware}")
        size = record.get("size")
        if isinstance(size, bool) or not isinstance(size, int) or size <= 0:
            raise ValueError("Mu manifest firmware.size is not a positive integer")
        if size != firmware.stat().st_size:
            raise ValueError(
                f"Mu manifest firmware.size {size} does not match "
                f"{firmware.stat().st_size}"
            )
        recorded_sha = record.get("sha256")
        if not isinstance(recorded_sha, str) or not SHA256_HEX.fullmatch(recorded_sha):
            raise ValueError("Mu manifest firmware.sha256 is not lowercase 64-hex")
        digest = hashlib.sha256(firmware.read_bytes()).hexdigest()
        if recorded_sha != digest:
            raise ValueError(
                "Mu v1 firmware hash mismatch: manifest records "
                f"{recorded_sha}, file hashes to {digest}"
            )
        return firmware, digest

    def _validate_legacy_manifest(
        self,
        manifest: dict,
        *,
        profile: str,
        commit: str,
        manifest_path: Path,
    ) -> tuple[Path, str]:
        schema = manifest.get("schema")
        target_matches = (
            schema == "ntasi.j414s.mu-profile.v2" and self.target.name == "j414s"
        ) or (
            schema == "ntasi.mu-profile.v3" and manifest.get("target") == self.target.name
        )
        if not target_matches:
            raise ValueError(
                f"Mu manifest schema {schema!r} does not match target "
                f"{self.target.name!r}"
            )
        source = manifest.get("source")
        if not isinstance(source, dict):
            raise ValueError("Mu manifest has no source record")
        if source.get("commit") != commit:
            raise ValueError("Mu manifest source.commit does not match checkout commit")
        if "clean" in source and not isinstance(source["clean"], bool):
            raise ValueError("Mu manifest source.clean is not a boolean")
        if manifest.get("artifact_status") != "READY_FOR_SUPERVISED_HARDWARE_TEST":
            raise ValueError("Mu manifest artifact_status is not ready")
        if manifest.get("hardware_touched") is not False:
            raise ValueError("Mu manifest records hardware_touched")
        profile_record = manifest.get("profile")
        if not isinstance(profile_record, dict) or profile_record.get("name") != profile:
            raise ValueError("Mu manifest profile.name does not match requested profile")
        record = manifest.get("firmware")
        if not isinstance(record, dict):
            raise ValueError("Mu manifest omits its firmware record")
        relative = record.get("path")
        if not isinstance(relative, str) or not relative:
            raise ValueError("Mu manifest firmware.path is not a file path")
        relative_path = Path(relative)
        if relative_path.is_absolute() or ".." in relative_path.parts:
            raise ValueError("Mu manifest firmware.path is not output-root relative")
        output = manifest_path.parent.parent
        resolved_output = output.resolve()
        firmware = output / relative_path
        if firmware.is_symlink():
            raise ValueError(f"Mu manifest firmware must not be a symlink: {firmware}")
        try:
            firmware.resolve(strict=False).relative_to(resolved_output)
        except ValueError as exc:
            raise ValueError(
                f"Mu manifest firmware escapes output directory: {firmware}"
            ) from exc
        if not firmware.is_file():
            raise ValueError(f"Mu manifest firmware is missing: {firmware}")
        size = record.get("size")
        if isinstance(size, bool) or not isinstance(size, int) or size <= 0:
            raise ValueError("Mu manifest firmware.size is not a positive integer")
        if size != firmware.stat().st_size:
            raise ValueError(
                f"Mu manifest firmware.size {size} does not match "
                f"{firmware.stat().st_size}"
            )
        recorded_sha = record.get("sha256")
        if not isinstance(recorded_sha, str) or not SHA256_HEX.fullmatch(recorded_sha):
            raise ValueError("Mu manifest firmware.sha256 is not lowercase 64-hex")
        digest = hashlib.sha256(firmware.read_bytes()).hexdigest()
        if recorded_sha != digest:
            raise ValueError(
                "Mu firmware hash mismatch: manifest records "
                f"{recorded_sha}, file hashes to {digest}"
            )
        return firmware, digest

    def artifact(self, profile: str, *, commit: str | None = None) -> dict:
        self.require_safe_profile(profile)
        spec = profile_spec(profile)
        if commit is None:
            commit = self._commit()
        configuration = spec.configuration(self.target.name)
        output = self.output_root / configuration / commit
        artifacts = output / "artifacts"
        manifest_path = artifacts / "manifest.json"
        if not manifest_path.is_file():
            legacy_output = self.output_root / profile / commit
            legacy_manifest = legacy_output / "artifacts" / "manifest.json"
            if legacy_manifest.is_file():
                output = legacy_output
                artifacts = output / "artifacts"
                manifest_path = legacy_manifest
        fallback_firmware = artifacts / self.target.mu_firmware_name
        if not manifest_path.is_file():
            return {
                "ready": False,
                "profile": profile,
                "configuration": configuration,
                "commit": commit,
                "path": str(artifacts),
                "manifest": str(manifest_path),
                "firmware": str(fallback_firmware),
                "sha256": None,
                "source_clean": False,
                "gpu_acpi_hid": spec.gpu_acpi_hid,
            }
        try:
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
            if not isinstance(manifest, dict):
                raise ValueError("Mu manifest must be a JSON object")
            schema = manifest.get("schema")
            if schema == MANIFEST_SCHEMA:
                firmware, digest = self._validate_v1_manifest(
                    manifest,
                    profile=profile,
                    spec=spec,
                    commit=commit,
                    manifest_path=manifest_path,
                )
            elif schema in {"ntasi.j414s.mu-profile.v2", "ntasi.mu-profile.v3"}:
                firmware, digest = self._validate_legacy_manifest(
                    manifest,
                    profile=profile,
                    commit=commit,
                    manifest_path=manifest_path,
                )
            else:
                raise ValueError(f"unsupported Mu manifest schema {schema!r}")
            source = manifest["source"]
            valid = True
            source_clean = source.get("clean") is True
        except (KeyError, OSError, TypeError, ValueError, json.JSONDecodeError):
            valid = False
            firmware = fallback_firmware
            digest = None
            source_clean = False
        return {
            "ready": valid,
            "profile": profile,
            "configuration": configuration,
            "commit": commit,
            "path": str(artifacts),
            "manifest": str(manifest_path),
            "firmware": str(firmware),
            "sha256": digest,
            "source_clean": source_clean,
            "gpu_acpi_hid": spec.gpu_acpi_hid,
        }

    def _cache_path(self, profile: str, commit: str) -> Path:
        configuration = self.configuration(profile)
        return self.output_root / configuration / commit / ".auroradbg-source.json"

    def _cache_matches(self, profile: str, state: SourceState, artifact: dict) -> bool:
        if not artifact.get("ready"):
            return False
        if state.clean and artifact.get("source_clean"):
            return True
        try:
            cache = json.loads(
                self._cache_path(profile, artifact["commit"]).read_text(encoding="utf-8")
            )
        except (OSError, ValueError, json.JSONDecodeError):
            return False
        return cache.get("fingerprint") == state.fingerprint

    def ensure(
        self,
        profile: str,
        *,
        force=False,
        progress: Callable[[str], None] | None = None,
    ) -> dict:
        profile = self.require_safe_profile(profile)
        state = git_source_state(self.config.mu)
        artifact = self.artifact(profile)
        if not force and self._cache_matches(profile, state, artifact):
            return {
                "reused": True,
                "artifact": artifact,
                "source": {
                    "fingerprint": state.fingerprint,
                    "clean": state.clean,
                    "changes": state.changes,
                },
            }
        built = self.build(profile, progress=progress)
        artifact = self.artifact(profile)
        if not artifact["ready"]:
            raise RuntimeError("native Mu build completed without a valid sealed v1 artifact")
        state = git_source_state(self.config.mu)
        cache_path = self._cache_path(profile, artifact["commit"])
        cache_path.write_text(
            json.dumps({"fingerprint": state.fingerprint, "clean": state.clean}) + "\n",
            encoding="utf-8",
        )
        return {
            "reused": False,
            "artifact": artifact,
            "source": {
                "fingerprint": state.fingerprint,
                "clean": state.clean,
                "changes": state.changes,
            },
            "build": built,
        }

    def doctor(self) -> dict:
        llvm_bin = Path(os.environ.get("AURORADBG_LLVM_BIN", "/opt/homebrew/opt/llvm/bin"))
        configured_python = os.environ.get("AURORADBG_MU_PYTHON")
        native_python = (
            Path(configured_python)
            if configured_python
            else _find_tool("python3.12", Path("/opt/homebrew/bin/python3.12"))
            or _find_tool("python3")
        )
        fixed = {
            "clang": llvm_bin / "clang",
            "llvm-lib": llvm_bin / "llvm-lib",
            "llvm-rc": llvm_bin / "llvm-rc",
        }
        candidates = {
            **fixed,
            "lld-link": _find_tool("lld-link", llvm_bin / "lld-link"),
            **{name: _find_tool(name) for name in ("make", "iasl", "nasm")},
            "python": native_python,
        }
        tool_state = {
            name: {"path": str(path) if path else None, "present": path is not None and path.is_file()}
            for name, path in candidates.items()
        }
        submodules = []
        completed = subprocess.run(
            ["git", "-C", str(self.config.mu), "submodule", "status", "--recursive"],
            check=False, capture_output=True, text=True,
        )
        for line in completed.stdout.splitlines():
            submodules.append({"line": line, "initialized": not line.startswith("-")})
        missing = [name for name, state in tool_state.items() if not state["present"]]
        uninitialized = [item["line"] for item in submodules if not item["initialized"]]
        return {
            "supported_host": platform.system() == "Darwin" and platform.machine() == "arm64",
            "host": {"system": platform.system(), "machine": platform.machine()},
            "tools": tool_state,
            "submodules": submodules,
            "venv": str(self.config.mu / ".venv-native"),
            "ready": not missing and not uninitialized and platform.system() == "Darwin" and platform.machine() == "arm64",
            "missing_tools": missing,
            "uninitialized_submodules": uninitialized,
            "notes": [
                "CLANGPDB requires Homebrew LLVM's clang, llvm-lib, and llvm-rc plus lld-link; Tools/mu-build assembles them into an output-local prefix.",
                "A native build keeps Build/ and Conf/ outside the source identity recorded in the manifest.",
                "abg builds Mu natively on Apple Silicon through Tools/mu-build <device> and validates the sealed aurora.mu-firmware.v1 manifest; v1 has no FV/FFS/ACPI/build-report/gitlink evidence.",
            ],
        }

    def build(
        self,
        profile: str | None = None,
        *,
        ans=True,
        wireless=True,
        xhc2=True,
        progress: Callable[[str], None] | None = None,
    ) -> dict:
        profile = (
            self.require_safe_profile(profile)
            if profile
            else self.resolve_profile(ans=ans, wireless=wireless, xhc2=xhc2)
        )
        spec = profile_spec(profile)
        doctor = self.doctor()
        if not doctor["ready"]:
            raise RuntimeError(
                "native Mu build prerequisites are incomplete: "
                + ", ".join(doctor["missing_tools"] + doctor["uninitialized_submodules"])
            )
        script = self.target.mu_build_script
        if not script.is_file():
            raise RuntimeError(f"Mu build script is missing: {script}")
        env = os.environ.copy()
        env["AURORADBG_MU_OUTPUT_ROOT"] = str(self.output_root)
        command = [str(script), self.target.name]
        for feature in spec.with_features:
            command += ["--with", feature]
        for feature in spec.without_features:
            command += ["--without", feature]
        process = subprocess.Popen(
            command, cwd=self.config.mu, env=env,
            text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, bufsize=1,
        )
        output = []
        assert process.stdout is not None
        for line in process.stdout:
            output.append(line)
            if progress and (message := line.rstrip()):
                progress(message)
        returncode = process.wait()
        combined = "".join(output)
        if returncode:
            raise RuntimeError(combined)
        return {
            "profile": profile,
            "configuration": spec.configuration(self.target.name),
            "output": combined,
            "stderr": "",
        }
