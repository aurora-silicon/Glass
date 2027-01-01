# SPDX-License-Identifier: MIT
from __future__ import annotations

import hashlib
import json
import os
import pty
import re
import signal
import subprocess
import threading
import time
from dataclasses import dataclass, field
from pathlib import Path

from .config import Config
from .errors import BusyError
from .hv_client import HVClient
from .m1n1 import M1N1Manager
from .mu import MuBuilder, profile_spec
from .processes import external_proxy_owners
from .target import TargetSpec


# --- Environment contract ---------------------------------------------------
#
# Every variable `_environment()` writes must be READ by something that
# actually runs: m1n1, Mu, the launcher, or an ABG preload module that executes
# inside run_guest.  A variable that reaches the child environment and is
# consumed by nobody is a knob that validates clean and silently does nothing.
#
# `--usb4-left` shipped exactly that way and was recorded as a landed feature.
# The test written to prevent this class asserted that the variable was SET --
# which correlates with the feature working but does not identify it.  Reaching
# the environment is a boundary crossing; being consumed is the property that
# matters.  `tests/test_boot_environment_contract.py` now asserts the second.
#
# The two tables below are the ONLY permitted escapes, and both are exact in
# both directions: a variable that HAS a consumer must not appear in either, so
# an entry cannot quietly rot into a blanket exemption.  Adding a new knob
# without a consumer fails the suite; silencing that failure requires writing
# the variable into a table literally named INERT, with a reason.
ENVIRONMENT_EXTERNAL_CONSUMERS = {
    "PYTHONPATH": (
        "read by the Python interpreter itself in every child process; the "
        "consumer is CPython, not any file in these trees"
    ),
}

ENVIRONMENT_INERT = {
    "NTASI_ATCPHY_PIPE_POLICY": (
        "KNOWN INERT. The deferred-PIPE policy is hardcoded as "
        "ATCPHY_PIPE_POLICY_DEFER in usb_handoff.py, which is the real owner. "
        "This variable controls nothing; setting it to any other value changes "
        "no behaviour. Kept only so its inertness is recorded rather than "
        "rediscovered."
    ),
}


OUTCOMES = (
    # The debug module prints help that names win_bugcheck() and
    # KiBugCheckData during every healthy boot. Only its explicit stop banner
    # or decoded active record is a bugcheck outcome.
    ("bugcheck", ("=== WIN BUGCHECK ===", "WIN bugcheck active=")),
    ("guest-exception", ("Guest exception",)),
    ("hv-panic", ("HV panic", "Entering panic shell")),
    ("windows", ("AGENT READY",)),
)


def _psci_reset_request(text: str) -> str | None:
    """Return the exact PSCI lifecycle request only with positive evidence."""
    if "PSCI SYSTEM HOLD" not in text:
        return None
    if "requested SYSTEM_OFF" in text or "PSCI request 0x84000008" in text:
        return "SYSTEM_OFF"
    if "requested SYSTEM_RESET" in text or any(
        marker in text for marker in (
            "PSCI request 0x84000009",  # SYSTEM_RESET
            "PSCI request 0x84000012",  # SYSTEM_RESET2
        )
    ):
        return "SYSTEM_RESET"
    return None

MILESTONES = (
    ("m1n1", ("[1/3] Rebooting target",), "m1n1 preparing and chainloading"),
    ("mu", ("[3/3] Launching Mu firmware",), "Mu firmware launched"),
    ("windows", ("Mu ExitBootServices observed",), "Windows booting"),
)

# The launcher has its own exact in-process retry because a newly enumerated
# CDC endpoint can still be settling.  Two observed logical boots then needed
# one more managed reset boundary: launcher attempt 2 failed identically, and
# a fresh manual logical boot immediately succeeded.  Keep that third launch
# inside the original BootRun so waiters, evidence and artifact pins describe
# one bounded operation rather than requiring an operator to create a new one.
_CHAINLOAD_MAX_LAUNCH_ATTEMPTS = 3


@dataclass(slots=True)
class BootRun:
    profile: str
    pid: int
    started_at: float
    log: Path
    state: str = "launching"
    outcome: str | None = None
    returncode: int | None = None
    detail: dict | None = None
    milestones: set[str] = field(default_factory=set)
    root_pid: int | None = None
    attempt: int = 1

    def __post_init__(self) -> None:
        if self.root_pid is None:
            self.root_pid = self.pid


@dataclass(frozen=True, slots=True)
class BootStartSpec:
    """The fully resolved inputs reused by a managed launcher retry."""

    profile: str
    usb3_right: bool | None
    usb3_left: bool
    usb4_left: bool
    gpu_initdata: bool
    m1n1_artifacts: Path
    mu_artifacts: Path
    winpe_image: Path | None
    winpe_image_sha256: str | None
    command: tuple[str, ...] = field(repr=False)
    environment: tuple[tuple[str, str], ...] = field(repr=False)

    def public(self) -> dict:
        return {
            "profile": self.profile,
            "usb3_right": self.usb3_right,
            "usb3_left": self.usb3_left,
            "usb4_left": self.usb4_left,
            "gpu_initdata": self.gpu_initdata,
            "m1n1_artifacts": str(self.m1n1_artifacts),
            "mu_artifacts": str(self.mu_artifacts),
            "winpe_image": (
                str(self.winpe_image) if self.winpe_image is not None else None
            ),
            "winpe_image_sha256": self.winpe_image_sha256,
        }


