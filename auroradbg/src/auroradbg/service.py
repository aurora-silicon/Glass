# SPDX-License-Identifier: MIT
from __future__ import annotations

import json
import os
import re
import socket
import subprocess
import threading
import time
from pathlib import Path

from .boot import BootManager, BootStartSpec
from .config import Config
from .errors import BusyError, DaemonReloadRequired, ReloadRefused
from .events import EventJournal
from .hv_client import HVClient
from .m1n1 import M1N1Manager
from .m1n1_build import M1N1Builder
from .mu import MuBuilder
from .reload_guard import ReloadGuard
from .serial_agent import SerialAgentManager
from .source_revision import package_source_revision
from .ssh_transport import SshTransport
from .vdm import VdmClient
from .windows import WindowsFacade
from .windbg import WindbgManager
from .values import decode_typed


_BUGCHECK_NAMES = {
    0x2C: "PORT_DRIVER_INTERNAL",
    0x3B: "SYSTEM_SERVICE_EXCEPTION",
    0x7B: "INACCESSIBLE_BOOT_DEVICE",
    0xED: "UNMOUNTABLE_BOOT_VOLUME",
    0x101: "CLOCK_WATCHDOG_TIMEOUT",
    0x144: "BUGCODE_USB3_DRIVER",
    0x1DB: "IPI_WATCHDOG_TIMEOUT",
}

# A failed chainload can leave the resident proxy in a two-reset transition:
# the first normal VDM reboot restores the USB nodes, while only the next one
# restores a proxy that answers the bootstrap protocol.  Keep this recovery
# deliberately small and bounded.  The old single 120-second wait made that
# state terminal even though an immediate manual boot recovered it in seconds.
_BOOT_VDM_MAX_ATTEMPTS = 2
_BOOT_VDM_RECONNECT_TIMEOUT = 15
_BOOT_RECOVERY_POLL_SLICE = 5
_PAUSED_RECOVERY_TIMEOUT = 15


def _classify_hv_bugcheck_sample(report: dict) -> dict | None:
    """Recognize a Windows bugcheck halt from hypervisor CPU state alone.

    Windows can remain executable from the hypervisor's point of view while
    its CPUs are parked in the bugcheck rendezvous.  The usual final state has
    one CPU in xHalHaltSystem and the others in KiCheckStall.  A recursive
    SYSTEM_SERVICE_EXCEPTION can instead stop before xHalHaltSystem: one CPU
    remains in the kernel exception dispatcher, another retains
    KiSystemServiceException, and every remaining sampled CPU is frozen in
    KiCheckStall.  In either state the serial agent is stale rather than live,
    so neither its connection bit nor a guest command is admissible evidence.

    The xHalHaltSystem form requires a non-zero x21.  That keeps an ordinary
    shutdown halt from being called a bugcheck.  The pre-halt 0x3B form is
    inferred only from the complete multi-CPU signature described above.  The
    result is deliberately labelled as halt-context evidence rather than a
    KiBugCheckData read.
    """
    if not isinstance(report, dict):
        return None
    cpus = report.get("cpus")
    if not isinstance(cpus, list):
        return None

    sampled = []
    halted = []
    frozen = []
    freeze_token_cpus = []
    system_service = []
    exception_dispatch = []
    ipi_unlock_stalls = []
    for cpu in cpus:
        if not isinstance(cpu, dict):
            continue
        symbols = [str(cpu.get("pc_symbol") or "")]
        symbols.extend(
            str(frame.get("symbol") or "")
            for frame in cpu.get("backtrace", [])
            if isinstance(frame, dict)
        )
        lowered = " ".join(symbols).lower()
        try:
            cpu_id = int(cpu.get("cpu", -1))
        except (TypeError, ValueError):
            cpu_id = -1
        sampled.append((cpu, cpu_id, symbols, lowered))
        if "xhalhaltsystem" in lowered:
            halted.append(cpu)
        if "kicheckstall" in lowered:
            frozen.append(cpu_id)
            registers = cpu.get("registers") or {}
            try:
                if int(registers.get("x21", 0)) == 1:
                    freeze_token_cpus.append(cpu_id)
            except (TypeError, ValueError):
                pass
        if "kisystemserviceexception" in lowered:
            system_service.append((cpu, cpu_id, symbols))
        if "ppmunlockprocessors" in lowered:
            ipi_unlock_stalls.append((cpu, cpu_id, symbols))
        if (
            "kikernelexceptionhandler" in lowered
            and any(marker in lowered for marker in (
                "rtldispatchexception",
                "rtlraisestatus",
                "rtlunwindex",
                "__c_specific_handler",
            ))
        ):
            exception_dispatch.append((cpu, cpu_id, symbols))

    if not halted:
        # A 0x3B raised recursively while unwinding a system service can park
        # the machine before the final xHalHaltSystem frame is reached.  Do not
        # infer this from a single exception stack: require three independent
        # pieces of the observed multi-CPU rendezvous, and require every
        # sampled CPU to be accounted for by one of them.  That keeps a normal
        # syscall exception or an arbitrary debugger pause from matching.
        system_service_ids = {
            cpu_id for _cpu, cpu_id, _symbols in system_service
        }
        dispatch_ids_set = {
            cpu_id for _cpu, cpu_id, _symbols in exception_dispatch
        }
        exception_ids = system_service_ids | dispatch_ids_set
        frozen_ids = set(frozen)
        freeze_token_ids = set(freeze_token_cpus)
        sampled_ids = {cpu_id for _cpu, cpu_id, _symbols, _lowered in sampled}
        valid_cpu_ids = (
            len(sampled_ids) == len(sampled)
            and all(cpu_id >= 0 for cpu_id in sampled_ids)
        )
        fully_parked = (
            len(sampled_ids) >= 3
            and sampled_ids == exception_ids | frozen_ids
            and system_service_ids.isdisjoint(dispatch_ids_set)
            and exception_ids.isdisjoint(frozen_ids)
            and frozen_ids == freeze_token_ids
        )
        if not (
            system_service and exception_dispatch and frozen
            and valid_cpu_ids and fully_parked
        ):
            return None

        primary, primary_id, stack = exception_dispatch[0]
        service_ids = sorted({cpu_id for _cpu, cpu_id, _stack in system_service})
        dispatch_ids = sorted({
            cpu_id for _cpu, cpu_id, _stack in exception_dispatch
        })
        return {
            "classification": "windows-bugcheck-halt",
            "signature": "system-service-exception-multicpu-halt",
            "code": 0x3B,
            "code_hex": "0x3b",
            "name": _BUGCHECK_NAMES[0x3B],
            "primary_cpu": primary_id,
            "primary_pc": int(primary.get("pc", 0)),
            "primary_symbol": primary.get("pc_symbol"),
            "frozen_cpus": sorted(frozen_ids),
            "freeze_token_register": "x21=1",
            "system_service_cpus": service_ids,
            "exception_dispatch_cpus": dispatch_ids,
            "active_cpu_count": len(sampled),
            "stack": stack,
            "register": None,
            "confidence": "corroborated",
            "provenance": (
                "hypervisor CPU sample: KiKernelExceptionHandler with RTL "
                "dispatch/unwind recursion, KiSystemServiceException on a "
                "sampled CPU, and every remaining CPU in KiCheckStall with "
                "the x21=1 freeze token; "
                "not a serial-agent result and not a KiBugCheckData read"
            ),
        }

    primary = next((cpu for cpu in halted if cpu.get("cpu") == 0), halted[0])
    registers = primary.get("registers") or {}
    try:
        code = int(registers.get("x21", 0))
    except (TypeError, ValueError):
        return None
    if code == 0:
        return None

    stack = [str(primary.get("pc_symbol") or "")]
    stack.extend(
        str(frame.get("symbol") or "")
        for frame in primary.get("backtrace", [])
        if isinstance(frame, dict)
    )

    # IPI_WATCHDOG_TIMEOUT can be obscured after Windows enters crash-dump
    # I/O.  The j414s dump stack then raises a secondary 0x2C from AppleNvme,
    # leaving x21 with PORT_DRIVER_INTERNAL rather than the stop code still
    # displayed by the framebuffer.  Recover the original 0x1DB only for the
    # complete captured signature: a CPU stranded in PpmUnlockProcessors, a
    # 0x2C xHalHaltSystem CPU recursively below the AppleNvme/StorPort dump
    # path, and every remaining CPU frozen with KiCheckStall's x21=1 token.
    lowered_stack = " ".join(stack).lower()
    dump_markers = (
        "dump_storport.sys",
        "dump_applenvme.sys",
        "crashdmp.sys",
        "iowritecrashdump",
        "ioretryasminidump",
    )
    sampled_ids = {
        cpu_id for _cpu, cpu_id, _symbols, _lowered in sampled
    }
    halted_ids = {
        int(cpu.get("cpu", -1)) for cpu in halted
        if isinstance(cpu.get("cpu", -1), int)
    }
    ipi_stall_ids = {
        cpu_id for _cpu, cpu_id, _symbols in ipi_unlock_stalls
    }
    frozen_ids = set(frozen)
    freeze_token_ids = set(freeze_token_cpus)
    fully_parked_ipi_watchdog = (
        len(sampled_ids) == len(sampled)
        and len(sampled_ids) >= 3
        and all(cpu_id >= 0 for cpu_id in sampled_ids)
        and sampled_ids == halted_ids | ipi_stall_ids | frozen_ids
        and halted_ids.isdisjoint(ipi_stall_ids | frozen_ids)
        and ipi_stall_ids.isdisjoint(frozen_ids)
        and frozen_ids == freeze_token_ids
    )
    if (
        code == 0x2C
        and ipi_unlock_stalls
        and frozen
        and fully_parked_ipi_watchdog
        and all(marker in lowered_stack for marker in dump_markers)
    ):
        stuck_cpu, stuck_id, stuck_stack = ipi_unlock_stalls[0]
        return {
            "classification": "windows-bugcheck-halt",
            "signature": "ipi-watchdog-nested-dump-failure",
            "code": 0x1DB,
            "code_hex": "0x1db",
            "name": _BUGCHECK_NAMES[0x1DB],
            "primary_cpu": stuck_id,
            "primary_pc": int(stuck_cpu.get("pc", 0)),
            "primary_symbol": stuck_cpu.get("pc_symbol"),
            "frozen_cpus": sorted(frozen_ids),
            "freeze_token_register": "x21=1",
            "ipi_unlock_stall_cpus": sorted(ipi_stall_ids),
            "active_cpu_count": len(sampled),
            "stack": stuck_stack,
            "register": None,
            "secondary_bugcheck": {
                "code": 0x2C,
                "code_hex": "0x2c",
                "name": _BUGCHECK_NAMES[0x2C],
                "register": "x21",
                "cpu": int(primary.get("cpu", -1)),
                "pc": int(primary.get("pc", 0)),
                "symbol": primary.get("pc_symbol"),
                "stack": stack,
            },
            "confidence": "corroborated",
            "provenance": (
                "hypervisor CPU sample: PpmUnlockProcessors stall plus all "
                "peer CPUs parked in KiCheckStall with x21=1, while the dump "
                "CPU recursively bugchecked 0x2C in the StorPort/AppleNvme "
                "crash-dump path; inferred original stop code, not a serial-"
                "agent result and not a KiBugCheckData read"
            ),
        }

    return {
        "classification": "windows-bugcheck-halt",
        "code": code,
        "code_hex": f"0x{code:x}",
        "name": _BUGCHECK_NAMES.get(code),
        "primary_cpu": int(primary.get("cpu", -1)),
        "primary_pc": int(primary.get("pc", 0)),
        "primary_symbol": primary.get("pc_symbol"),
        "frozen_cpus": frozen,
        "active_cpu_count": len(cpus),
        "stack": stack,
        "register": "x21",
        "confidence": "corroborated",
        "provenance": (
            "hypervisor CPU sample: non-zero x21 in xHalHaltSystem; "
            "not a serial-agent result and not a KiBugCheckData read"
        ),
    }