class BootManager:
    """Keep the launcher's PTY alive and classify every terminal boot outcome."""
    def __init__(
        self, config: Config, m1n1: M1N1Manager, hv: HVClient, *,
        events=None, on_outcome=None, on_chainload_transport_failure=None,
    ):
        self.config, self.m1n1, self.hv = config, m1n1, hv
        self.target = TargetSpec.load(config)
        self.events = events
        self.on_outcome = on_outcome
        self.on_chainload_transport_failure = on_chainload_transport_failure
        self.run: BootRun | None = None
        self._process: subprocess.Popen | None = None
        self._start_spec: BootStartSpec | None = None
        # A caller can retry an RPC after its socket deadline while the first
        # request is still validating a large WinPE image.  Publish that
        # in-flight identity before doing any slow work so the retry is an
        # immediate idempotent status read, never a second validation or a
        # misleading BusyError.
        self._pending_spec: BootStartSpec | None = None
        self._pending_started_at: float | None = None
        self._winpe_digest_cache: dict[
            tuple[str, int, int, int, int, int], str
        ] = {}
        self._lock = threading.Lock()
        self._changed = threading.Condition(self._lock)

    def list_profiles(self) -> dict:
        builder = MuBuilder(self.config)
        try:
            commit = builder._commit()
        except (OSError, RuntimeError, ValueError, subprocess.SubprocessError):
            return {}
        profiles = {}
        for profile in builder.profiles():
            try:
                artifact = builder.artifact(profile, commit=commit)
            except (OSError, RuntimeError, ValueError, subprocess.SubprocessError):
                continue
            if artifact.get("ready") and artifact.get("path"):
                profiles[profile] = artifact["path"]
        return profiles

    def _artifact_paths(
        self,
        profile: str,
        m1n1_artifacts: Path | None,
        mu_artifacts: Path | None,
    ) -> tuple[Path, Path]:
        if m1n1_artifacts is None:
            # Resolve through the builder, never by globbing.
            #
            # MEASURED 2026-08-06: this used `glob("*/artifacts")`, one level
            # deep, but every build since 08-03 writes
            # `<commit>/<contenthash>/artifacts` -- two levels. The one-level
            # glob matched only 3 legacy pre-fingerprint directories, all from
            # 2026-08-02, and picked the newest by mtime; the two-level glob
            # matches 51. So `boot start` silently ran an Aug-2 binary.
            #
            # That single bug produced two unrelated-looking catastrophes:
            # `--gpu-initdata` failing with "Reply error: Bad Command" (that
            # build predates P_GPU_INITDATA_FILL), and a CLOCK_WATCHDOG_TIMEOUT
            # 0x101 (it predates hv_timer_reflect_guest_repost, so the HAL's
            # x1=0x101 REPOST_V fell through and the timer generation was
            # stranded, killing that CPU's clock permanently).
            #
            # `abg m1n1 artifact` was always correct -- the builder and the
            # booter simply disagreed about which artifact existed. Use the one
            # resolver so they cannot diverge again, and fail closed.
            from .m1n1_build import M1N1Builder

            resolved = M1N1Builder(self.config).artifact()
            path = resolved.get("path") if isinstance(resolved, dict) else None
            if not path:
                raise FileNotFoundError("no built m1n1 artifact; run `abg boot prepare`")
            m1n1_artifacts = Path(path)
        if mu_artifacts is None:
            # Resolve through the v1 builder, never by globbing legacy profile
            # directories. Only a manifest that passed schema/device/features/
            # firmware validation is launchable.
            resolved = MuBuilder(self.config).artifact(profile)
            path = resolved.get("path") if isinstance(resolved, dict) else None
            if not resolved.get("ready") or not path:
                raise FileNotFoundError(
                    f"no valid Mu v1 artifact for {profile!r}; run `abg boot prepare`"
                )
            mu_artifacts = Path(path)
        return Path(m1n1_artifacts), Path(mu_artifacts)

    def _pin_left_usb3_artifact(
        self, profile: str, mu_artifacts: Path | None, *,
        usb3_right: bool | None, usb3_left: bool, usb4_left: bool = False,
    ) -> Path | None:
        """Select the sealed first-acceptance FD for the exact left-only run.

        `usb4_left` is accepted because both call sites forward it, and it
        MATTERS rather than being decorative: the sealed FD pinned here is the
        left-port direct-USB3 acceptance artifact, so a USB4-left run must not
        receive it. The two are already mutually exclusive at the launcher
        (see the usb3_left/usb4_left check in `_command`), and the guard below
        keeps this selection consistent with that.
        """
        candidate = self.target.left_usb3_acceptance
        effective_right = (
            not profile.endswith("-no-xhc2")
            if usb3_right is None else usb3_right
        )
        if profile.endswith("-no-xhc2"):
            effective_right = False
        if (
            candidate is not None
            and profile == candidate.profile
            and usb3_left
            and not usb4_left
            and not effective_right
        ):
            return Path(mu_artifacts) if mu_artifacts is not None else candidate.mu_artifacts
        return mu_artifacts

    def _winpe_errors(
        self,
        winpe_image: Path | None,
        winpe_image_sha256: str | None,
    ) -> list[str]:
        """Fail closed on any requested RAM disk that would not actually boot.

        A boot payload must never be silently dropped. Historically the WinPE
        image was passed only through `AURORA_WINPE_IMAGE` in the *client's*
        environment, which the daemon never sees, so `boot validate` reported
        PASS while the launcher appended no RAM disk at all and Mu fell through
        to the internal ESP. Both halves are now explicit argv, and anything
        incomplete or mismatched is a hard error rather than a silent drop.
        """
        if winpe_image is None and winpe_image_sha256 is None:
            return []
        errors = []
        if winpe_image is None or winpe_image_sha256 is None:
            return [
                "WinPE RAM disk requires both --winpe-image and "
                "--winpe-image-sha256; refusing to boot with a partial pin"
            ]
        image = Path(winpe_image)
        if not image.is_file():
            errors.append(f"WinPE RAM disk image is missing: {image}")
        if not re.fullmatch(r"[0-9a-f]{64}", winpe_image_sha256 or ""):
            errors.append(
                "WinPE RAM disk --winpe-image-sha256 must be 64 lowercase hex "
                f"characters, got {winpe_image_sha256!r}"
            )
        if errors:
            return errors
        stat = image.stat()
        cache_key = (
            str(image.resolve()), stat.st_dev, stat.st_ino, stat.st_size,
            stat.st_mtime_ns, stat.st_ctime_ns,
        )
        digest = self._winpe_digest_cache.get(cache_key)
        if digest is None:
            # Stream rather than materializing an 800+ MiB recovery image in
            # the daemon.  The complete stat identity makes repeat starts
            # instant, while the launcher independently re-hashes the image
            # under the exclusive hardware lock before touching the target.
            with image.open("rb") as stream:
                digest = hashlib.file_digest(stream, "sha256").hexdigest()
            self._winpe_digest_cache = {cache_key: digest}
        if digest != winpe_image_sha256:
            errors.append(
                f"WinPE RAM disk SHA-256 mismatch for {image}: expected "
                f"{winpe_image_sha256}, measured {digest}"
            )
            return errors
        # A correct-but-unbootable image is just as wasteful as a missing one.
        # Mu's BootRamdiskHelperDxe only sets BootNext once it finds the exact
        # VirtualDisk/HD(1,GPT) data child, and EDK2's PartitionDxe only
        # publishes that child for a GPT-partitioned disk. A bare FAT volume
        # registers as a RAM disk and then dead-ends in ConnectController with
        # EFI_NOT_FOUND, so the firmware silently boots the internal ESP
        # instead. Require the GPT signature at LBA1 up front.
        with image.open("rb") as stream:
            stream.seek(512)
            gpt_signature = stream.read(8)
        if gpt_signature != b"EFI PART":
            errors.append(
                f"WinPE RAM disk {image} is not GPT-partitioned: LBA1 holds "
                f"{gpt_signature!r}, expected b'EFI PART'. A flat FAT image "
                "cannot publish the VirtualDisk/HD(1,GPT) child Mu requires, "
                "so the target would silently boot the internal ESP instead. "
                "Wrap it with tools/wrap-fat-ramdisk-gpt.py."
            )
        return errors

    def _resolve_start_spec(
        self,
        profile: str,
        *,
        usb3_right: bool | None,
        usb3_left: bool,
        usb4_left: bool,
        gpu_initdata: bool,
        m1n1_artifacts: Path | None,
        mu_artifacts: Path | None,
        winpe_image: Path | None,
        winpe_image_sha256: str | None,
        skip_first_reboot: bool = False,
    ) -> BootStartSpec:
        """Resolve one exact launch identity without performing slow I/O."""
        mu_artifacts = self._pin_left_usb3_artifact(
            profile, mu_artifacts,
            usb3_right=usb3_right, usb3_left=usb3_left, usb4_left=usb4_left,
        )
        m1n1_artifacts, mu_artifacts = self._artifact_paths(
            profile, m1n1_artifacts, mu_artifacts
        )
        command = tuple(self._command(
            profile,
            m1n1_artifacts=m1n1_artifacts,
            mu_artifacts=mu_artifacts,
            winpe_image=winpe_image,
            winpe_image_sha256=winpe_image_sha256,
            skip_first_reboot=skip_first_reboot,
        ))
        environment = tuple(sorted(self._environment(
            profile,
            usb3_right=usb3_right,
            usb3_left=usb3_left,
            usb4_left=usb4_left,
            gpu_initdata=gpu_initdata,
        ).items()))
        return BootStartSpec(
            profile=profile,
            usb3_right=usb3_right,
            usb3_left=usb3_left,
            usb4_left=usb4_left,
            gpu_initdata=gpu_initdata,
            m1n1_artifacts=m1n1_artifacts,
            mu_artifacts=mu_artifacts,
            winpe_image=winpe_image,
            winpe_image_sha256=winpe_image_sha256,
            command=command,
            environment=environment,
        )

    def matching_active_start(
        self,
        profile: str,
        *,
        usb3_right: bool | None = None,
        usb3_left: bool = False,
        usb4_left: bool = False,
        gpu_initdata: bool = False,
        m1n1_artifacts: Path | None = None,
        mu_artifacts: Path | None = None,
        winpe_image: Path | None = None,
        winpe_image_sha256: str | None = None,
        skip_first_reboot: bool = False,
    ) -> dict | None:
        """Return immediately when this exact start is already in flight."""
        spec = self._resolve_start_spec(
            profile,
            usb3_right=usb3_right,
            usb3_left=usb3_left,
            usb4_left=usb4_left,
            gpu_initdata=gpu_initdata,
            m1n1_artifacts=m1n1_artifacts,
            mu_artifacts=mu_artifacts,
            winpe_image=winpe_image,
            winpe_image_sha256=winpe_image_sha256,
            skip_first_reboot=skip_first_reboot,
        )
        with self._lock:
            if self._pending_spec == spec:
                return {**self.status(), "accepted": True, "idempotent": True}
            process_active = (
                self._process is not None and self._process.poll() is None
            )
            recovery_active = (
                self.run is not None and self.run.state == "recovering"
            )
            if (process_active or recovery_active) and self._start_spec == spec:
                return {**self.status(), "accepted": True, "idempotent": True}
        return None

    def _command(
        self,
        profile: str,
        *,
        m1n1_artifacts: Path | None = None,
        mu_artifacts: Path | None = None,
        winpe_image: Path | None = None,
        winpe_image_sha256: str | None = None,
        skip_first_reboot: bool = False,
        validate=False,
    ) -> list[str]:
        m1n1_artifacts, mu_artifacts = self._artifact_paths(
            profile, m1n1_artifacts, mu_artifacts
        )
        command = [
            str(self.target.boot_runner),
            "--no-uart-log",
            "--m1n1-artifacts", str(m1n1_artifacts),
            "--mu-artifacts", str(mu_artifacts),
        ]
        # The launcher already implements `--winpe-image FILE
        # --winpe-image-sha256 HEX`; it verifies the digest itself and appends
        # the prepared FAT RAM disk to the Mu payload. ABG has to actually
        # emit them, otherwise no RAM disk is ever published to Mu's BDS.
        if winpe_image is not None and winpe_image_sha256 is not None:
            command += [
                "--winpe-image", str(winpe_image),
                "--winpe-image-sha256", str(winpe_image_sha256),
            ]
        # The launcher's [1/3] reboot resurrects the disk m1n1 so the chainload
        # starts from a known base. That is redundant when the target is
        # already parked at a fresh proxy prompt -- which is exactly the state
        # `p.reboot()` leaves behind after a clean guest shutdown -- so allow
        # callers to skip it. It stays opt-in: after a guest has run on this
        # m1n1 instance the reboot is the only thing that clears its state.
        if skip_first_reboot:
            command.append("--no-reboot")
        if validate:
            command.append("--validate-only")
        return command

    def _environment(
        self, profile: str | None = None, *, usb3_right: bool | None = None,
        usb3_left: bool = False,
        usb4_left: bool = False,
        gpu_initdata: bool = False,
    ) -> dict:
        env = os.environ.copy()
        source = Path(__file__).resolve().parents[1]
        env["PYTHONPATH"] = str(source) + (os.pathsep + env["PYTHONPATH"] if env.get("PYTHONPATH") else "")
        env["M1N1_DIR"] = str(self.config.m1n1)
        env["MU_DIR"] = str(self.config.mu)
        env["M1N1_PYTHON"] = str(self.config.python)
        env["M1N1_DEVICE"] = self.config.proxy_device
        env["MU_UART_DEVICE"] = self.config.vuart_device
        env["AURORADBG_M1N1_CONTROL_SOCKET"] = str(self.config.control_socket)
        env["AURORADBG_DRIVERS"] = str(self.config.drivers)
        env["AURORADBG_TARGET"] = self.target.name
        env["AURORADBG_USB_LEFT_PORT"] = str(self.target.usb_left_port)
        env["AURORADBG_USB_RIGHT_PORT"] = str(self.target.usb_right_port)
        if self.config.usb4_bootkc is not None:
            env["AURORADBG_USB4_BOOTKC"] = str(self.config.usb4_bootkc)
        env["WINDOWS_DEBUG_MODULE"] = str(Path(__file__).with_name("m1n1_plugin.py"))
        # MEASURED 2026-08-14: reusing the resident makes m1n1 deploys
        # impossible. The launcher's [1/3] reboot resurrects the disk m1n1,
        # so "reuse the resident" boots that stale build no matter what was
        # built, selected, validated, or even chainloaded beforehand -- three
        # consecutive boots ran v1.5.0-311 while a v1.5.0-314 artifact was
        # "Selected". The RAM-refresh USB CDC drop this pin worked around is
        # now handled inside the launcher itself: [2/3] waits for confirmed
        # re-enumeration with bounded protocol acquisition and retries the
        # pinned image once, and chainload transport failures feed
        # on_chainload_transport_failure recovery. Chainload the selected
        # artifact again so what boots is what was validated.
        env["AURORADBG_REUSE_RESIDENT_M1N1"] = "0"
        # A profile's wireless decision comes from the v1 preset table, not
        # from hardcoded legacy names. These presets publish DRT0 and the
        # BCM4388 functions; their required post-hv.init PCIe + SID-1 setup
        # lives in the compact ABG preload and a non-wireless preset must
        # leave those rails untouched.
        spec = profile_spec(profile) if profile is not None else None
        env["AURORADBG_WIRELESS"] = (
            "1" if spec is not None and spec.wireless else "0"
        )
        # AGX preboot initdata handoff: OFF unless this boot RPC asks for it.
        #
        # This is deliberately not derived from the profile the way
        # AURORADBG_WIRELESS is. Every *safe* Mu profile carries the GPU
        # carveout path, but the two *-gpu-noacpi recovery profiles intentionally
        # withhold NTAS0023. A profile-derived gate would therefore be both
        # too broad and wrong for the quarantine path. It is the first boot on
        # which m1n1 writes into the pages AppleAgxGpu feeds to GPU firmware,
        # so it stays an explicit per-run opt-in.
        #
        # Opting in does NOT decide that the blobs are usable. m1n1 stamps each
        # aperture with the generator arm, silicon and firmware ABI that
        # produced it; gpu_handoff.install() publishes the /arm-io/sgx
        # properties only when that stamp is a bit-exact match for what
        # AppleAgxGpu was built for. On a mismatch nothing is published, which
        # leaves Mu's zero-filled placeholder path and the driver's existing
        # non-destructive stop exactly as they are today.
        # The CLI and the daemon are separate processes. Reading os.environ
        # here observes the daemon's launch environment, not the environment
        # of the `abg boot ...` invocation. Keep the boot decision explicit
        # across CLI -> RPC -> service -> launcher instead.
        # The *-gpu-noacpi profiles build the GPU support but withhold the
        # GPU ACPI publication, so the six properties would be read by nobody.
        if gpu_initdata and spec is not None and not spec.gpu_acpi:
            raise ValueError(
                "AURORADBG_GPU_INITDATA=1 needs a Mu profile that publishes "
                f"GPU ACPI; {profile!r} withholds it"
            )
        env["AURORADBG_GPU_INITDATA"] = "1" if gpu_initdata else "0"
        # The ASC mailbox is a hot path.  MMIO tracing is intentionally off for
        # managed boots so AGX runs without a trap-and-log on every message.
        env["AURORADBG_GPU_MMIO_TRACE"] = "0"
        # ABG owns a compact, side-effect-filtered snapshot of the managed
        # kernel readers. No boot path depends on the old driver checkout.
        # This image's running PE is age 1 while the same-GUID public PDB is
        # age 6. Exact matches remain exact; this only permits explicitly
        # labelled public-name corroboration when the ages differ.
        env["WINDOWS_KERNEL_SYMBOL_MODE"] = "public-corroboration"
        xhc2_hidden = spec is not None and not spec.xhc2
        if usb3_right is None:
            usb3_right = not xhc2_hidden
        elif xhc2_hidden:
            # Fail-safe for direct RPC/API callers: a hidden controller must
            # never cause its PHY/PIPE handoff to be armed.
            usb3_right = False
        env["AURORADBG_USB3_RIGHT"] = "1" if usb3_right else "0"
        # Left USB4 tunnel is a DIFFERENT transport from left direct USB3,
        # not a stronger version of it.  They drive different PIPE mux values
        # (0x11 vs 0x08) on the same port and are mutually exclusive; the
        # dual-port end state is USB4 left + direct USB3 right.
        #
        # Plumbed explicitly all the way to the child environment rather than
        # inferred from the profile name, because a knob that is accepted at
        # the CLI but never reaches _command() validates clean and silently
        # does nothing.
        if usb3_left and usb4_left:
            raise ValueError(
                "left port cannot be both direct USB3 and a USB4 tunnel: "
                "they are different PIPE mux values on the same PHY"
            )
        env["AURORADBG_USB3_LEFT"] = "1" if usb3_left else "0"
        env["AURORADBG_USB4_LEFT"] = "1" if usb4_left else "0"
        # The compact preload above is the sole owner of these handoffs.
        env["NTASI_ATCPHY_ARM_GUEST_USB3"] = env["AURORADBG_USB3_RIGHT"]
        env["NTASI_ATCPHY_PIPE_POLICY"] = "defer"
        return env

    def validate(
        self,
        profile: str,
        *,
        m1n1_artifacts: Path | None = None,
        mu_artifacts: Path | None = None,
        winpe_image: Path | None = None,
        winpe_image_sha256: str | None = None,
        usb3_right: bool | None = None,
        usb3_left: bool = False,
        usb4_left: bool = False,
        gpu_initdata: bool = False,
    ) -> dict:
        mu_artifacts = self._pin_left_usb3_artifact(
            profile, mu_artifacts,
            usb3_right=usb3_right, usb3_left=usb3_left, usb4_left=usb4_left,
        )
        m1n1_artifacts, mu_artifacts = self._artifact_paths(
            profile, m1n1_artifacts, mu_artifacts
        )
        env = self._environment(
            profile, usb3_right=usb3_right, usb3_left=usb3_left,
            usb4_left=usb4_left, gpu_initdata=gpu_initdata,
        )
        contract_errors = self._winpe_errors(winpe_image, winpe_image_sha256)
        # _source_contract_errors() is deliberately NOT consulted here.  It
        # greps the m1n1 WORKING TREE for tokens, but the image that boots is
        # pinned by SHA-256 -- so an edit to the tree blocked boots of sealed
        # artifacts that could not contain the edit.  Gating a launch on an
        # object with no causal relationship to what launches is not strict,
        # it is wrong.  The runtime already reports a missing opcode as
        # "Bad Command", which names the real artifact.  The manifest checks
        # below stay: they compare sealed artifact against sealed artifact.
        contract_errors.extend(self._mu_usb3_contract_errors(mu_artifacts, env))
        contract_errors.extend(self._mu_usb4_contract_errors(mu_artifacts, env))
        contract_errors.extend(
            self._left_usb3_acceptance_errors(profile, mu_artifacts, env)
        )
        if contract_errors:
            return {
                "valid": False,
                "status": 2,
                "output": "Boot source contract: FAIL\n" + "\n".join(
                    f"- {error}" for error in contract_errors
                ) + "\n",
            }
        completed = subprocess.run(
            self._command(
                profile,
                m1n1_artifacts=m1n1_artifacts,
                mu_artifacts=mu_artifacts,
                winpe_image=winpe_image,
                winpe_image_sha256=winpe_image_sha256,
                validate=True,
            ), cwd=self.config.drivers,
            env=env, check=False, capture_output=True, text=True,
        )
        return {"valid": completed.returncode == 0, "status": completed.returncode, "output": completed.stdout + completed.stderr}

    def _left_usb3_acceptance_errors(
        self, profile: str, mu_artifacts: Path, env: dict,
    ) -> list[str]:
        """Fail before launcher execution unless the first candidate is exact."""
        candidate = self.target.left_usb3_acceptance
        if (
            candidate is None
            or profile != candidate.profile
            or env.get("AURORADBG_USB3_LEFT") != "1"
            or env.get("AURORADBG_USB3_RIGHT") != "0"
        ):
            return []
        if Path(mu_artifacts).resolve() != candidate.mu_artifacts.resolve():
            return [
                "left USB3 first acceptance is pinned to "
                f"{candidate.mu_artifacts}; refusing {mu_artifacts}"
            ]
        manifest_path = Path(mu_artifacts) / "manifest.json"
        try:
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
            firmware_record = manifest["firmware"]
            if manifest.get("schema") == "aurora.mu-firmware.v1":
                firmware_name = firmware_record["name"]
                if (
                    not isinstance(firmware_name, str)
                    or not firmware_name
                    or Path(firmware_name).name != firmware_name
                    or firmware_name in (".", "..")
                ):
                    raise ValueError("firmware name is not a bare artifact member")
                firmware = Path(mu_artifacts) / firmware_name
                if not firmware.is_file():
                    raise ValueError(f"firmware is missing: {firmware}")
            else:
                relative = Path(firmware_record["path"])
                if relative.is_absolute() or ".." in relative.parts:
                    raise ValueError("firmware path is not output-root relative")
                output_root = manifest_path.parent.parent.resolve()
                firmware = (output_root / relative).resolve()
                firmware.relative_to(output_root)
            digest = hashlib.sha256(firmware.read_bytes()).hexdigest()
            recorded = firmware_record["sha256"]
        except (KeyError, OSError, TypeError, ValueError, json.JSONDecodeError) as exc:
            return [f"left USB3 acceptance candidate cannot be verified: {exc}"]
        if recorded != candidate.firmware_sha256 or digest != candidate.firmware_sha256:
            return [
                "left USB3 acceptance FD SHA-256 mismatch: expected "
                f"{candidate.firmware_sha256}, manifest records {recorded}, "
                f"file hashes to {digest}"
            ]
        return []

    @staticmethod
    def _target_port(env: dict, name: str) -> int:
        value = env.get(name)
        if value is None:
            raise ValueError(f"{name} is required by the selected target profile")
        try:
            port = int(value, 0)
        except (TypeError, ValueError) as error:
            raise ValueError(f"{name} must be an integer") from error
        if port < 0 or port >= 32:
            raise ValueError(f"{name} must be in the range 0..31")
        return port

    @staticmethod
    def deferred_usb3_port_mask(env: dict) -> int:
        """Ports where Mu must complete a DIRECT USB3 PIPE switch.

        Written as one explicit decision per port, per transport.

        The previous form summed `USB3_LEFT | USB3_RIGHT` and, as a pure side
        effect of which variables it happened to read, made "left is USB4" and
        "mask bit 1 is set" mutually impossible. That accident was safe and it
        was load-bearing -- one of the two guards keeping Mu's transport
        ambiguity latent -- which is the worst combination available, because
        nobody depending on it knew they were depending on it.

        A USB4 tunnel contributes NOTHING to this mask. That is a decision, not
        an omission: the mask names the ports where Mu performs its deferred
        *direct* DWC3 switch, and Mu has no USB4 role at all -- m1n1 owns the
        ACIO/NHI tunnel. Bit 1 being clear for a USB4-left run is now something
        this function says, rather than something it computes by not looking.
        """
        left_usb3 = env.get("AURORADBG_USB3_LEFT", "0") == "1"
        left_usb4 = env.get("AURORADBG_USB4_LEFT", "0") == "1"
        right_usb3 = env.get("AURORADBG_USB3_RIGHT", "0") == "1"

        if left_usb3 and left_usb4:
            raise ValueError(
                "left port cannot be both direct USB3 and a USB4 tunnel: "
                "they are different PIPE mux values on the same PHY"
            )

        left_port = BootManager._target_port(env, "AURORADBG_USB_LEFT_PORT")
        right_port = BootManager._target_port(env, "AURORADBG_USB_RIGHT_PORT")
        mask = 0
        if left_usb3:
            mask |= 1 << left_port
        if right_usb3:
            mask |= 1 << right_port
        return mask

    @staticmethod
    def routed_usb4_port_mask(env: dict) -> int:
        """Ports where Mu must complete (or re-apply) a ROUTED USB4 PIPE switch.

        The mirror of `deferred_usb3_port_mask`, and deliberately a separate
        mask over a separate PCD: direct USB3 is mux 0x08 and a routed tunnel is
        0x11, on the same register.

        Only an explicit in-boot commit opts a port in. `AURORADBG_USB4_LEFT`
        alone verifies the cable contract and performs no bring-up, so it must
        NOT arm Mu -- otherwise every verify-only boot would carry a Mu built to
        move a mux nothing had prepared.
        """
        if env.get("AURORADBG_USB4_LEFT_COMMIT", "0") != "1":
            return 0
        if env.get("AURORADBG_USB4_LEFT", "0") != "1":
            raise ValueError(
                "AURORADBG_USB4_LEFT_COMMIT=1 requires AURORADBG_USB4_LEFT=1: "
                "refusing to commit a routed PIPE on a port whose USB4 contract "
                "was never verified"
            )
        return 1 << BootManager._target_port(env, "AURORADBG_USB_LEFT_PORT")

    @staticmethod
    def _mu_usb4_contract_errors(mu_artifacts: Path, env: dict) -> list[str]:
        """Bind an in-boot routed commit to a Mu sealed to preserve it.

        This is not bookkeeping. Before the routed finisher existed, the only Mu
        code that read the PIPE mux was the direct-USB3 finisher, whose contract
        is "anything that is not DUMMY is ambiguous -- park it on DUMMY". A port
        m1n1 had correctly committed to 0x11 would therefore have been silently
        reset to USB2 by the very next boot stage. Committing 0x11 with a Mu
        whose routed mask does not claim the port is worse than not committing:
        it looks like it worked and cannot work.
        """
        expected = BootManager.routed_usb4_port_mask(env)
        if expected == 0:
            return []
        manifest_path = Path(mu_artifacts) / "manifest.json"
        try:
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
            if manifest.get("schema") == "aurora.mu-firmware.v1":
                defines = manifest["defines"]
                if not isinstance(defines, dict):
                    raise ValueError("defines is not a map")
                actual = defines[
                    "BLD_*_NTASI_USB4_ROUTED_PIPE_SWITCH_PORT_MASK"
                ]
                actual = int(actual, 0) if isinstance(actual, str) else int(actual)
                if actual != 0:
                    return [
                        "Mu v1 manifest records a non-zero routed USB4 mask "
                        f"{actual:#x} in {manifest_path}; Platform/Features.py "
                        "always derives "
                        "BLD_*_NTASI_USB4_ROUTED_PIPE_SWITCH_PORT_MASK=0x0"
                    ]
                return [
                    "AURORADBG_USB4_LEFT_COMMIT=1 needs Mu's routed USB4 mask "
                    f"to claim port bit {expected:#x}, but the sealed v1 "
                    f"artifact records 0x0 in {manifest_path}. Mu v1 derives "
                    "the routed USB4 mask as 0x0 and has no feature to enable it"
                ]
            actual = manifest["build"]["pcds"][
                "PcdAppleUsb4RoutedPipeSwitchPortMask"
            ]
            policy = manifest["profile"]["baseline_capabilities"][
                "usb4_routed_pipe_switch_port_mask"
            ]
            actual = int(actual, 0) if isinstance(actual, str) else int(actual)
            policy = int(policy, 0) if isinstance(policy, str) else int(policy)
        except (KeyError, OSError, TypeError, ValueError, json.JSONDecodeError) as exc:
            return [
                "an in-boot routed USB4 PIPE commit requires a sealed Mu "
                "artifact recording profile.baseline_capabilities."
                "usb4_routed_pipe_switch_port_mask and build.pcds."
                f"PcdAppleUsb4RoutedPipeSwitchPortMask in {manifest_path}: {exc}"
            ]
        errors = []
        if actual != policy:
            errors.append(
                "sealed Mu artifact disagrees with itself: "
                f"PcdAppleUsb4RoutedPipeSwitchPortMask={actual:#x} but the "
                f"profile policy records {policy:#x}"
            )
        if actual & expected != expected:
            errors.append(
                f"AURORADBG_USB4_LEFT_COMMIT=1 needs Mu's routed USB4 mask to "
                f"claim port bit {expected:#x}, but the sealed artifact has "
                f"{actual:#x}. m1n1 would commit the mux to 0x11 and Mu would "
                "park it back on DUMMY before Windows ever saw the port. "
                "Rebuild Mu with the `internal-storage-usb4` profile."
            )
        return errors

    @staticmethod
    def _mu_usb3_contract_errors(mu_artifacts: Path, env: dict) -> list[str]:
        """Bind an armed m1n1 PHY set to the exact sealed Mu PIPE mask."""
        expected = BootManager.deferred_usb3_port_mask(env)
        if expected == 0:
            return []
        manifest_path = Path(mu_artifacts) / "manifest.json"
        try:
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
            if manifest.get("schema") == "aurora.mu-firmware.v1":
                defines = manifest["defines"]
                if not isinstance(defines, dict):
                    raise ValueError("defines is not a map")
                raw_actual = defines[
                    "BLD_*_NTASI_USB3_PIPE_SWITCH_PORT_MASK"
                ]
                actual = int(raw_actual, 0) if isinstance(raw_actual, str) else int(raw_actual)
                features = manifest["features_on"]
                if not isinstance(features, list) or not all(
                    isinstance(name, str) for name in features
                ):
                    raise ValueError("features_on is not a list of names")
                xhc2_on = "xhc2" in features
                if "BLD_*_NTASI_ENABLE_XHC2" not in defines:
                    return [
                        "Mu v1 manifest lacks BLD_*_NTASI_ENABLE_XHC2; "
                        "cannot verify its USB3 mask against the sealed features"
                    ]
                xhc2_define = defines["BLD_*_NTASI_ENABLE_XHC2"]
                xhc2_value = (
                    int(xhc2_define, 0)
                    if isinstance(xhc2_define, str)
                    else int(xhc2_define)
                )
                if bool(xhc2_value) != xhc2_on:
                    return [
                        "Mu v1 manifest XHC2 feature/define mismatch: "
                        f"features_on declares xhc2={xhc2_on}, "
                        f"BLD_*_NTASI_ENABLE_XHC2={xhc2_define!r}"
                    ]
                expected_feature_mask = 0x4 if xhc2_on else 0x2
                if actual != expected_feature_mask:
                    return [
                        "Mu v1 USB3 mask disagrees with its sealed features: "
                        f"{'xhc2' if xhc2_on else 'no-xhc2'} requires "
                        f"{expected_feature_mask:#x}, manifest records {actual:#x} "
                        f"in {manifest_path}"
                    ]
                if actual != expected:
                    return [
                        "USB3 handoff/Mu v1 artifact mismatch: m1n1 will arm "
                        f"port mask {expected:#x}, but {manifest_path} seals "
                        "BLD_*_NTASI_USB3_PIPE_SWITCH_PORT_MASK="
                        f"{actual:#x}"
                    ]
                return []
            actual = manifest["build"]["pcds"][
                "PcdAppleUsb3PipeSwitchPortMask"
            ]
            policy = manifest["profile"]["baseline_capabilities"][
                "usb3_deferred_pipe_switch_port_mask"
            ]
            reset_contract = manifest["profile"]["baseline_capabilities"][
                "usb_dwc3_reset_dart_handoff"
            ]
            if isinstance(actual, str):
                actual = int(actual, 0)
            else:
                actual = int(actual)
            if isinstance(policy, str):
                policy = int(policy, 0)
            else:
                policy = int(policy)
        except (KeyError, OSError, TypeError, ValueError, json.JSONDecodeError) as exc:
            return [
                "USB3 handoff requires a sealed Mu artifact recording v1 "
                "features_on/defines (or legacy "
                "profile.baseline_capabilities.usb3_deferred_pipe_switch_port_mask "
                "and usb_dwc3_reset_dart_handoff, plus "
                "build.pcds.PcdAppleUsb3PipeSwitchPortMask) "
                f"in {manifest_path}: {exc}"
            ]
        if reset_contract != "m1n1_reset_clamped_mu_dart_bypass_release_v1":
            return [
                "USB3 handoff requires Mu to verify both USB DARTs before "
                "releasing m1n1's reset+clamp; artifact records "
                f"{reset_contract!r} in {manifest_path}"
            ]
        if policy != expected or actual != expected:
            return [
                "USB3 handoff/Mu artifact mismatch: m1n1 will arm port mask "
                f"{expected:#x}, but {manifest_path} seals policy {policy:#x} "
                f"and build PIPE mask {actual:#x}"
            ]
        return []

    def _source_contract_errors(self, env: dict) -> list[str]:
        requirements = []
        if env.get("AURORADBG_USB3_RIGHT", "0") == "1" or env.get(
            "AURORADBG_USB3_LEFT", "0"
        ) == "1":
            requirements.extend([
                ("P_ATCPHY_READ_LINK_STATE", self.config.m1n1 / "src" / "proxy.h",
                 "the negotiated CD3217 link-state opcode"),
                ("ATCPHY_PIPE_POLICY_DEFER", self.config.m1n1 / "src" / "atcphy.h",
                 "the deferred PIPE-switch policy ABI"),
            ])
        if env.get("AURORADBG_WIRELESS", "0") == "1":
            requirements.extend([
                ("P_PCIE_WIRELESS_INIT", self.config.m1n1 / "src" / "proxy.h",
                 "the wireless PCIe bring-up opcode"),
                ("P_WIRELESS_HANDOFF_INIT", self.config.m1n1 / "src" / "proxy.h",
                 "the wireless SID-1 handoff opcode"),
                ("derive_agreed_reservation",
                 self.config.m1n1 / "proxyclient" / "m1n1" / "wireless_handoff.py",
                 "the m1n1/Mu reservation agreement helper"),
            ])
        if env.get("AURORADBG_GPU_INITDATA", "0") == "1":
            requirements.extend([
                ("P_GPU_INITDATA_FILL", self.config.m1n1 / "src" / "proxy.h",
                 "the AGX preboot initdata opcode"),
                ("GPU_HANDOFF_V1_GENERATOR_ABI",
                 self.config.m1n1 / "src" / "gpu_handoff_abi.h",
                 "the AGX initdata handoff stamp ABI"),
                # The identifying half. Without this the driver's only gate is
                # "not all zero", which every wrong-variant initdata graph also
                # satisfies -- so an m1n1 that can fill these pages but cannot
                # say WHICH graph it filled them with must not be used.
                ("rust_fill_gpu_initdata_stamped",
                 self.config.m1n1 / "rust" / "src" / "gpu" / "initdata.rs",
                 "the generator arm/variant identity out-param"),
                ("verify_reservation",
                 self.config.m1n1 / "proxyclient" / "m1n1" / "gpu_handoff.py",
                 "the host-side initdata identity check"),
            ])
        errors = []
        for token, source, description in requirements:
            if not source.is_file() or token not in source.read_text(encoding="utf-8"):
                errors.append(
                    f"selected ABG boot profile requires {description} "
                    f"({token}) in {source}"
                )
        return errors

    def start(
        self,
        profile: str,
        *,
        usb3_right: bool | None = None,
        usb3_left: bool = False,
        usb4_left: bool = False,
        gpu_initdata: bool = False,
        m1n1_artifacts: Path | None = None,
        mu_artifacts: Path | None = None,
        winpe_image: Path | None = None,
        winpe_image_sha256: str | None = None,
        skip_first_reboot: bool = False,
    ) -> dict:
        spec = self._resolve_start_spec(
            profile,
            usb3_right=usb3_right,
            usb3_left=usb3_left,
            usb4_left=usb4_left,
            gpu_initdata=gpu_initdata,
            m1n1_artifacts=m1n1_artifacts,
            mu_artifacts=mu_artifacts,
            winpe_image=winpe_image,
            winpe_image_sha256=winpe_image_sha256,
            skip_first_reboot=skip_first_reboot,
        )
        with self._lock:
            if self._pending_spec is not None:
                if self._pending_spec == spec:
                    return {
                        **self.status(), "accepted": True, "idempotent": True,
                    }
                raise BusyError(
                    "a different boot request is already being validated"
                )
            if self._process and self._process.poll() is None:
                if self._start_spec == spec:
                    return {
                        **self.status(), "accepted": True, "idempotent": True,
                    }
                raise BusyError(f"boot already active as pid {self._process.pid}")
            if self.run is not None and self.run.state == "recovering":
                if self._start_spec == spec:
                    return {
                        **self.status(), "accepted": True, "idempotent": True,
                    }
                raise BusyError(
                    "boot chainload recovery is already in progress for "
                    f"root pid {self.run.root_pid}"
                )
            owners = external_proxy_owners()
            if owners:
                # A managed paused guest can be shut down explicitly by the
                # operator. Starting a new boot never steals an unmanaged TTY.
                raise BusyError(
                    "an existing run_guest owns the target; use `abg hv reboot` "
                    "or explicit `abg vdm reboot` recovery first"
                )
            self._pending_spec = spec
            self._pending_started_at = time.time()

        try:
            validation = self.validate(
                profile,
                m1n1_artifacts=spec.m1n1_artifacts,
                mu_artifacts=spec.mu_artifacts,
                winpe_image=winpe_image,
                winpe_image_sha256=winpe_image_sha256,
                usb3_right=usb3_right,
                usb3_left=usb3_left,
                usb4_left=usb4_left,
                gpu_initdata=gpu_initdata,
            )
            if not validation["valid"]:
                raise RuntimeError(validation["output"])
            with self._lock:
                if self._pending_spec != spec:
                    raise RuntimeError("boot validation ownership changed")
                owners = external_proxy_owners()
                if owners:
                    raise BusyError(
                        "the target became externally owned during boot "
                        "validation; retry after the owner exits"
                    )
                self._pending_spec = None
                self._pending_started_at = None
                return self._spawn_locked(spec, attempt=1)
        except Exception:
            with self._changed:
                if self._pending_spec == spec:
                    self._pending_spec = None
                    self._pending_started_at = None
                    self._changed.notify_all()
            raise

    def _spawn_locked(self, spec: BootStartSpec, *, attempt: int) -> dict:
        """Spawn one launcher attempt while ``self._lock`` is held."""
        # The boot script reboots the resident proxy and then opens the same
        # endpoint to RAM-chainload m1n1. Merely disconnecting here races the
        # manager's auto-connect loop, so hold ownership suspended for the
        # entire launcher lifetime.
        self.m1n1.suspend()
        logs = self.config.state_dir / "logs"
        logs.mkdir(parents=True, exist_ok=True)
        suffix = "" if attempt == 1 else f"-retry{attempt - 1}"
        log = logs / (
            f"boot-{spec.profile}-{time.strftime('%Y%m%d-%H%M%S')}{suffix}.log"
        )
        master, slave = pty.openpty()
        try:
            process = subprocess.Popen(
                list(spec.command), cwd=self.config.drivers,
                env=dict(spec.environment),
                stdin=slave, stdout=slave, stderr=slave, close_fds=True,
                start_new_session=True,
            )
        except Exception:
            os.close(master)
            os.close(slave)
            self.m1n1.resume()
            raise
        os.close(slave)
        self._process = process
        self._start_spec = spec

        # When a RAM disk is requested it is the ONLY intended boot target.
        # Mu's BDS otherwise falls through to the internal ESP, which today
        # boots a known-broken BCD: ~31 s recovery screen, guest
        # self-SYSTEM_OFF, an HV that cannot pause, a VDM reboot and an
        # orphaned launcher -- minutes of cost that also disguises a RAM disk
        # defect as a BCD problem.
        self._winpe_requested = spec.winpe_image is not None
        self._winpe_abort_sent = False
        if attempt == 1:
            self.run = BootRun(spec.profile, process.pid, time.time(), log)
            event = "boot.started"
        else:
            if self.run is None:
                raise RuntimeError("cannot attach a retry to an absent boot run")
            self.run.pid = process.pid
            self.run.log = log
            self.run.state = "launching"
            self.run.outcome = None
            self.run.returncode = None
            self.run.detail = None
            self.run.milestones.clear()
            self.run.attempt = attempt
            event = "boot.retry.launched"
        if self.events:
            self.events.publish(event, self.status())
        threading.Thread(
            target=self._drain, args=(master, process, log, spec), daemon=True,
        ).start()
        return self.status()

    def retry_chainload_transport(
        self, root_pid: int, spec: BootStartSpec,
    ) -> dict:
        """Relaunch the exact pinned request after managed proxy recovery."""
        with self._lock:
            if self.run is None or self.run.root_pid != root_pid:
                raise RuntimeError("chainload retry no longer owns the active boot")
            if (
                self.run.state != "recovering"
                or self.run.attempt >= _CHAINLOAD_MAX_LAUNCH_ATTEMPTS
            ):
                raise RuntimeError(
                    "chainload retry is not pending or was already consumed"
                )
            if self._start_spec != spec:
                raise RuntimeError("chainload retry start spec changed")
            if self._process is not None and self._process.poll() is None:
                raise BusyError(
                    f"boot launcher {self._process.pid} is still active"
                )
            owners = external_proxy_owners()
            if owners:
                raise BusyError(
                    "proxy remained externally owned during chainload retry: "
                    + ", ".join(str(owner.pid) for owner in owners)
                )
            return self._spawn_locked(spec, attempt=self.run.attempt + 1)

    def fail_chainload_transport_retry(self, root_pid: int, error: str) -> dict:
        """Make a failed managed recovery terminal for the logical boot."""
        with self._changed:
            if self.run is None or self.run.root_pid != root_pid:
                return self.status()
            if self.run.state != "recovering":
                return self.status()
            detail = dict(self.run.detail or {})
            detail["recovery_error"] = error
            self.run.detail = detail
            self.run.outcome = "launcher-exited"
            self.run.state = "finished"
            self._changed.notify_all()
            status = self.status()
        if self.events:
            self.events.publish("boot.finished", status, level="error")
        return status

    def _drain(
        self, master: int, process: subprocess.Popen, log: Path,
        spec: BootStartSpec,
    ):
        buffer = ""
        with log.open("ab", buffering=0) as output:
            try:
                while True:
                    try:
                        data = os.read(master, 65536)
                    except OSError:
                        break
                    if not data:
                        break
                    output.write(data)
                    decoded = data.decode("utf-8", "replace")
                    if self.events:
                        for line in decoded.splitlines():
                            if line:
                                self.events.publish("m1n1.output", {"line": line, "log": str(log)})
                    buffer = (buffer + decoded)[-256_000:]
                    self._classify(buffer)
                    self._abort_lost_ramdisk(decoded, log)
            finally:
                os.close(master)
                returncode = process.wait()
                self.m1n1.resume()
                retry_started = self._begin_chainload_transport_retry(
                    process, returncode, buffer, spec,
                )
                if (
                    not retry_started and self.run
                    and self.run.pid == process.pid
                ):
                    with self._changed:
                        self.run.returncode = returncode
                        if self.run.outcome is None:
                            self.run.outcome = "launcher-exited"
                        self.run.state = "finished"
                        self._changed.notify_all()
                    if self.events:
                        self.events.publish("boot.finished", self.status(), level="error" if returncode else "info")

    _CHAINLOAD_TRANSPORT_FAILURE_MARKERS = (
        "Chainload failed after the confirmed USB cycle",
        "Chainload failed twice after the confirmed USB cycle",
    )

    def _begin_chainload_transport_retry(
        self, process: subprocess.Popen, returncode: int, output: str,
        spec: BootStartSpec,
    ) -> bool:
        """Hold a pre-Mu transport exit open for a bounded managed retry."""
        if returncode == 0 or self.on_chainload_transport_failure is None:
            return False
        if not any(
            marker in output
            for marker in self._CHAINLOAD_TRANSPORT_FAILURE_MARKERS
        ):
            return False

        with self._changed:
            if self.run is None or self.run.pid != process.pid:
                return False
            if (
                "mu" in self.run.milestones
                or self.run.attempt >= _CHAINLOAD_MAX_LAUNCH_ATTEMPTS
            ):
                return False
            if self._start_spec != spec:
                return False
            root_pid = int(self.run.root_pid or self.run.pid)
            detail = {
                "classification": "chainload-transport-failed",
                "failed_pid": process.pid,
                "failed_returncode": returncode,
                "attempt": self.run.attempt,
                "retry_attempt": self.run.attempt + 1,
                "max_attempts": _CHAINLOAD_MAX_LAUNCH_ATTEMPTS,
                "start_spec": spec.public(),
            }
            self.run.returncode = returncode
            self.run.detail = detail
            self.run.state = "recovering"
            # Deliberately leave outcome unset: boot.wait must span recovery
            # and the replacement launcher rather than return this transient.
            self._changed.notify_all()
            status = self.status()

        if self.events:
            self.events.publish("boot.retry.started", status, level="warning")
        threading.Thread(
            target=self._invoke_chainload_transport_failure,
            args=(root_pid, spec, status),
            name="boot-chainload-recovery", daemon=True,
        ).start()
        return True

    def _invoke_chainload_transport_failure(
        self, root_pid: int, spec: BootStartSpec, status: dict,
    ) -> None:
        try:
            self.on_chainload_transport_failure(root_pid, spec, status)
        except Exception as exc:
            error = f"{type(exc).__name__}: {exc}"
            failed = self.fail_chainload_transport_retry(root_pid, error)
            if self.events:
                self.events.publish(
                    "boot.retry.failed",
                    {"error": error, "boot": failed},
                    level="error",
                )

    # Mu emits these once BootRamdiskHelperDxe has given up on the appended
    # image; BDS then silently falls through to the internal ESP.
    WINPE_LOST_MARKERS = (
        "cannot recursively connect RAM disk",
        "exact GPT data-partition child was not produced",
        "multiple matching GPT partition children",
        "appended header signature not found",
        "appended ramdisk rejected",
    )
    # BDS abandoning the RAM disk for the internal ESP.
    #
    # These must be UNAMBIGUOUS. `segoe_slboot.ttf`, `segmono_boot.ttf` and
    # `[Bds] Connect ConIn failed` are NOT: the Windows Boot Manager loads
    # those fonts and logs that ConIn message whichever volume it booted from,
    # including a successful RAM-disk boot. Treating them as fall-through
    # aborted a working WinPE boot. Only an explicit internal-ESP identity
    # counts.
    # `[Bds]Booting Internal Storage` is identity-independent and stays.
    #
    # The internal ESP's own GUID is CORROBORATING ONLY, and deliberately
    # demoted. It goes stale whenever the disk is repartitioned, and a stale
    # literal here does not fail loudly -- it simply stops matching, and "no
    # match" becomes indistinguishable from "no fall-through occurred". A
    # marker that quietly stops enforcing is worse than no marker, because the
    # consequence is the bright recovery screen the user asked us to eliminate.
    # The load-bearing detector is `_expanded_foreign_partition` below, which
    # keys on the RAM disk sentinel we write ourselves.
    WINPE_FALLTHROUGH_MARKERS = (
        "9D456750-72CB-4DFF-A9EE-7EF20951BEF3",  # stale-able; corroborating
        "[Bds]Booting Internal Storage",
    )

    # The GUID we stamp into the appended RAM disk's partition entry
    # (UniquePartitionGUID, partition-entry offset 16). See
    # AuroraSilicon/tools/wrap-fat-ramdisk-gpt.py. We own this value, so it
    # survives any repartition of the internal disk.
    WINPE_RAMDISK_PARTITION_GUID = "4E544153-492D-4742-9414-000000000002"

    # A GPT signature inside an EDK2 `HD(...)` device-path node on a BDS
    # `Expand` line.
    #
    # NOTE the exact rendering of that node is NOT verified against a captured
    # log -- we have no capture of a fall-through Expand line. That is why this
    # is written to fail toward NON-DETECTION: if the format differs the regex
    # simply does not match, the two markers above still apply, and we are no
    # worse off than before. It must never fail the other way, because a false
    # positive aborts a WORKING WinPE boot -- which has already happened once
    # here, when boot fonts were treated as fall-through evidence.
    _BDS_EXPAND_HD = re.compile(
        r"Expand.*HD\([^)]*?"
        r"([0-9A-Fa-f]{8}-(?:[0-9A-Fa-f]{4}-){3}[0-9A-Fa-f]{12})"
    )
    # The RAM disk's own boot file failing to resolve: BDS prints
    # `Expand VirtualDisk(...)/... -> <null string>`. Requires both fragments
    # on one line so an unrelated null expansion cannot trip it.
    WINPE_NULL_EXPANSION_FRAGMENTS = ("VirtualDisk", "<null")

    def _expanded_foreign_partition(self, decoded: str) -> str | None:
        """BDS expanded a GPT partition that is not our RAM disk.

        Identity-independent by construction: it never asks what the internal
        ESP's GUID is, only whether the partition BDS chose is the one we
        stamped. Repartitioning the internal disk changes every GUID on it and
        cannot disarm this, which is exactly what a hardcoded ESP GUID could
        not promise.
        """
        # Our own RAM disk's expansion legitimately names a partition. The
        # device path carries VirtualDisk/RamDisk; never treat it as foreign.
        if any(token in decoded for token in ("VirtualDisk", "RamDisk", "Ramdisk")):
            return None
        match = self._BDS_EXPAND_HD.search(decoded)
        if match is None:
            return None
        guid = match.group(1).upper()
        if guid == self.WINPE_RAMDISK_PARTITION_GUID.upper():
            return None
        return (
            f"BDS expanded GPT partition {guid}, which is not the pinned RAM "
            f"disk ({self.WINPE_RAMDISK_PARTITION_GUID})"
        )

    def observe_console_line(self, line: str) -> None:
        """Watch Mu's firmware console for a lost RAM disk.

        BDS/BootRamdiskHelperDxe progress only ever appears on the vUART
        console stream; the launcher PTY that `_drain` reads never carries it.
        Hooking only `_drain` is why the first version of this guard could
        never fire.
        """
        run = self.run
        if run is None or run.state == "finished":
            return
        self._abort_lost_ramdisk(line, run.log)

    def _abort_lost_ramdisk(self, decoded: str, log: Path):
        """Stop the run the moment a requested RAM disk is known to be lost.

        Letting BDS continue costs a full internal-ESP Windows attempt: a
        ~31 s bright recovery screen, a guest self-SYSTEM_OFF, an HV that
        cannot enter a controllable pause, a VDM reboot, and an orphaned
        launcher. None of that teaches us anything once the RAM disk is gone,
        and it masks a ramdisk defect as a BCD failure.
        """
        if not getattr(self, "_winpe_requested", False):
            return
        if getattr(self, "_winpe_abort_sent", False):
            return
        matched = next(
            (m for m in self.WINPE_LOST_MARKERS if m in decoded),
            None,
        ) or next(
            (m for m in self.WINPE_FALLTHROUGH_MARKERS if m in decoded),
            None,
        )
        if matched is None and all(
            fragment in decoded
            for fragment in self.WINPE_NULL_EXPANSION_FRAGMENTS
        ):
            matched = "VirtualDisk boot file expanded to <null string>"
        if matched is None:
            matched = self._expanded_foreign_partition(decoded)
        if matched is None:
            return
        self._winpe_abort_sent = True
        detail = {
            "marker": matched,
            "log": str(log),
            "reason": (
                "a WinPE RAM disk was pinned for this boot but Mu could not "
                "publish/select it; refusing to let BDS fall through to the "
                "internal ESP"
            ),
        }
        with self._changed:
            if self.run and self.run.outcome is None:
                self.run.outcome = "winpe-ramdisk-lost"
                self.run.detail = detail
                self._changed.notify_all()
        if self.events:
            self.events.publish("boot.winpe.lost", detail, level="error")
        self.reap_launcher()

    def _classify(self, text: str):
        if not self.run:
            return
        for stage, markers, message in MILESTONES:
            if stage in self.run.milestones or not any(marker in text for marker in markers):
                continue
            self.run.milestones.add(stage)
            if self.events:
                self.events.publish("boot.progress", {
                    "stage": stage,
                    "message": message,
                    "pid": self.run.pid,
                    "log": str(self.run.log),
                })

        # A PSCI hold is followed by m1n1's ordinary SMC exception dump. It is
        # a lifecycle boundary, not a guest fault. Wait for explicit request
        # text/ID so a chunk ending at "PSCI SYSTEM HOLD" cannot guess reset,
        # then make this result terminal against the trailing exception text.
        if self.run.outcome == "reset-hold":
            return
        requested = _psci_reset_request(text)
        if requested is not None and self.run.outcome not in (
            "bugcheck", "guest-exception", "hv-panic"
        ):
            with self._changed:
                self.run.outcome = "reset-hold"
                self.run.state = "paused"
                self.run.detail = {"requested": requested}
                self._changed.notify_all()
            if self.events:
                self.events.publish("boot.outcome", self.status(), level="info")
            if self.on_outcome:
                threading.Thread(
                    target=self.on_outcome, args=("reset-hold", self.status()),
                    name="boot-outcome", daemon=True,
                ).start()
            return
        for outcome, markers in OUTCOMES:
            if any(marker in text for marker in markers):
                if self.run.outcome == outcome:
                    return
                with self._changed:
                    self.run.outcome = outcome
                    self.run.state = "paused" if outcome != "windows" else "running"
                    self._changed.notify_all()
                if self.events:
                    level = "info" if outcome in ("windows", "reset-hold") else "error"
                    self.events.publish("boot.outcome", self.status(), level=level)
                if self.on_outcome:
                    threading.Thread(
                        target=self.on_outcome, args=(outcome, self.status()),
                        name="boot-outcome", daemon=True,
                    ).start()
                return
        # Classification receives a rolling terminal buffer repeatedly.  Once
        # an outcome has been established, an unrelated later chunk must not
        # regress the externally visible state back to ``booting``.  This is
        # especially important while m1n1 deliberately holds a bugcheck/reset
        # for evidence collection.
        if self.run.outcome is None:
            self.run.state = "booting"

    def tail(self, lines=80) -> dict:
        if not self.run or not self.run.log.exists():
            return {"lines": [], "log": None}
        content = self.run.log.read_text(encoding="utf-8", errors="replace").splitlines()
        return {"lines": content[-lines:], "log": str(self.run.log)}

    def mark_windows(self, banner: str) -> None:
        with self._changed:
            if not self.run or self.run.state == "finished":
                return
            self.run.outcome = "windows"
            self.run.state = "running"
            self.run.detail = {"banner": banner}
            self._changed.notify_all()

    def mark_hv_bugcheck(self, detail: dict) -> bool:
        """Record an HV-observed Windows halt without serial-agent evidence."""
        with self._changed:
            if not self.run or self.run.state == "finished":
                return False
            if self.run.outcome == "bugcheck" and self.run.detail == detail:
                return False
            self.run.outcome = "bugcheck"
            self.run.state = "paused"
            self.run.detail = dict(detail)
            self._changed.notify_all()
        if self.events:
            self.events.publish("boot.outcome", self.status(), level="error")
        return True

    def wait(self, timeout=600) -> dict:
        deadline = time.monotonic() + timeout
        with self._changed:
            while self.run and self.run.outcome is None and self.run.state != "finished":
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise TimeoutError(f"boot did not reach a terminal state within {timeout}s")
                self._changed.wait(remaining)
            return self.status()

    def wait_for_outcome(self, outcomes, timeout=180) -> dict:
        """Wait for a new lifecycle boundary without polling or fixed sleeps."""
        outcomes = frozenset(outcomes)
        deadline = time.monotonic() + timeout
        with self._changed:
            while self.run and self.run.outcome not in outcomes:
                if self.run.state == "finished":
                    break
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise TimeoutError(
                        f"guest did not reach {', '.join(sorted(outcomes))} "
                        f"within {timeout}s"
                    )
                self._changed.wait(remaining)
            status = self.status()
            if status.get("outcome") not in outcomes:
                raise RuntimeError(
                    f"guest ended as {status.get('outcome') or status.get('state')}, "
                    f"expected one of {', '.join(sorted(outcomes))}"
                )
            return status

    def reap_launcher(self, grace=5.0) -> dict:
        """Terminate a launcher that can no longer make progress.

        Only the VDM-reboot recovery path uses this. That path resets the
        target's UART out from under the running launcher, so the launcher
        and its ``run_guest`` child block forever on a proxy that will never
        answer. Waiting merely strands ``external_owners``, which in turn
        blocks re-adopting the proxy and blocks any pending source reload.

        The launcher is spawned with ``start_new_session=True``, so the whole
        tree is reaped through its process group.
        """
        process = self._process
        if process is None or process.poll() is not None:
            return {"reaped": False, "reason": "launcher already exited"}
        pid = process.pid
        try:
            group = os.getpgid(pid)
        except ProcessLookupError:
            return {"reaped": False, "reason": "launcher already exited"}
        escalated = False
        for signal_number in (signal.SIGTERM, signal.SIGKILL):
            try:
                os.killpg(group, signal_number)
            except ProcessLookupError:
                break
            try:
                process.wait(timeout=grace)
                break
            except subprocess.TimeoutExpired:
                escalated = signal_number is signal.SIGTERM
        result = {
            "reaped": True, "pid": pid, "group": group, "escalated": escalated,
        }
        if self.events:
            self.events.publish("boot.launcher.reaped", result, level="error")
        return result

    def wait_finished(self, timeout=90) -> dict:
        """Wait for the active launcher process to release the target."""
        deadline = time.monotonic() + timeout
        with self._changed:
            while self.run and self.run.state != "finished":
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise TimeoutError(
                        f"boot launcher did not exit within {timeout:g}s"
                    )
                self._changed.wait(remaining)
            return self.status()

    def status(self) -> dict:
        if self._pending_spec is not None:
            return {
                "state": "validating",
                "profile": self._pending_spec.profile,
                "pid": None,
                "root_pid": None,
                "attempt": 1,
                "started_at": self._pending_started_at,
                "log": None,
                "outcome": None,
                "returncode": None,
                "detail": {
                    "start_spec": self._pending_spec.public(),
                    "phase": "artifact-validation",
                },
            }
        if not self.run:
            return {"state": "idle", "profiles": self.list_profiles()}
        return {
            "state": self.run.state, "profile": self.run.profile, "pid": self.run.pid,
            "root_pid": self.run.root_pid, "attempt": self.run.attempt,
            "started_at": self.run.started_at, "log": str(self.run.log),
            "outcome": self.run.outcome, "returncode": self.run.returncode,
            "detail": self.run.detail,
        }