def _last_register_value(log_lines: list[str], register: int) -> int | None:
    """Read one register from m1n1's final grouped context dump."""
    for line in reversed(log_lines):
        match = re.search(r"x(\d+)-x(\d+)\s*=\s*(.*)$", line, re.IGNORECASE)
        if not match:
            continue
        first, last = int(match.group(1)), int(match.group(2))
        if not first <= register <= last:
            continue
        values = re.findall(r"\b[0-9a-fA-F]{16}\b", match.group(3))
        index = register - first
        if index < len(values):
            return int(values[index], 16)
    return None


def _last_hex_field(log_lines: list[str], pattern: str) -> int | None:
    expression = re.compile(pattern, re.IGNORECASE)
    for line in reversed(log_lines):
        match = expression.search(line)
        if match:
            return int(match.group(1), 16)
    return None


class AuroraService:
    def __init__(self, config: Config):
        self.config = config
        self.started_at = time.time()
        self.source_revision = package_source_revision()
        self.shutdown_requested = False
        self.reload_guard = ReloadGuard()
        self.events = EventJournal(config.state_dir)
        self.m1n1 = M1N1Manager(config, events=self.events)
        self.m1n1_builder = M1N1Builder(config)
        self.hv = HVClient(config.control_socket)
        self.boot = BootManager(
            config, self.m1n1, self.hv, events=self.events,
            on_outcome=self._boot_outcome,
            on_chainload_transport_failure=(
                self._recover_chainload_transport_failure
            ),
        )
        self.serial = SerialAgentManager(
            config, events=self.events, on_ready=self._windows_ready
        )
        # Mu's firmware console is the only stream carrying BDS progress, so
        # the lost-RAM-disk guard must observe it rather than the launcher PTY.
        self.serial.console_observer = self.boot.observe_console_line
        self.ssh = SshTransport(
            config.ssh_host,
            connect_timeout=config.ssh_connect_timeout,
            enabled=config.ssh_enabled,
        )
        self.windows = WindowsFacade(self.hv, self.serial, self.ssh)
        self.windbg = WindbgManager(config, self.serial, events=self.events)
        self.vdm = VdmClient(config.vdm_socket)
        self.mu = MuBuilder(config)
        self._shutdown_requested_at: float | None = None
        self._shutdown_recovery_event = threading.Event()
        self._shutdown_recovery_lock = threading.Lock()
        self._shutdown_recovery_result: dict | None = None
        self._fault_lock = threading.Lock()
        self._fault_runs: set[int] = set()
        self._hv_call_lock = threading.Lock()
        self._hv_monitor_stop = threading.Event()
        self._hv_monitor_thread: threading.Thread | None = None
        self._ssh_ready_thread: threading.Thread | None = None
        self._hv_monitor_lock = threading.Lock()
        self._hv_monitor_fingerprint: tuple | None = None
        self._hv_monitor_liveness_failures = 0
        self._hv_monitor_last_cpu_sample = 0.0
        self._hv_monitor_endpoint = self._resolve_ssh_probe_endpoint()
        self._hv_monitor_status = {
            "state": "starting", "last_check": None, "last_error": None,
            "last_detection": None, "passive_failures": 0,
            "endpoint": self._hv_monitor_endpoint,
        }

    def start(self):
        self.config.state_dir.mkdir(parents=True, exist_ok=True)
        self.events.publish("service.started", {"pid": os.getpid()})
        self.m1n1.start()
        self.serial.start()
        self._hv_monitor_thread = threading.Thread(
            target=self._monitor_hv_bugchecks,
            name="auroradbg-hv-bugcheck-monitor",
            daemon=True,
        )
        self._hv_monitor_thread.start()
        self._ssh_ready_thread = threading.Thread(
            target=self._monitor_guest_ssh_ready,
            name="auroradbg-ssh-ready-monitor",
            daemon=True,
        )
        self._ssh_ready_thread.start()

    def stop(self):
        self.events.publish("service.stopping", {"pid": os.getpid()})
        if getattr(self, "windbg", None) is not None:
            self.windbg.stop()
        self._hv_monitor_stop.set()
        for monitor in (self._hv_monitor_thread, self._ssh_ready_thread):
            if monitor is not None and monitor is not threading.current_thread():
                monitor.join(timeout=2)
        self.m1n1.stop()
        self.serial.stop()

    def methods(self) -> list[str]:
        return sorted([
            "system.status", "system.methods", "system.shutdown", "system.events", "system.logs",
            "m1n1.status", "m1n1.connect", "m1n1.disconnect", "m1n1.methods", "m1n1.call", "m1n1.eval",
            "m1n1.doctor", "m1n1.artifact", "m1n1.build", "m1n1.chainload",
            "usb4.preflight", "usb4.status", "usb4.abort", "usb4.ladder",
            "hv.status", "hv.methods", "hv.call", "hv.eval", "hv.pause", "hv.continue", "hv.exit", "hv.reboot",
            "windows.status", "windows.ping", "windows.agent", "windows.agent.update", "windows.bluetooth", "windows.ps", "windows.run", "windows.shutdown", "windows.push", "windows.pull",
            "windows.recovery.ping", "windows.recovery.info", "windows.recovery.run", "windows.recovery.ps",
            "windows.diagnostics", "windows.debug", "windows.kd.start", "windows.kd.stop", "windows.kd.status", "windows.kd.decode",
            "windbg.start", "windbg.stop", "windbg.status", "windbg.exec", "windbg.break", "windbg.continue", "windbg.events",
            "vdm.status", "vdm.request",
            "mu.profiles", "mu.doctor", "mu.build",
            "boot.profiles", "boot.validate", "boot.prepare", "boot.start", "boot.run", "boot.status", "boot.tail", "boot.wait",
        ])

    def status(self) -> dict:
        current_revision = package_source_revision()
        try:
            hv = self.hv.status()
        except Exception as exc:
            hv = {"state": "unmanaged", "detail": str(exc)}
        serial = self.serial.status()
        boot = self.boot.status()
        if (
            boot.get("state") != "finished"
            and boot.get("outcome") in (None, "windows")
            and serial.get("agent_ready_at")
            and serial["agent_ready_at"] >= boot.get("started_at", float("inf"))
        ):
            boot = dict(boot, state="running", outcome="windows")
        windbg = (
            self.windbg.status()
            if getattr(self, "windbg", None) is not None
            else {"state": "unmanaged"}
        )
        return {
            "service": {
                "pid": os.getpid(),
                "uptime": time.time() - self.started_at,
                "socket": str(self.config.socket),
                "loaded_source": self.source_revision,
                "current_source": current_revision,
                "reload_pending": current_revision != self.source_revision,
                # `reload_pending` alone cannot tell an operator whether the
                # daemon is stale because nothing has asked it to reload yet,
                # or stale because the candidate source does not import and the
                # reload was refused.  This names the second case, and only
                # while the refusal still describes the source now on disk.
                "reload_refused": self.reload_guard.refusal(current_revision),
            },
            "events": self.events.status(),
            "m1n1": self.m1n1.status(),
            "hypervisor": dict(hv, bugcheck_monitor=self._hv_monitor_snapshot()),
            "windows_serial": serial,
            "boot": boot, "windbg": windbg,
            "vdm": self.vdm.status(), "config": self.config.public(),
        }

    def _require_current_source(self, method: str) -> None:
        current = package_source_revision()
        if current == self.source_revision:
            return
        # Promote only source that actually imports.  Reloading is not a build
        # step: it retires the only process holding the target's proxy/vUART
        # pair, so a candidate that dies on import does not fail a build, it
        # removes hardware control and strands a paused guest.  This runs
        # before the guest is even consulted -- no reload is possible with
        # broken source, so tearing a guest down to make room for one is pure
        # loss.
        failure = self.reload_guard.verify(current)
        if failure is not None:
            self.events.publish(
                "service.reload.refused",
                {
                    "method": method,
                    "loaded_source": self.source_revision,
                    "current_source": current,
                    "module": failure.module,
                    "file": failure.file,
                    "line": failure.line,
                    "reason": failure.reason,
                },
            )
            raise ReloadRefused(
                f"auroradbg source changed but the candidate does not import: "
                f"importing {failure.module} failed at {failure.file}:"
                f"{failure.line} -- {failure.reason}. The running daemon kept "
                f"its loaded revision, so the target and any paused guest are "
                f"still owned; {method} is refused until the source imports. "
                f"`abg status` reports service.reload_refused."
            )
        boot = self.boot.status()
        if boot.get("state") not in ("idle", "finished"):
            clean_system_off = (
                method in ("boot.start", "boot.run")
                and boot.get("state") == "paused"
                and boot.get("outcome") == "reset-hold"
                and boot.get("detail", {}).get("requested") == "SYSTEM_OFF"
            )
            if not clean_system_off:
                if method in ("boot.start", "boot.run"):
                    raise BusyError(
                        "auroradbg source changed while a managed guest is live; "
                        f"refusing to reload for {method} (state={boot.get('state')}, "
                        f"pid={boot.get('pid')}). Finish the clean shutdown/recovery "
                        "boundary first"
                    )
                # Editing this tool must not break somebody's running boot.
                #
                # Non-boot RPCs (`boot.prepare`, `mu.build`, `m1n1.build`,
                # `windbg.start`) do not launch a guest, so defer the reload to
                # the next idle boundary and serve the call on the loaded
                # revision. `abg status` keeps reporting service.reload_pending,
                # and the reload still happens once retiring the daemon will not
                # drop proxy/vUART ownership out from under a live guest.
                self.events.publish(
                    "service.reload.deferred",
                    {
                        "method": method,
                        "loaded_source": self.source_revision,
                        "current_source": current,
                        "boot_state": boot.get("state"),
                    },
                    level="info",
                )
                return
            # SYSTEM_OFF is already the requested lifecycle boundary. Finish
            # the normal HV-to-resident-m1n1 recovery under the loaded daemon,
            # then retire it before the requested boot is retried. No stale
            # source is allowed to prepare or launch the next guest.
            self.events.publish("service.reload.clean-boundary", {"boot": boot})
            self._recover_paused_guest_for_boot()
        self.events.publish(
            "service.reload.requested",
            {
                "method": method,
                "loaded_source": self.source_revision,
                "current_source": current,
            },
        )
        # The RPC handler returns an explicit retry signal. The daemon then
        # drains both USB owners before unlinking its socket; Client reconnects
        # only after that ownership boundary has completed.
        self.shutdown_requested = True
        raise DaemonReloadRequired(
            "idle auroradbg daemon is reloading updated source; retry automatically"
        )

    def dispatch(self, method: str, params: dict):
        params = decode_typed(params)
        if method == "boot.start":
            # A retry after a client-side socket timeout must be a cheap,
            # read-only lookup even when source changed while the launcher was
            # running.  Doing this before the reload gate also prevents an
            # identical retry from trying to retire the daemon that owns the
            # active boot.
            requested_m1n1, requested_mu = self._requested_boot_artifacts(params)
            winpe_image, winpe_image_sha256 = self._requested_winpe_image(params)
            active = self.boot.matching_active_start(
                self._safe_profile(params),
                m1n1_artifacts=requested_m1n1,
                mu_artifacts=requested_mu,
                winpe_image=winpe_image,
                winpe_image_sha256=winpe_image_sha256,
                usb3_right=params.get("usb3_right"),
                usb3_left=params.get("usb3_left", False),
                usb4_left=params.get("usb4_left", False),
                gpu_initdata=params.get("gpu_initdata", False),
            )
            if active is not None:
                return active
        # boot.validate is deliberately absent: it only reads artifacts and
        # reports, so making it trigger a daemon reload cost hardware ownership
        # for a query that changes nothing.
        if method in {
            "boot.prepare", "boot.start", "boot.run",
            "mu.build", "m1n1.build", "windbg.start",
        }:
            self._require_current_source(method)
        if method == "system.status": return self.status()
        if method == "system.methods": return self.methods()
        if method == "system.events":
            return self.events.query(
                after=int(params.get("after", 0)),
                limit=int(params.get("limit", 1000)),
                wait=float(params.get("wait", 0)),
                kinds=params.get("kinds"),
            )
        if method == "system.logs":
            return self.events.tail(
                limit=int(params.get("lines", 100)), kinds=params.get("kinds")
            )
        if method == "system.shutdown":
            boot = self.boot.status()
            if boot.get("state") not in ("idle", "finished"):
                raise BusyError(
                    "refusing to stop auroradbg while its managed run_guest is live "
                    f"(state={boot.get('state')}, pid={boot.get('pid')}); "
                    "shut Windows down cleanly and wait for m1n1 recovery first"
                )
            self.shutdown_requested = True
            return {"stopping": True}
        if method == "m1n1.status": return self.m1n1.status()
        if method == "m1n1.connect": return self.m1n1.connect()
        if method == "m1n1.disconnect": self.m1n1.disconnect(); return self.m1n1.status()
        if method == "m1n1.methods": return self.m1n1.methods()
        if method == "m1n1.call": return self.m1n1.call(params["scope"], params["method"], params.get("args", []), params.get("kwargs", {}))
        if method == "m1n1.eval": return self.m1n1.evaluate(params["code"])
        if method == "m1n1.doctor": return self.m1n1_builder.doctor()
        if method == "m1n1.artifact": return self.m1n1_builder.artifact()
        if method == "m1n1.build":
            if params.get("validate_only", False):
                return self.m1n1_builder.build(
                    jobs=params.get("jobs"),
                    initialize=params.get("initialize", True),
                    validate_only=True,
                )
            return self.m1n1_builder.ensure(
                jobs=params.get("jobs"),
                initialize=params.get("initialize", True),
                force=params.get("force_build", False),
            )
        if method == "m1n1.chainload": return self._chainload_latest(wait=False)
        if method.startswith("usb4."):
            return self._usb4(method, params)
        if method == "hv.status": return self.hv.status()
        if method == "hv.methods": return self._transient_hv_call(self.hv.methods)
        if method == "hv.call":
            return self._transient_hv_call(
                self.hv.call,
                params["scope"], params["method"], params.get("args", []),
                params.get("kwargs", {}), timeout=params.get("timeout", 120),
            )
        if method == "hv.eval":
            return self._transient_hv_call(
                self.hv.evaluate, params["code"], timeout=params.get("timeout", 120)
            )
        if method == "hv.pause": return self.hv.pause_guest()
        if method == "hv.continue": return self.hv.continue_guest()
        if method == "hv.exit": return self.hv.exit_guest()
        if method == "hv.reboot": return self.hv.reboot()
        if method == "windows.status": return self.serial.status()
        if method == "windows.ping":
            return {"output": self.serial.call(
                "PING", wait=5, idle=3, attempts=1
            )}
        if method == "windows.agent":
            return {"output": self.serial.call(
                "INFO", wait=5, idle=3, attempts=1
            )}
        if method == "windows.agent.update":
            local = (
                Path(params["local"])
                if params.get("local")
                else self.config.drivers / "tools" / "serial" / "aurora-agent.ps1"
            )
            return self.windows.update_agent(local)
        if method == "windows.bluetooth":
            return self.windows.bluetooth_diagnostics(
                transport=params.get("transport", "auto")
            )
        if method == "windows.ps":
            return self.windows.powershell(
                params["command"], slow=params.get("slow", False),
                transport=params.get("transport", "auto"),
            )
        if method == "windows.run":
            return self.windows.command(
                params["command"], transport=params.get("transport", "auto")
            )
        if method.startswith("windows.recovery."):
            recovery_verb = {
                "windows.recovery.ping": "PING",
                "windows.recovery.info": "INFO",
                "windows.recovery.run": "CMD",
                "windows.recovery.ps": "PS",
            }.get(method)
            if recovery_verb is None:
                raise ValueError(f"unknown WinPE recovery method {method!r}")
            return self.serial.winpe_call(
                Path(params["key_file"]), recovery_verb,
                params.get("command", ""),
                timeout=float(params.get("timeout", 150)),
            )
        if method == "windows.shutdown":
            self.events.publish("windows.shutdown.requesting", {"mode": "full"})
            self._shutdown_recovery_event.clear()
            with self._shutdown_recovery_lock:
                self._shutdown_recovery_result = None
            self._shutdown_requested_at = time.time()
            try:
                result = self.windows.shutdown()
            except Exception:
                self._shutdown_requested_at = None
                raise
            self.events.publish("windows.shutdown.requested", result)
            # Submission success is not shutdown success. Keep the serial
            # state truthful and wait on the boot classifier's condition for
            # an actual reset boundary (or a fault) instead of sleeping.
            outcome = self.boot.wait_for_outcome(
                ("reset-hold", "bugcheck", "guest-exception", "hv-panic"),
                timeout=180,
            )
            if (
                outcome.get("outcome") != "reset-hold"
                or (outcome.get("detail") or {}).get("requested") != "SYSTEM_OFF"
            ):
                raise RuntimeError(
                    "Windows shutdown ended in "
                    f"{outcome.get('outcome') or outcome.get('state')}, not clean SYSTEM_OFF"
                )
            if not self._shutdown_recovery_event.wait(240):
                raise TimeoutError(
                    "clean SYSTEM_OFF was observed, but resident m1n1 recovery "
                    "and chainload did not complete within 240s"
                )
            with self._shutdown_recovery_lock:
                recovery = dict(self._shutdown_recovery_result or {})
            if recovery.get("error"):
                raise RuntimeError(recovery["error"])
            return {**result, "outcome": outcome, "recovery": recovery}
        if method == "windows.push": return self.windows.push(Path(params["local"]), params["remote"], transport=params.get("transport", "auto"))
        if method == "windows.pull": return self.windows.pull(params["remote"], Path(params["local"]), transport=params.get("transport", "auto"))
        if method == "windows.diagnostics":
            return self._transient_hv_call(self.windows.diagnostics)
        if method == "windows.debug": return self.windows.diagnose(params["name"], params.get("args"), params.get("kwargs"), timeout=params.get("timeout", 180))
        if method == "windows.kd.start": return self.serial.kd_start(params.get("host", "127.0.0.1"), params.get("port", 50000))
        if method == "windows.kd.stop": return self.serial.kd_stop()
        if method == "windows.kd.status": return self.serial.kd_status()
        if method == "windows.kd.decode": return self.windows.kd_decode(Path(params["path"]) if params.get("path") else None)
        if method == "windbg.start": return self.windbg.start(params)
        if method == "windbg.stop": return self.windbg.stop()
        if method == "windbg.status": return self.windbg.status()
        if method == "windbg.exec": return self.windbg.execute(params["command"], timeout=float(params.get("timeout", 120)))
        if method == "windbg.break": return self.windbg.break_in()
        if method == "windbg.continue": return self.windbg.continue_run()
        if method == "windbg.events":
            return self.windbg.events_snapshot(
                limit=int(params.get("limit", 100)), wait=float(params.get("wait", 0))
            )
        if method == "vdm.status": return self.vdm.status()
        if method == "vdm.request": return self.vdm.request(params["command"])
        if method == "mu.profiles": return self.mu.profiles()
        if method == "mu.doctor": return self.mu.doctor()
        if method == "mu.build":
            profile = self._safe_profile(params)
            progress_id = params.get("progress_id")
            return self.mu.ensure(
                profile,
                force=params.get("force_build", False),
                progress=lambda message: self._build_progress(progress_id, "mu", message),
            )
        if method == "boot.profiles": return self.boot.list_profiles()
        if method == "boot.validate":
            m1n1_artifacts, mu_artifacts = self._requested_boot_artifacts(params)
            winpe_image, winpe_image_sha256 = self._requested_winpe_image(params)
            return self.boot.validate(
                self._safe_profile(params),
                m1n1_artifacts=m1n1_artifacts,
                mu_artifacts=mu_artifacts,
                winpe_image=winpe_image,
                winpe_image_sha256=winpe_image_sha256,
                usb3_right=params.get("usb3_right"),
                usb3_left=params.get("usb3_left", False),
                usb4_left=params.get("usb4_left", False),
                gpu_initdata=params.get("gpu_initdata", False),
            )
        if method == "boot.prepare":
            return self._prepare_boot(
                self._safe_profile(params), params.get("jobs"), params.get("progress_id"),
                force=params.get("force_build", False),
                usb3_right=params.get("usb3_right"),
                usb3_left=params.get("usb3_left", False),
                usb4_left=params.get("usb4_left", False),
                gpu_initdata=params.get("gpu_initdata", False),
                requested_artifacts=self._requested_boot_artifacts(params),
            )
        if method == "boot.start":
            m1n1_artifacts, mu_artifacts = self._requested_boot_artifacts(params)
            self._recover_paused_guest_for_boot()
            self._ensure_resident_proxy_for_boot()
            self._shutdown_requested_at = None
            self.serial.mark_guest_unavailable("boot-started")
            winpe_image, winpe_image_sha256 = self._requested_winpe_image(params)
            return self.boot.start(
                self._safe_profile(params),
                m1n1_artifacts=m1n1_artifacts,
                mu_artifacts=mu_artifacts,
                winpe_image=winpe_image,
                winpe_image_sha256=winpe_image_sha256,
                usb3_right=params.get("usb3_right"),
                usb3_left=params.get("usb3_left", False),
                usb4_left=params.get("usb4_left", False),
                gpu_initdata=params.get("gpu_initdata", False),
            )
        if method == "boot.run":
            profile = self._safe_profile(params)
            prepared = self._prepare_boot(
                profile, params.get("jobs"), params.get("progress_id"),
                force=params.get("force_build", False),
                usb3_right=params.get("usb3_right"),
                usb3_left=params.get("usb3_left", False),
                usb4_left=params.get("usb4_left", False),
                gpu_initdata=params.get("gpu_initdata", False),
                requested_artifacts=self._requested_boot_artifacts(params),
            )
            self._recover_paused_guest_for_boot()
            self._ensure_resident_proxy_for_boot()
            self._shutdown_requested_at = None
            self.serial.mark_guest_unavailable("boot-started")
            winpe_image, winpe_image_sha256 = self._requested_winpe_image(params)
            return {
                "prepare": prepared,
                "boot": self.boot.start(
                    profile,
                    usb3_right=params.get("usb3_right"),
                    usb3_left=params.get("usb3_left", False),
                    usb4_left=params.get("usb4_left", False),
                    gpu_initdata=params.get("gpu_initdata", False),
                    skip_first_reboot=params.get("skip_first_reboot", False),
                    m1n1_artifacts=Path(prepared["m1n1"]["artifact"]["path"]),
                    mu_artifacts=Path(prepared["mu"]["artifact"]["path"]),
                    winpe_image=winpe_image,
                    winpe_image_sha256=winpe_image_sha256,
                ),
            }
        if method == "boot.status": return self.boot.status()
        if method == "boot.tail": return self.boot.tail(params.get("lines", 80))
        if method == "boot.wait": return self.boot.wait(float(params.get("timeout", 600)))
        raise KeyError(f"unknown RPC method {method!r}")

    def _transient_hv_call(self, operation, *args, **kwargs):
        """Resume only when this operation paused a previously running guest."""
        lock = getattr(self, "_hv_call_lock", None)
        if lock is None:
            lock = threading.Lock()
            self._hv_call_lock = lock
        with lock:
            was_running = self.hv.status().get("state") == "running"
            primary = None
            try:
                return operation(*args, **kwargs)
            except Exception as exc:
                primary = exc
                raise
            finally:
                if was_running:
                    try:
                        self.hv.continue_guest()
                    except Exception:
                        if primary is None:
                            raise

    def _hv_monitor_snapshot(self) -> dict:
        lock = getattr(self, "_hv_monitor_lock", None)
        status = getattr(self, "_hv_monitor_status", {"state": "unavailable"})
        if lock is None:
            return dict(status)
        with lock:
            return dict(status)

    def _set_hv_monitor_status(self, **changes) -> None:
        with self._hv_monitor_lock:
            self._hv_monitor_status.update(changes)

    def _resolve_ssh_probe_endpoint(self) -> dict:
        """Resolve the configured SSH alias without contacting the guest."""
        host = self.config.ssh_host
        port = 22
        try:
            result = subprocess.run(
                ["ssh", "-G", host], capture_output=True, text=True,
                timeout=2, check=True,
            )
            for line in result.stdout.splitlines():
                key, _, value = line.partition(" ")
                if key == "hostname" and value:
                    host = value.strip()
                elif key == "port" and value:
                    port = int(value.strip())
        except Exception:
            pass
        return {"host": host, "port": port}

    def _guest_ssh_port_reachable(self) -> tuple[bool, str | None]:
        """Probe TCP only; never run a guest command or consult serial state."""
        endpoint = self._hv_monitor_endpoint
        try:
            with socket.create_connection(
                (endpoint["host"], endpoint["port"]), timeout=2,
            ):
                return True, None
        except OSError as exc:
            return False, f"{type(exc).__name__}: {exc}"

    def _monitor_guest_ssh_ready(self) -> None:
        """Declare Windows ready when the guest answers on SSH.

        The only other readiness signal is the serial agent's "AGENT READY"
        banner, and that never arrives when the guest's serial driver is
        disabled -- which made every `abg boot windows` run to its full
        timeout and exit non-zero even though Windows had been up for minutes.
        A TCP connect to the guest's SSH port is cheap, needs nothing running
        inside the guest beyond sshd, and is exactly the thing a caller means
        by "the guest is usable".

        This is a steady poll rather than a one-shot: readiness can arrive at
        any point during a boot, and the reachable moment must not be missed.
        """
        interval = max(0.5, float(getattr(self.config, "ssh_ready_poll_seconds", 2.0)))
        while not self._hv_monitor_stop.is_set():
            try:
                boot = self.boot.status()
                if (
                    boot.get("state") in ("booting", "running")
                    and boot.get("outcome") is None
                ):
                    reachable, _ = self._guest_ssh_port_reachable()
                    if reachable:
                        endpoint = self._hv_monitor_endpoint
                        self.events.publish(
                            "boot.ready.ssh",
                            {
                                "host": endpoint.get("host"),
                                "port": endpoint.get("port"),
                                "profile": boot.get("profile"),
                            },
                            level="info",
                        )
                        self.boot.mark_windows(
                            f"SSH READY {endpoint.get('host')}:{endpoint.get('port')}"
                        )
            except Exception:
                # A readiness probe must never take the daemon down.
                pass
            self._hv_monitor_stop.wait(interval)

    def _check_hv_bugcheck_once(self) -> dict | None:
        """Take one HV-only CPU sample and publish a deduplicated detection."""
        hv_status = self.hv.status()
        if hv_status.get("state") != "running":
            self._set_hv_monitor_status(
                state="idle", last_check=time.time(), last_error=None,
            )
            return None

        response = self._transient_hv_call(
            self.hv.call, "debug", "win_cpu_states", [True, 16], {}, timeout=20,
        )
        report = response.get("value") if isinstance(response, dict) else None
        verdict = _classify_hv_bugcheck_sample(report)
        now = time.time()
        if verdict is None:
            self._set_hv_monitor_status(
                state="watching", last_check=now, last_error=None,
            )
            return None

        boot = self.boot.status()
        fingerprint = (
            boot.get("pid"), verdict["code"], verdict["primary_pc"],
        )
        verdict = dict(verdict, boot_pid=boot.get("pid"), detected_at=now)
        with self._hv_monitor_lock:
            duplicate = fingerprint == self._hv_monitor_fingerprint
            if not duplicate:
                self._hv_monitor_fingerprint = fingerprint
            self._hv_monitor_status.update({
                "state": "detected", "last_check": now, "last_error": None,
                "last_detection": verdict,
            })
        if duplicate:
            return verdict

        logs = self.config.state_dir / "logs"
        logs.mkdir(parents=True, exist_ok=True)
        path = logs / f"fault-hv-bugcheck-{int(now)}.json"
        path.write_text(
            json.dumps({"verdict": verdict, "cpu_sample": report}, indent=2),
            encoding="utf-8",
        )
        verdict["path"] = str(path)
        self.events.publish("hv.bugcheck.detected", verdict, level="error")
        self.boot.mark_hv_bugcheck(verdict)
        return verdict

    def _monitor_hv_bugchecks(self) -> None:
        """Passively gate intrusive HV sampling; never consult serial state.

        Capturing every CPU requires a short HV pause.  Doing that on a fixed
        five-second cadence perturbs a healthy guest and can itself aggravate
        watchdog timing.  A TCP connect to the configured SSH port is the
        passive liveness signal only.  Three consecutive failures trigger one
        corroborating HV CPU capture, rate-limited to once per 30 seconds.
        SSH failure alone is never classified as a bugcheck.
        """
        while not self._hv_monitor_stop.is_set():
            try:
                hv_status = self.hv.status()
                if hv_status.get("state") != "running":
                    self._hv_monitor_liveness_failures = 0
                    self._set_hv_monitor_status(
                        state="idle", last_check=time.time(), last_error=None,
                        passive_failures=0,
                    )
                    self._hv_monitor_stop.wait(5.0)
                    continue

                reachable, error = self._guest_ssh_port_reachable()
                now = time.time()
                if reachable:
                    self._hv_monitor_liveness_failures = 0
                    self._set_hv_monitor_status(
                        state="watching", last_check=now, last_error=None,
                        passive_failures=0, signal="ssh-tcp",
                    )
                    self._hv_monitor_stop.wait(5.0)
                    continue

                self._hv_monitor_liveness_failures += 1
                failures = self._hv_monitor_liveness_failures
                self._set_hv_monitor_status(
                    state="suspected-unreachable", last_check=now,
                    last_error=error, passive_failures=failures,
                    signal="ssh-tcp",
                )
                # Never interrupt a running guest merely because SSH is not
                # reachable.  Early Windows boot legitimately has no SSH for
                # minutes, and the old corroboration path stopped every CPU
                # for a stack walk after three failed probes, then repeated the
                # stop every 30 seconds.  That debugger traffic materially
                # delayed boot and looked exactly like a spontaneous guest
                # breakpoint.  Fault-driven pauses remain fully preserved and
                # can be decoded explicitly; passive liveness monitoring must
                # stay passive.
                self._set_hv_monitor_status(
                    state="unreachable-passive", last_check=now,
                    last_error=error, passive_failures=failures,
                    signal="ssh-tcp",
                )
            except Exception as exc:
                self._set_hv_monitor_status(
                    state="unavailable", last_check=time.time(),
                    last_error=f"{type(exc).__name__}: {exc}",
                )
            self._hv_monitor_stop.wait(5.0)

    def _windows_ready(self, banner: str) -> None:
        self.boot.mark_windows(banner)

    def _request_vdm_recovery(
        self, command: str = "reboot",
    ) -> tuple[dict | None, str | None]:
        """Request only a normal reboot through the fixed ABG helper.

        The installed m1n1/m1n2 environment owns serial enumeration. ABG must
        never ask VDM to select serial, debug-USB, or Recovery Mode.  An
        integrated helper may use ``recover-reboot`` once per recovery cycle;
        that remains a normal target reboot, with one bounded local HPM reset
        available only when the helper inherits an already-wedged DBMa state.
        """
        try:
            return self.vdm.request(command), None
        except Exception as exc:
            warning = f"{type(exc).__name__}: {exc}"
            self.events.publish("boot.recovery.vdm-warning", {
                "command": command,
                "warning": warning,
                "vdm": self.vdm.status(),
            }, level="warning")
            return None, warning

    @staticmethod
    def _poll_recovery_wait(waiter, timeout: int, description: str) -> dict:
        """Wait for a recovery transition without any wait longer than 5s."""
        remaining = timeout
        last_timeout = None
        while remaining > 0:
            interval = min(_BOOT_RECOVERY_POLL_SLICE, remaining)
            try:
                return waiter(interval)
            except TimeoutError as exc:
                last_timeout = exc
                remaining -= interval
        raise TimeoutError(
            f"{description} did not complete within {timeout}s"
        ) from last_timeout

    @staticmethod
    def _vdm_recovery_command(helper: dict, *, reset_capable: bool) -> str:
        """Select the one bounded normal-reboot path supported by a helper."""
        if reset_capable and helper.get("backend") == "integrated":
            return "recover-reboot"
        return "reboot"

    def _recover_paused_guest_for_boot(self) -> None:
        status = self.boot.status()
        if status.get("state") != "paused":
            return
        self.events.publish("boot.recovery.started", {
            "reason": status.get("outcome"), "boot": status,
        })
        try:
            reboot = self.hv.reboot()
            self.events.publish("boot.recovery.hv-reboot", reboot)
            self._poll_recovery_wait(
                self.boot.wait_finished, _PAUSED_RECOVERY_TIMEOUT,
                "paused boot launcher",
            )
            connected = self._poll_recovery_wait(
                self.m1n1.wait_connected, _PAUSED_RECOVERY_TIMEOUT,
                "resident m1n1 reconnect",
            )
            connected = self.m1n1.probe()
        except Exception as normal_error:
            helper = self.vdm.status()
            if not helper.get("installed"):
                self.events.publish("boot.recovery.failed", {
                    "normal_error": f"{type(normal_error).__name__}: {normal_error}",
                    "vdm": "integrated helper unavailable",
                }, level="error")
                raise RuntimeError(
                    "paused guest recovery failed and ABG's integrated VDM "
                    "helper is unavailable"
                ) from normal_error
            self.events.publish("boot.recovery.vdm", {
                "reason": f"{type(normal_error).__name__}: {normal_error}"
            })
            recovery_command = self._vdm_recovery_command(
                helper, reset_capable=True,
            )
            _, helper_warning = self._request_vdm_recovery(recovery_command)
            try:
                self._poll_recovery_wait(
                    self.boot.wait_finished, _PAUSED_RECOVERY_TIMEOUT,
                    "boot launcher after VDM recovery",
                )
            except TimeoutError:
                # The VDM reboot just reset the UART out from under the
                # launcher, so it can never complete. Reap it here instead of
                # aborting with `external_owners` still held -- a stranded
                # lock blocks proxy re-adoption and any pending source reload,
                # which previously required manual operator cleanup.
                self.boot.reap_launcher()
                self._poll_recovery_wait(
                    self.boot.wait_finished, _BOOT_RECOVERY_POLL_SLICE,
                    "reaped boot launcher",
                )
            try:
                connected = self._poll_recovery_wait(
                    self.m1n1.wait_connected, _BOOT_VDM_RECONNECT_TIMEOUT,
                    "resident m1n1 after VDM recovery",
                )
                connected = self.m1n1.probe()
            except Exception as reconnect_error:
                if helper_warning:
                    raise RuntimeError(
                        "ABG VDM recovery did not restore resident m1n1: "
                        f"{helper_warning}"
                    ) from reconnect_error
                raise
        self.events.publish("boot.recovery.completed", {
            "m1n1": connected,
        })

    def _ensure_resident_proxy_for_boot(self) -> None:
        """Recover an idle but unusable resident proxy through ABG.

        A USB serial node can remain present after the resident proxy has
        stopped answering its bootstrap protocol. Starting run_guest in that
        state only produces a second opaque chainload timeout. Boot is an
        explicit recovery boundary, so use ABG's fixed-command VDM helper and
        wait on the manager's connection event before launching anything.
        """
        status = self.m1n1.status()
        if status.get("state") == "connected":
            try:
                self.m1n1.probe()
                return
            except Exception as probe_error:
                status = self.m1n1.status()
                self.events.publish("boot.recovery.protocol-stale", {
                    "error": f"{type(probe_error).__name__}: {probe_error}",
                    "m1n1": status,
                }, level="warning")
        if status.get("state") == "suspended":
            boot = self.boot.status()
            owners = status.get("external_owners", [])
            if not owners and boot.get("state") in ("idle", "finished"):
                # A launcher always resumes this manager in its drain-finally,
                # but a daemon/client interruption used to strand the bit.
                # Recover that software-only state locally before escalating
                # to a physical VDM reboot.
                self.m1n1.resume()
                self.events.publish("boot.recovery.resume-stale-suspension", {
                    "boot": boot, "m1n1": status,
                }, level="warning")
                try:
                    self.m1n1.wait_connected(5)
                    self.m1n1.probe()
                    return
                except Exception:
                    status = self.m1n1.status()
            else:
                raise BusyError(
                    "resident m1n1 is intentionally suspended by an active "
                    f"launcher: boot={boot.get('state')} "
                    f"owners={owners}"
                )
        if status.get("state") == "external-owner":
            raise BusyError(
                "resident m1n1 proxy is not available for boot: "
                f"state={status.get('state')} owners={status.get('external_owners', [])}"
            )

        # Give a newly appeared endpoint one short event-driven opportunity;
        # a recorded protocol error is already authoritative and needs no
        # extra delay.
        if not status.get("last_error"):
            try:
                self.m1n1.wait_connected(5)
                self.m1n1.probe()
                return
            except Exception:
                status = self.m1n1.status()

        helper = self.vdm.status()
        if not helper.get("installed"):
            raise RuntimeError(
                "resident m1n1 proxy is unresponsive and ABG VDM recovery "
                "is not installed"
            )
        recoveries = []
        warnings = []
        reconnect_errors = []
        for attempt in range(1, _BOOT_VDM_MAX_ATTEMPTS + 1):
            recovery_command = self._vdm_recovery_command(
                helper, reset_capable=attempt == 1,
            )
            self.events.publish("boot.recovery.vdm", {
                "reason": (
                    "resident-proxy-unresponsive" if attempt == 1 else
                    "protocol-unresponsive-after-vdm"
                ),
                "attempt": attempt,
                "max_attempts": _BOOT_VDM_MAX_ATTEMPTS,
                "m1n1": status,
                "vdm": helper,
                "command": recovery_command,
            })
            recovery, helper_warning = self._request_vdm_recovery(
                recovery_command
            )
            recoveries.append(recovery)
            warnings.append(helper_warning)
            try:
                connected = self._poll_recovery_wait(
                    self.m1n1.wait_connected,
                    _BOOT_VDM_RECONNECT_TIMEOUT,
                    "resident m1n1 after VDM recovery",
                )
                connected = self.m1n1.probe()
            except Exception as reconnect_error:
                reconnect_errors.append(
                    f"attempt {attempt}: {type(reconnect_error).__name__}: "
                    f"{reconnect_error}"
                )
                status = self.m1n1.status()
                if attempt < _BOOT_VDM_MAX_ATTEMPTS:
                    self.events.publish("boot.recovery.vdm-retry", {
                        "attempt": attempt,
                        "next_attempt": attempt + 1,
                        "max_attempts": _BOOT_VDM_MAX_ATTEMPTS,
                        "timeout_seconds": _BOOT_VDM_RECONNECT_TIMEOUT,
                        "error": reconnect_errors[-1],
                        "m1n1": status,
                        "vdm_warning": helper_warning,
                    }, level="warning")
                    continue

                helper_errors = [warning for warning in warnings if warning]
                detail = "; ".join(reconnect_errors)
                if helper_errors:
                    detail += "; VDM helper: " + "; ".join(helper_errors)
                raise RuntimeError(
                    "resident m1n1 stayed protocol-unresponsive after "
                    f"{_BOOT_VDM_MAX_ATTEMPTS} bounded VDM recovery attempts "
                    f"({_BOOT_VDM_RECONNECT_TIMEOUT}s each): {detail}"
                ) from reconnect_error

            self.events.publish("boot.recovery.completed", {
                "m1n1": connected,
                "attempt": attempt,
                "vdm": recovery,
                "vdm_attempts": recoveries,
                "vdm_warning": helper_warning,
                "vdm_warnings": warnings,
            })
            return

    def _recover_chainload_transport_failure(
        self, root_pid: int, spec: BootStartSpec, failed_status: dict,
    ) -> None:
        """Recover the resident proxy and retry one exact boot request.

        This path intentionally uses only managed m1n1/VDM state.  A guest
        serial banner can be stale after this failure and no Windows command
        channel exists before Mu has launched.
        """
        try:
            self._ensure_resident_proxy_for_boot()
            retried = self.boot.retry_chainload_transport(root_pid, spec)
        except Exception as exc:
            error = f"{type(exc).__name__}: {exc}"
            terminal = self.boot.fail_chainload_transport_retry(root_pid, error)
            self.events.publish(
                "boot.retry.failed",
                {
                    "root_pid": root_pid,
                    "error": error,
                    "failed_boot": failed_status,
                    "boot": terminal,
                },
                level="error",
            )
            return
        self.events.publish("boot.retry.completed", {
            "root_pid": root_pid,
            "recovered_boot": failed_status,
            "boot": retried,
            "start_spec": spec.public(),
        })

    def _boot_outcome(self, outcome: str, status: dict) -> None:
        if outcome in ("bugcheck", "guest-exception", "hv-panic"):
            self._collect_fault_evidence(outcome, status)
            return
        if outcome != "reset-hold":
            return
        requested_at = self._shutdown_requested_at
        started_at = status.get("started_at", 0)
        requested = (status.get("detail") or {}).get("requested")
        if not requested_at or requested_at < started_at or requested != "SYSTEM_OFF":
            self.events.publish(
                "target.reset.unexpected",
                {"boot": status, "expected": "SYSTEM_OFF"}, level="error"
            )
            self._collect_fault_evidence("unexpected-reset", status)
            return
        self._shutdown_requested_at = None
        self.events.publish("windows.shutdown.completed", {"boot": status})
        self.events.publish("target.reboot.requested", {
            "source": "guest-system-reset", "boot": status,
        })
        try:
            self._recover_paused_guest_for_boot()
        except Exception as exc:
            error = f"{type(exc).__name__}: {exc}"
            self.events.publish(
                "target.reboot.failed",
                {"error": error}, level="error",
            )
            self._finish_shutdown_recovery(error=error)
            return
        try:
            chainload = self._chainload_latest(wait=False)
        except Exception as first_error:
            # A failed chainload normally poisons/disconnects the cached proxy.
            # Give ABG's fixed recovery path one opportunity, then retry the
            # exact verified artifact instead of leaving the lifecycle half done.
            try:
                self._ensure_resident_proxy_for_boot()
                chainload = self._chainload_latest(wait=False)
            except Exception as retry_error:
                error = (
                    f"{type(retry_error).__name__}: {retry_error}; first "
                    f"chainload error: {type(first_error).__name__}: {first_error}"
                )
                self.events.publish(
                    "target.chainload.failed", {"error": error}, level="error",
                )
                self._finish_shutdown_recovery(error=error)
                return
        self.events.publish("target.chainload.completed", chainload)
        self._finish_shutdown_recovery(chainload=chainload)

    def _finish_shutdown_recovery(
        self, *, chainload: dict | None = None, error: str | None = None,
    ) -> None:
        result = {"completed": error is None}
        if chainload is not None:
            result["chainload"] = chainload
        if error is not None:
            result["error"] = error
        with self._shutdown_recovery_lock:
            self._shutdown_recovery_result = result
        self._shutdown_recovery_event.set()

    def _collect_fault_evidence(self, outcome: str, status: dict) -> None:
        boot_pid = int(status.get("pid") or 0)
        with self._fault_lock:
            if boot_pid in self._fault_runs:
                return
            self._fault_runs.add(boot_pid)
        stamp = time.strftime("%Y%m%d-%H%M%S")
        path = self.config.state_dir / "logs" / f"fault-{outcome}-{stamp}.json"
        path.parent.mkdir(parents=True, exist_ok=True)
        log_path = Path(status["log"]) if status.get("log") else None
        log_tail = []
        if log_path and log_path.is_file():
            log_tail = log_path.read_text(
                encoding="utf-8", errors="replace"
            ).splitlines()[-600:]
        evidence = {
            "outcome": outcome,
            "captured_at": time.time(),
            "boot": status,
            "raw_log_tail": log_tail,
            "diagnostics": {},
        }
        if outcome == "unexpected-reset" and status.get("detail", {}).get(
            "requested"
        ) == "SYSTEM_RESET":
            # Windows' PSCI bugcheck hold preserves the stop code in x21 on
            # the validated ARM64 path. This is still a register-window hint,
            # not a substitute for reading nt!KiBugCheckData.
            code = _last_register_value(log_tail, 21)
            if code:
                name = _BUGCHECK_NAMES.get(code, "UNKNOWN_BUGCHECK")
                evidence["suspected_bugcheck"] = {
                    "code": code,
                    "code_hex": f"0x{code:x}",
                    "name": name,
                    "register": "x21",
                    "confidence": "suspected",
                    "basis": (
                        "SYSTEM_RESET before agent-ready; x21 from final SMC "
                        "context (not KiBugCheckData)"
                    ),
                }
                self.events.publish(
                    "fault.classified",
                    {
                        "outcome": outcome,
                        "classification": "suspected-bugcheck",
                        "code": f"0x{code:x}",
                        "name": name,
                        "path": str(path),
                    },
                    level="error",
                )
        elif outcome == "guest-exception":
            ipa = _last_hex_field(log_tail, r"Unmapped IPA\s+0x([0-9a-f]+)")
            esr = _last_hex_field(log_tail, r"\bESR\s*=\s*0x([0-9a-f]+)")
            far = _last_hex_field(log_tail, r"\bFAR\s*=\s*0x([0-9a-f]+)")
            elr = _last_hex_field(log_tail, r"\bELR\s*=\s*0x([0-9a-f]+)")
            cpu = _last_hex_field(log_tail, r"\[cpu([0-9a-f]+)\]\s+Guest exception")
            if ipa is not None:
                evidence["exception"] = {
                    "classification": "memory-translation-violation",
                    "kind": "unmapped-ipa",
                    "ipa": ipa,
                    "ipa_hex": f"0x{ipa:x}",
                    "esr": esr,
                    "esr_hex": f"0x{esr:x}" if esr is not None else None,
                    "far": far,
                    "far_hex": f"0x{far:x}" if far is not None else None,
                    "elr": elr,
                    "elr_hex": f"0x{elr:x}" if elr is not None else None,
                    "cpu": cpu,
                }
                self.events.publish(
                    "fault.classified",
                    {
                        "outcome": outcome,
                        "classification": "memory-translation-violation",
                        "detail": f"unmapped IPA 0x{ipa:x}",
                        "path": str(path),
                    },
                    level="error",
                )
        diagnostics = (
            ("bugcheck", [], {}),
            ("snapshot", [], {}),
            # A pre-ExitBootServices boot-manager failure is often rendered
            # only through GOP.  Capture it while m1n1 is still holding the
            # guest at the PSCI reset boundary; UART cannot carry the Windows
            # boot-status/error text and the framebuffer is immutable here.
            ("framebuffer", [f"{outcome}-reset-hold"], {}),
            # Preserve symbol-free boot-storage/controller state first. PnP
            # and kernel walks may be unavailable or slow in an early 0x7B.
            ("storage", [], {}),
            ("xhc2", [], {}),
            ("usb3", [], {}),
            ("pnp", ["NTAS|APPL|PCI|USB|ACPI", 500], {}),
            ("modules", [], {}),
            ("processes", [], {}),
            ("irq", [], {}),
            ("ans", [], {}),
            ("wireless-dart", [], {}),
        )
        self.events.publish("fault.diagnostics.started", {
            "outcome": outcome, "boot_pid": boot_pid, "path": str(path),
        }, level="error")
        for name, args, kwargs in diagnostics:
            try:
                result = self.windows.diagnose(name, args, kwargs, timeout=120)
            except Exception as exc:
                result = {"error": f"{type(exc).__name__}: {exc}"}
            evidence["diagnostics"][name] = result
            temporary = path.with_suffix(".json.tmp")
            temporary.write_text(
                json.dumps(evidence, indent=2, sort_keys=True, ensure_ascii=False) + "\n",
                encoding="utf-8",
            )
            temporary.replace(path)
            self.events.publish("fault.diagnostics.item", {
                "outcome": outcome,
                "boot_pid": boot_pid,
                "diagnostic": name,
                "ok": "error" not in result,
                "path": str(path),
            }, level="error" if "error" in result else "info")
        self.events.publish("fault.diagnostics.completed", {
            "outcome": outcome, "boot_pid": boot_pid, "path": str(path),
        }, level="error")


    def _usb4(self, method: str, params: dict):
        """Bounded USB4/Type5 phase ladder.

        Deliberately narrow: it drives m1n1's existing bounded selectors and
        never reaches the PIPE mux commit. `usb4.preflight` is strictly
        read-only and is also taken automatically at the start of every
        `usb4.ladder` run, so the adopt-vs-power-cycle datum is captured
        before power is touched on every run rather than only when someone
        remembers to ask for it.
        """
        from .usb4_ladder import Usb4Ladder, STOP_NAMES

        ladder = Usb4Ladder(
            self.m1n1,
            down_adapter=self.boot.target.usb4_down_adapter,
            lane_adapters=self.boot.target.usb4_lane_adapters,
        )
        port = int(params.get("port", self.boot.target.usb_left_port))
        if port not in self.boot.target.usb4_ports:
            allowed = ", ".join(str(value) for value in self.boot.target.usb4_ports)
            raise ValueError(f"USB4 port must be one of: {allowed}")
        if method == "usb4.preflight":
            return ladder.preflight()
        if method == "usb4.status":
            return ladder.status(port)
        if method == "usb4.abort":
            return ladder.abort(port)
        if method == "usb4.ladder":
            stop = params.get("stop", "preflight")
            if stop not in STOP_NAMES:
                raise ValueError(
                    f"unknown USB4 stop {stop!r}; valid stops are {', '.join(STOP_NAMES)}"
                )
            return ladder.run(
                port=port,
                stop=stop,
                # None is meaningful: "the operator asserted nothing, use the
                # measured CD3217 orientation". bool()-ing it here would turn
                # every unasserted run back into a silent "not flipped" guess.
                flipped=(
                    None if params.get("flipped") is None
                    else bool(params["flipped"])
                ),
                # None means "no assertion, use the measured contract" -- see
                # the flipped comment above. Same defect, same fix.
                thunderbolt=(
                    None if params.get("thunderbolt") is None
                    else bool(params["thunderbolt"])
                ),
            )
        raise ValueError(f"unknown USB4 method {method}")

    def _chainload_latest(self, *, wait: bool) -> dict:
        artifact = self.m1n1_builder.ensure()["artifact"]
        image = Path(artifact["files"]["m1n1.macho"]["path"])
        if wait:
            self._poll_recovery_wait(
                self.m1n1.wait_connected, 60,
                "resident m1n1 before chainload",
            )
        self.events.publish("target.chainload.started", {
            "image": str(image), "sha256": artifact["files"]["m1n1.macho"]["sha256"],
        })
        self.m1n1.suspend()
        env = os.environ.copy()
        env["M1N1DEVICE"] = self.config.proxy_device
        completed = None
        try:
            completed = subprocess.run(
                [
                    str(self.config.python),
                    str(self.config.m1n1 / "proxyclient" / "tools" / "chainload.py"),
                    str(image),
                ],
                cwd=self.config.m1n1,
                env=env,
                check=False,
                capture_output=True,
                text=True,
                timeout=180,
            )
        finally:
            self.m1n1.resume()
        try:
            reconnected = self._poll_recovery_wait(
                self.m1n1.wait_connected, 60,
                "resident m1n1 after chainload",
            )
        except Exception as reconnect_error:
            if completed is not None and completed.returncode:
                detail = (completed.stdout + completed.stderr).strip()
                raise RuntimeError(
                    f"chainloader exited with status {completed.returncode}; "
                    f"new proxy did not reconnect: {reconnect_error}\n{detail}"
                ) from reconnect_error
            raise
        warning = None
        if completed.returncode:
            warning = (
                f"chainloader exited with status {completed.returncode}, but the "
                "new proxy reconnected and passed its managed probe"
            )
            self.events.publish("target.chainload.warning", {
                "warning": warning,
                "stdout": completed.stdout,
                "stderr": completed.stderr,
            }, level="warning")
        return {
            "image": str(image),
            "sha256": artifact["files"]["m1n1.macho"]["sha256"],
            "output": completed.stdout,
            "stderr": completed.stderr,
            "warning": warning,
            "m1n1": reconnected,
        }

    def _safe_profile(self, params: dict) -> str:
        if params.get("profile") is not None:
            return self.mu.require_safe_profile(params["profile"])
        return self.mu.resolve_profile(
            ans=params.get("ans", True), wireless=params.get("wireless", True),
            xhc2=params.get("xhc2", True),
            usb3_left=params.get("usb3_left", False),
            usb4_left=params.get("usb4_left", False),
        )

    def _build_progress(self, operation: str | None, component: str, message: str) -> None:
        if operation:
            self.events.publish("build.progress", {
                "operation": operation, "component": component, "message": message,
            })

    def _prepare_boot(
        self,
        profile: str,
        jobs: int | None = None,
        progress_id: str | None = None,
        *,
        force=False,
        usb3_right: bool | None = None,
        usb3_left: bool = False,
        usb4_left: bool = False,
        gpu_initdata: bool = False,
        requested_artifacts: tuple[Path | None, Path | None] = (None, None),
    ) -> dict:
        requested_m1n1, requested_mu = requested_artifacts
        if requested_m1n1 is not None:
            self._build_progress(progress_id, "boot", "Validating exact pinned artifacts")
            validation = self.boot.validate(
                profile,
                m1n1_artifacts=requested_m1n1,
                mu_artifacts=requested_mu,
                usb3_right=usb3_right,
                usb3_left=usb3_left,
                usb4_left=usb4_left,
                gpu_initdata=gpu_initdata,
            )
            if not validation["valid"]:
                raise RuntimeError(validation["output"])
            return {
                "mu": {"reused": True, "artifact": {"path": str(requested_mu)}},
                "m1n1": {"reused": True, "artifact": {"path": str(requested_m1n1)}},
                "validation": validation,
            }
        self._build_progress(progress_id, "mu", f"Checking native Mu profile {profile}")
        mu = self.mu.ensure(
            profile,
            force=force,
            progress=lambda message: self._build_progress(progress_id, "mu", message),
        )
        self._build_progress(
            progress_id, "mu", "Reused unchanged Mu artifact" if mu["reused"] else "Built changed Mu source"
        )
        self._build_progress(progress_id, "m1n1", "Ensuring current m1n1 artifact")
        m1n1 = self.m1n1_builder.ensure(jobs=jobs, force=force)
        self._build_progress(
            progress_id, "m1n1", "Reused current m1n1 artifact" if m1n1["reused"] else "Built current m1n1 artifact"
        )
        self._build_progress(progress_id, "boot", "Validating boot artifact contract")
        validation = self.boot.validate(
            profile,
            m1n1_artifacts=Path(m1n1["artifact"]["path"]),
            mu_artifacts=Path(mu["artifact"]["path"]),
            usb3_right=usb3_right,
            usb3_left=usb3_left,
            usb4_left=usb4_left,
            gpu_initdata=gpu_initdata,
        )
        if not validation["valid"]:
            raise RuntimeError(validation["output"])
        self._build_progress(progress_id, "boot", "Boot artifacts ready")
        return {"mu": mu, "m1n1": m1n1, "validation": validation}

    @staticmethod
    def _requested_boot_artifacts(params: dict) -> tuple[Path | None, Path | None]:
        m1n1 = params.get("m1n1_artifacts")
        mu = params.get("mu_artifacts")
        if (m1n1 is None) != (mu is None):
            raise ValueError(
                "exact boot selection requires both m1n1_artifacts and mu_artifacts"
            )
        if m1n1 is None:
            return None, None
        return Path(m1n1).resolve(), Path(mu).resolve()

    @staticmethod
    def _requested_winpe_image(params: dict) -> tuple[Path | None, str | None]:
        """Carry an explicitly pinned WinPE RAM disk into the boot manager.

        The image and its digest are an atomic pair, exactly like the
        m1n1/Mu artifact directories. A partial pin is rejected here so the
        RAM disk can never be quietly omitted from the launcher argv.
        """
        image = params.get("winpe_image")
        digest = params.get("winpe_image_sha256")
        if (image is None) != (digest is None):
            raise ValueError(
                "exact WinPE selection requires both winpe_image and "
                "winpe_image_sha256"
            )
        if image is None:
            return None, None
        return Path(image).resolve(), str(digest)
