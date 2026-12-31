# SPDX-License-Identifier: MIT
from __future__ import annotations

import argparse
import json
import shlex
import sys
import threading
import time
import uuid
import zlib
from pathlib import Path

from .client import Client
from .config import Config
from .errors import AuroraDbgError, RpcError
from .install import ServiceInstaller
from .usb4_ladder import STOP_NAMES as _USB4_STOPS


LOG_KINDS = (
    "build.progress",
    "boot.started",
    "boot.progress",
    "boot.recovery.started",
    "boot.recovery.hv-reboot",
    "boot.recovery.vdm",
    "boot.recovery.vdm-warning",
    "boot.recovery.completed",
    "boot.recovery.failed",
    "m1n1.output",
    "uart.output",
    "windows.ready",
    "windows.shutdown.requesting",
    "windows.shutdown.requested",
    "boot.outcome",
    "boot.finished",
    "windows.shutdown.completed",
    "target.reset.unexpected",
    "target.reboot.requested",
    "target.reboot.failed",
    "target.chainload.started",
    "target.chainload.completed",
    "target.chainload.failed",
    "fault.diagnostics.started",
    "fault.classified",
    "fault.diagnostics.item",
    "fault.diagnostics.completed",
)


def _value(text: str):
    try:
        return json.loads(text)
    except json.JSONDecodeError:
        try:
            return int(text, 0)
        except ValueError:
            return text


def _kwargs(values: list[str]) -> dict:
    result = {}
    for item in values:
        key, separator, value = item.partition("=")
        if not separator or not key:
            raise ValueError(f"keyword argument must be NAME=VALUE: {item!r}")
        result[key] = _value(value)
    return result


def _add_call_arguments(parser):
    parser.add_argument(
        "scope",
        choices=("iface", "p", "u", "hv", "fault", "debug", "storage", "xfer"),
    )
    parser.add_argument("method")
    parser.add_argument("args", nargs="*", type=_value)
    parser.add_argument("--kw", action="append", default=[], metavar="NAME=JSON")
    parser.add_argument("--timeout", type=float, default=120)


def _add_feature_flags(parser, *, boot=False):
    parser.add_argument(
        "--profile",
        help="select an explicit ABG-approved sealed Mu profile",
    )
    parser.add_argument("--no-ans", action="store_true", help="disable ANS while keeping the mandatory GPU")
    parser.add_argument("--no-wireless", action="store_true", help="disable wireless while keeping the mandatory GPU")
    parser.add_argument("--no-xhc2", action="store_true", help="hide the right-side XHC2 controller from Windows")
    if boot:
        parser.add_argument(
            "--usb3-left", action="store_true",
            help="enable the complete measured ATCPHY USB3 handoff on the left boot port",
        )
        parser.add_argument(
            "--usb4-left", action="store_true",
            help="bring the left boot port up as a USB4/Thunderbolt tunnel "
                 "(PIPE 0x11); mutually exclusive with --usb3-left",
        )
        parser.add_argument(
            "--no-usb3-right", action="store_true",
            help="keep XHC2 visible but leave its USB3 PHY off (USB2 isolation)",
        )
        parser.add_argument(
            "--no-first-reboot", dest="skip_first_reboot", action="store_true",
            help="skip the launcher's [1/3] target reboot and chainload straight "
                 "onto the resident m1n1. Valid only when the target is already "
                 "sitting at a fresh proxy prompt (e.g. right after "
                 "`abg m1n1 eval 'p.reboot()'`); after a guest has run on this "
                 "m1n1 the reboot is what gives the chainload a clean base",
        )
        parser.add_argument(
            "--gpu-initdata", dest="gpu_initdata", action="store_true", default=True,
            help="publish the exact measured AGX preboot initdata handoff (default: on)",
        )
        parser.add_argument(
            "--no-gpu-initdata", dest="gpu_initdata", action="store_false",
            help="suppress the AGX preboot initdata handoff; without it the driver's "
                 "handoff validation rejects Mu's zero-filled placeholder pages "
                 "(calibration_rc -2) and takes its fail-open path: the ASC CPU is "
                 "never started, KernelUatReady stays FALSE, and every BO create and "
                 "VM_BIND fails while the devnode still reports CM_PROB_NONE",
        )


def _add_artifact_flags(parser):
    parser.add_argument(
        "--m1n1-artifacts", type=Path,
        help="pin an exact sealed m1n1 artifacts directory (requires --mu-artifacts)",
    )
    parser.add_argument(
        "--mu-artifacts", type=Path,
        help="pin an exact sealed Mu artifacts directory (requires --m1n1-artifacts)",
    )
    parser.add_argument(
        "--winpe-image", type=Path,
        help="append an exact WinPE FAT RAM disk image to the Mu payload "
             "(requires --winpe-image-sha256)",
    )
    parser.add_argument(
        "--winpe-image-sha256",
        help="expected SHA-256 of --winpe-image; the boot fails closed on any "
             "mismatch instead of silently booting without the RAM disk",
    )


def _request_with_progress(
    client: Client,
    method: str,
    params: dict,
    *,
    timeout: float,
    return_cursor: bool = False,
):
    operation = uuid.uuid4().hex
    params = {**params, "progress_id": operation}
    after = client.request("system.events", {"after": 0, "limit": 1})["latest"]
    result = {}

    def request():
        try:
            result["value"] = client.request(method, params, timeout=timeout)
        except BaseException as exc:
            result["error"] = exc

    worker = threading.Thread(target=request, daemon=True)
    worker.start()
    while True:
        batch = client.request("system.events", {
            "after": after,
            "limit": 1000,
            "wait": 1 if worker.is_alive() else 0,
            "kinds": ["build.progress"],
        }, timeout=6)
        for event in batch["events"]:
            after = max(after, event["id"])
            data = event["data"]
            if data.get("operation") == operation:
                # Same elapsed stamp as the boot event lines, so the prepare
                # phase and the launcher phase read on one timeline. This is
                # how "boot start is slow" becomes an answerable question.
                print(
                    f'[{time.monotonic() - _STARTED:6.1f}s] '
                    f'[{data.get("component", "build")}] {data.get("message", "")}',
                    file=sys.stderr, flush=True,
                )
        if not worker.is_alive():
            break
    worker.join()
    if "error" in result:
        raise result["error"]
    value = result["value"]
    return (value, after) if return_cursor else value


def _request_with_lifecycle_progress(
    client: Client, method: str, params: dict, *, timeout: float,
):
    """Run one lifecycle RPC while rendering persisted events as they happen."""
    after = client.request("system.events", {"after": 0, "limit": 1})["latest"]
    result = {}

    def request():
        try:
            result["value"] = client.request(method, params, timeout=timeout)
        except BaseException as exc:
            result["error"] = exc

    worker = threading.Thread(target=request, daemon=True)
    worker.start()
    while True:
        batch = client.request("system.events", {
            "after": after,
            "limit": 1000,
            "wait": 1 if worker.is_alive() else 0,
            "kinds": list(LOG_KINDS),
        }, timeout=6)
        _print_events(batch["events"], detailed=False)
        after = (
            batch["events"][-1]["id"]
            if len(batch["events"]) == 1000 else batch["latest"]
        )
        if not worker.is_alive():
            break
    worker.join()
    if "error" in result:
        raise result["error"]
    return result["value"]


_SCALARS = (str, int, float, bool, type(None))

#: Floats in this range are wall-clock epochs, not measurements: no duration,
#: size or count this tool reports lands between 2017 and 2096.  The useful
#: question about a timestamp is always "how long ago", not "which epoch
#: second", and raw epoch floats made every status dump unreadable.
_EPOCH_MIN = 1_500_000_000.0
_EPOCH_MAX = 4_000_000_000.0


def _scalar(value, key: str | None = None) -> str:
    if value is None:
        return "-"
    if value is True:
        return "true"
    if value is False:
        return "false"
    if isinstance(value, float):
        if _EPOCH_MIN < value < _EPOCH_MAX:
            stamp = time.strftime("%H:%M:%S", time.localtime(value))
            age = time.time() - value
            return f"{stamp} ({age:.0f}s ago)" if age >= 0 else stamp
        return f"{value:.3f}".rstrip("0").rstrip(".")
    return str(value)


def _render_plain(value, indent: int = 0) -> list[str]:
    """Render a JSON-ish value as compact, aligned, greppable plaintext.

    Scalars are printed on the key's own line and aligned per block so a
    status dump reads as a table.  Nested containers become indented blocks.
    Multi-line strings keep their newlines instead of being escaped, which is
    the single biggest readability win over json.dumps.
    """
    pad = "  " * indent
    lines: list[str] = []
    if isinstance(value, dict):
        if not value:
            return [pad + "(empty)"]

        def inline(key, item) -> str | None:
            if isinstance(item, _SCALARS) and "\n" not in str(item):
                return _scalar(item, key)
            if isinstance(item, (list, tuple)) and all(
                isinstance(entry, _SCALARS) for entry in item
            ):
                if not item:
                    return "(none)"
                joined = ", ".join(_scalar(entry) for entry in item)
                if len(joined) <= 100:
                    return joined
            return None

        rendered = {key: inline(key, item) for key, item in value.items()}
        width = max(
            (len(str(key)) for key, text in rendered.items() if text is not None),
            default=0,
        )
        for key, item in value.items():
            label = str(key)
            text = rendered[label] if label in rendered else rendered[key]
            if text is not None:
                lines.append(f"{pad}{label.ljust(width)}  {text}")
            elif isinstance(item, str):
                lines.append(f"{pad}{label}:")
                lines.extend(
                    "  " * (indent + 1) + line
                    for line in item.replace("\r\n", "\n").replace("\r", "\n").split("\n")
                )
            else:
                lines.append(f"{pad}{label}:")
                lines.extend(_render_plain(item, indent + 1))
        return lines
    if isinstance(value, (list, tuple)):
        if not value:
            return [pad + "(none)"]
        if all(isinstance(item, _SCALARS) for item in value):
            joined = ", ".join(_scalar(item) for item in value)
            return [pad + joined] if len(joined) <= 100 else [
                f"{pad}- {_scalar(item)}" for item in value
            ]
        for index, item in enumerate(value):
            lines.append(f"{pad}[{index}]")
            lines.extend(_render_plain(item, indent + 1))
        return lines
    if isinstance(value, str) and "\n" in value:
        return [pad + line for line in value.split("\n")]
    return [pad + _scalar(value)]


#: Every resolved Windows symbol carries this honesty tag inline.  It is the
#: same warning on every line of a 10-CPU capture, so hoist it to one header
#: line and print the symbols themselves clean.
_SYMBOL_TAG = "[PUBLIC-CORROBORATION]"


def _clean_symbol(symbol) -> str:
    text = str(symbol or "")
    return text.replace(_SYMBOL_TAG, "") or "-"


def _daif(flags) -> str:
    if not isinstance(flags, dict):
        return "-"
    return "".join(
        name if flags.get(name) else "." for name in ("D", "A", "I", "F")
    )


def _stack_signature(cpu: dict) -> tuple:
    return (
        cpu.get("state"),
        _clean_symbol(cpu.get("pc_symbol")),
        tuple(
            _clean_symbol(frame.get("symbol"))
            for frame in cpu.get("backtrace", [])
            if isinstance(frame, dict)
        ),
    )


def _render_hv_state(value: dict) -> str:
    """Render an hv CPU capture as a table plus deduplicated stacks.

    A 10-CPU capture is ~2000 lines of JSON dominated by register dumps and by
    the same idle backtrace repeated for every parked core.  The parts anyone
    reads are: which CPU is where, and the distinct stacks.  Registers stay
    available under --json.
    """
    cpus = [cpu for cpu in value.get("cpus", []) if isinstance(cpu, dict)]
    if not cpus:
        return "no CPU state captured"
    lines: list[str] = []
    if value.get("symbols"):
        lines.append(
            "symbols: Windows public symbols, corroboration only "
            "(RVAs are not proven exact)"
        )
    if value.get("symbol_error"):
        lines.append(f"symbol_error: {value['symbol_error']}")
    base = value.get("kernel_base")
    if isinstance(base, int):
        lines.append(f"kernel_base: {base:#x}   original_cpu: {value.get('original_cpu')}")
    lines.append("")
    lines.append(f"{'CPU':>3}  {'STATE':<10} {'MODE':<5} {'PC':<20} SYMBOL")
    for cpu in cpus:
        pc = cpu.get("pc")
        pc_text = f"{pc:#018x}" if isinstance(pc, int) else "-"
        lines.append(
            f"{cpu.get('cpu'):>3}  {str(cpu.get('state') or '-'):<10} "
            f"{str(cpu.get('mode') or '-'):<5} {pc_text:<20} "
            f"{_clean_symbol(cpu.get('pc_symbol'))}"
        )

    groups: dict[tuple, list[dict]] = {}
    for cpu in cpus:
        groups.setdefault(_stack_signature(cpu), []).append(cpu)
    for signature, members in groups.items():
        ids = ",".join(str(cpu.get("cpu")) for cpu in members)
        head = members[0]
        lines.append("")
        detail = (
            f"cpu {ids}  {head.get('state')}  daif={_daif(head.get('daif'))}"
            f"  capture={head.get('capture_code')}"
        )
        if head.get("is_fault"):
            esr = head.get("esr")
            far = head.get("far")
            detail += (
                f"  FAULT esr={esr:#x}" if isinstance(esr, int) else "  FAULT"
            )
            if isinstance(far, int):
                detail += f" far={far:#x}"
        if len(members) > 1:
            detail += f"  ({len(members)} CPUs, identical stack)"
        lines.append(detail)
        frames = [f for f in head.get("backtrace", []) if isinstance(f, dict)]
        if not frames:
            lines.append("  (no frames)")
        for index, frame in enumerate(frames):
            address = frame.get("address")
            address_text = f"{address:#018x}" if isinstance(address, int) else "-"
            lines.append(
                f"  {index:>2}  {address_text}  {_clean_symbol(frame.get('symbol'))}"
            )
    return "\n".join(lines)


def _png_from_ppm(ppm: bytes) -> bytes:
    """Encode a binary P6 PPM as a PNG using only the standard library.

    Pillow is not a dependency of this tool and must not become one for a
    screenshot.  zlib plus four chunks is the whole format.
    """
    if not ppm.startswith(b"P6"):
        raise ValueError("framebuffer capture is not a binary P6 PPM")
    fields: list[bytes] = []
    offset = 2
    while len(fields) < 3:
        while offset < len(ppm) and ppm[offset:offset + 1].isspace():
            offset += 1
        if ppm[offset:offset + 1] == b"#":
            while offset < len(ppm) and ppm[offset:offset + 1] not in (b"\n", b"\r"):
                offset += 1
            continue
        start = offset
        while offset < len(ppm) and not ppm[offset:offset + 1].isspace():
            offset += 1
        fields.append(ppm[start:offset])
    width, height, maxval = (int(field) for field in fields)
    if maxval != 255:
        raise ValueError(f"unsupported PPM maxval {maxval}")
    offset += 1
    pixels = ppm[offset:offset + width * height * 3]
    if len(pixels) != width * height * 3:
        raise ValueError("truncated PPM pixel data")

    raw = bytearray()
    for row in range(height):
        raw.append(0)  # filter type 0 (None)
        raw += pixels[row * width * 3:(row + 1) * width * 3]

    def chunk(tag: bytes, payload: bytes) -> bytes:
        return (
            len(payload).to_bytes(4, "big") + tag + payload
            + (zlib.crc32(tag + payload) & 0xFFFFFFFF).to_bytes(4, "big")
        )

    header = (
        width.to_bytes(4, "big") + height.to_bytes(4, "big")
        + bytes((8, 2, 0, 0, 0))  # 8-bit, truecolour RGB
    )
    return (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", header)
        + chunk(b"IDAT", zlib.compress(bytes(raw), 6))
        + chunk(b"IEND", b"")
    )


def _capture_framebuffer(args, client: Client) -> dict:
    """Capture the guest scanout through the hypervisor and write one PNG."""
    kwargs = {"label": args.label}
    for name in ("base", "width", "height", "stride"):
        value = getattr(args, name, None)
        if value is not None:
            kwargs[name] = value
    result = client.request("hv.call", {
        "scope": "debug", "method": "win_capture_framebuffer",
        "args": [], "kwargs": kwargs, "timeout": args.timeout,
    }, timeout=args.timeout + 15)
    metadata = result.get("value") if isinstance(result, dict) else None
    if not isinstance(metadata, dict) or not metadata.get("ppm_path"):
        raise AuroraDbgError(
            "framebuffer capture returned no image; the hypervisor must be "
            "attached to a running guest"
        )
    source = Path(metadata["ppm_path"])
    output = Path(args.output).expanduser()
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_bytes(_png_from_ppm(source.read_bytes()))
    return {
        "png": str(output),
        "bytes": output.stat().st_size,
        "width": metadata.get("width"),
        "height": metadata.get("height"),
        "raw": metadata.get("raw_path"),
    }


def _render_error(exc) -> str:
    """One readable block instead of a JSON-encoded Python traceback.

    RpcError carries the daemon-side traceback in ``data``.  Printing it as a
    JSON string escaped every newline and buried the one line that says what
    actually failed, so surface that line and keep the rest behind --json.
    """
    lines = [f"error: {type(exc).__name__}", f"message: {exc}"]
    data = getattr(exc, "data", None)
    if isinstance(data, dict):
        traceback_text = data.get("traceback")
        if isinstance(traceback_text, str) and traceback_text.strip():
            frames = [line for line in traceback_text.strip().splitlines() if line.strip()]
            lines.append(f"cause: {frames[-1].strip()}")
        for key, item in data.items():
            if key == "traceback":
                continue
            if isinstance(item, _SCALARS):
                lines.append(f"{key}: {_scalar(item)}")
        if "traceback" in data:
            lines.append("(re-run with --json for the full daemon traceback)")
    return "\n".join(lines)


def _plain_command_output(args, result) -> str | None:
    if args.json_out or args.compact:
        return None
    if (
        args.command == "hv"
        and getattr(args, "hv_command", None) in ("state", "stack")
        and isinstance(result, dict)
        and isinstance(result.get("value"), dict)
        and result["value"].get("cpus")
    ):
        return _render_hv_state(result["value"])
    if (
        args.command == "windows"
        and args.windows_command in ("run", "ps")
        and isinstance(result, dict)
        and isinstance(result.get("output"), str)
    ):
        return result["output"].replace("\r\n", "\n").replace("\r", "\n")
    if (
        args.command == "windows"
        and args.windows_command in (
            "recovery-run", "recovery-ps", "recovery-ping", "recovery-info",
        )
        and isinstance(result, dict)
    ):
        stdout = result.get("stdout", "")
        stderr = result.get("stderr", "")
        if isinstance(stdout, str) and isinstance(stderr, str):
            terminal = (
                f"\n[winpe exit={result.get('exit_code')} "
                f"reason={result.get('reason')} bytes={result.get('output_bytes')}]\n"
            )
            return (stdout + stderr + terminal).replace("\r\n", "\n").replace("\r", "\n")
    return None


def _log_line(event: dict, *, detailed=True) -> str | None:
    kind, data = event["kind"], event.get("data") or {}
    if kind == "m1n1.output":
        return f'[m1n1] {data.get("line", "")}' if detailed else None
    if kind == "uart.output":
        return f'[uart] {data.get("line", "")}' if detailed else None
    if kind == "build.progress":
        return f'[{data.get("component", "build")}] {data.get("message", "")}'
    if kind == "boot.started":
        return "[boot] m1n1 -> Mu"
    if kind == "boot.progress":
        return f'[boot] {data.get("message", data.get("stage", "progress"))}'
    if kind == "boot.recovery.started":
        return f'[boot] recovering paused guest ({data.get("reason", "unknown")})'
    if kind == "boot.recovery.hv-reboot":
        return "[boot] guest reboot accepted; waiting for resident m1n1"
    if kind == "boot.recovery.vdm":
        return "[boot] normal recovery failed; ABG is invoking integrated VDM recovery"
    if kind == "boot.recovery.vdm-warning":
        return f'[boot] VDM helper warning: {data.get("warning", "unknown")}'
    if kind == "boot.recovery.completed":
        return "[boot] recovery complete; resident m1n1 connected"
    if kind == "boot.recovery.failed":
        return "[boot] recovery failed"
    if kind == "windows.ready":
        return f'[windows] agent ready: {data.get("banner", "")}'
    if kind == "boot.outcome":
        return f'[boot] outcome: {data.get("outcome", "unknown")}'
    if kind == "boot.finished":
        return f'[boot] guest exited: {data.get("outcome", "unknown")}'
    if kind == "fault.diagnostics.started":
        return f'[fault] collecting {data.get("outcome")} evidence -> {data.get("path")}'
    if kind == "fault.classified":
        name = data.get("name")
        suffix = f" {name}" if name else ""
        detail = data.get("code") or data.get("detail") or "unknown"
        return f'[fault] {data.get("classification")}: {detail}{suffix}'
    if kind == "fault.diagnostics.item":
        state = "ok" if data.get("ok") else "failed"
        return f'[fault] {data.get("diagnostic")}: {state}'
    if kind == "fault.diagnostics.completed":
        return f'[fault] evidence complete: {data.get("path")}'
    if kind == "windows.shutdown.completed":
        return "[windows] clean shutdown completed"
    if kind == "windows.shutdown.requesting":
        return "[windows] requesting full shutdown"
    if kind == "windows.shutdown.requested":
        return "[windows] shutdown accepted; waiting for SYSTEM_OFF"
    if kind == "target.reset.unexpected":
        return "[fault] unexpected guest reset; preserving guest for diagnostics"
    if kind == "target.reboot.requested":
        return "[boot] rebooting to resident m1n1"
    if kind == "target.reboot.failed":
        return f'[boot] resident m1n1 recovery failed: {data.get("error", "unknown")}'
    if kind == "target.chainload.started":
        return "[boot] chainloading latest Aurora m1n1"
    if kind == "target.chainload.completed":
        return "[boot] latest Aurora m1n1 chainloaded"
    if kind == "target.chainload.failed":
        return f'[boot] m1n1 chainload failed: {data.get("error", "unknown")}'
    return None


#: Wall clock for progress stamps, set when the process starts so every
#: `[boot]`/`[mu]`/`[m1n1]` line says how long the run has taken.  Without this
#: the only way to answer "where does boot time actually go" was to correlate
#: events.jsonl by hand.
_STARTED = time.monotonic()


def _print_events(events: list[dict], *, detailed: bool) -> None:
    for event in events:
        if line := _log_line(event, detailed=detailed):
            print(f"[{time.monotonic() - _STARTED:6.1f}s] {line}", flush=True)


def _logs(client: Client, *, lines: int, stream: bool) -> None:
    result = client.request("system.logs", {"lines": lines, "kinds": list(LOG_KINDS)})
    _print_events(result["events"], detailed=True)
    after = result["latest"]
    while stream:
        result = client.request("system.events", {
            "after": after, "limit": 1000, "wait": 30, "kinds": list(LOG_KINDS),
        }, timeout=35)
        _print_events(result["events"], detailed=True)
        after = result["events"][-1]["id"] if len(result["events"]) == 1000 else result["latest"]


def _watch_boot(client: Client, *, after: int, stream: bool, ready_timeout: float) -> dict:
    ready = False
    deadline = time.monotonic() + ready_timeout
    while True:
        wait = 30 if ready else max(0.0, min(30.0, deadline - time.monotonic()))
        result = client.request("system.events", {
            "after": after, "limit": 1000, "wait": wait, "kinds": list(LOG_KINDS),
        }, timeout=wait + 5)
        _print_events(result["events"], detailed=stream)
        after = result["events"][-1]["id"] if len(result["events"]) == 1000 else result["latest"]
        status = client.request("boot.status")
        outcome = status.get("outcome")
        if outcome == "windows":
            if not stream:
                return status
            ready = True
        elif outcome:
            return status
        if status.get("state") == "finished":
            return status
        if not ready and time.monotonic() >= deadline:
            raise TimeoutError(f"Windows did not become ready within {ready_timeout:g}s")


def _boot_summary(launched: dict, status: dict) -> dict:
    prepared = launched.get("prepare") or {}
    mu = prepared.get("mu") or {}
    m1n1 = prepared.get("m1n1") or {}
    mu_artifact = mu.get("artifact") or {}
    m1n1_artifact = m1n1.get("artifact") or {}
    return {
        "outcome": status.get("outcome"),
        "state": status.get("state"),
        "profile": status.get("profile"),
        "detail": status.get("detail"),
        "log": status.get("log"),
        "artifacts": {
            "mu": {
                "reused": mu.get("reused"),
                "path": mu_artifact.get("path"),
                "sha256": mu_artifact.get("sha256"),
            },
            "m1n1": {
                "reused": m1n1.get("reused"),
                "path": m1n1_artifact.get("path"),
                "commit": m1n1_artifact.get("commit"),
            },
        },
    }


def _boot_exit_code(result: dict) -> int:
    return 0 if result.get("outcome") == "windows" else 2


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="abg",
        description="One managed interface to m1n1, Mu, VDM, and the Windows guest",
    )
    parser.add_argument("--config", type=Path)
    parser.add_argument("--no-autostart", action="store_true")
    # Structured plaintext is the default. Every command used to answer with
    # pretty-printed JSON, which is unreadable at a glance and enormous in a
    # terminal or an agent transcript -- an RpcError alone printed a full
    # embedded Python traceback as a JSON string. JSON is still available
    # verbatim for scripting.
    parser.add_argument(
        "--json", action="store_true", dest="json_out",
        help="emit JSON instead of structured plaintext",
    )
    parser.add_argument(
        "--compact", action="store_true",
        help="emit compact single-line JSON (implies --json)",
    )
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("status")
    logs = commands.add_parser("logs", help="tail or follow combined m1n1, Mu, and Windows logs")
    logs.add_argument("--lines", type=int, default=100)
    logs.add_argument("--stream", action="store_true")
    events = commands.add_parser("events", help="query or follow persisted service events")
    events.add_argument("--after", type=int, default=0)
    events.add_argument("--limit", type=int, default=1000)
    events.add_argument("--kind", action="append", default=[])
    events.add_argument("--follow", action="store_true")
    events.add_argument("--timeout", type=float, default=30.0, help="long-poll deadline per request")

    service = commands.add_parser("service")
    service_sub = service.add_subparsers(dest="service_command", required=True)
    service_sub.add_parser("start")
    service_sub.add_parser("stop")
    service_sub.add_parser("methods")
    service_sub.add_parser("install")
    service_sub.add_parser("uninstall")
    service_sub.add_parser("installed")

    m1n1 = commands.add_parser("m1n1")
    m1 = m1n1.add_subparsers(dest="m1n1_command", required=True)
    for name in ("status", "connect", "disconnect", "methods", "doctor", "artifact", "chainload"):
        m1.add_parser(name)
    m1build = m1.add_parser("build")
    m1build.add_argument("--jobs", type=int)
    m1build.add_argument("--no-init", action="store_true")
    m1build.add_argument("--validate-only", action="store_true")
    m1build.add_argument(
        "--force-build", action="store_true",
        help="rebuild even when the sealed artifact matches current source",
    )
    m1call = m1.add_parser("call"); _add_call_arguments(m1call)
    m1eval = m1.add_parser("eval"); m1eval.add_argument("code")
    read = m1.add_parser("read"); read.add_argument("address", type=_value); read.add_argument("size", type=_value)
    write = m1.add_parser("write"); write.add_argument("address", type=_value); write.add_argument("data", help="hex bytes")

    hv = commands.add_parser("hv")
    h = hv.add_subparsers(dest="hv_command", required=True)
    for name in ("status", "methods", "continue", "exit"):
        h.add_parser(name)
    hvcall = h.add_parser("call"); _add_call_arguments(hvcall)
    hveval = h.add_parser("eval"); hveval.add_argument("code"); hveval.add_argument("--timeout", type=float, default=120)
    h.add_parser("break")
    h.add_parser("reboot")
    bt = h.add_parser("stack"); bt.add_argument("--frame", type=_value)
    state = h.add_parser("state", help="capture all guest CPU states and symbolized backtraces")
    state.add_argument("--all", action="store_true", help="inspect every active guest CPU (the default)")
    state.add_argument("--symbols", action=argparse.BooleanOptionalAction, default=True)
    state.add_argument("--max-frames", type=int, default=16)
    state.add_argument("--timeout", type=float, default=180)
    gdb = h.add_parser("gdb")
    gdb_sub = gdb.add_subparsers(dest="gdb_command", required=True)
    gdb_start = gdb_sub.add_parser("start"); gdb_start.add_argument("--socket", default="/tmp/auroradbg-gdb.sock")
    gdb_sub.add_parser("stop")

    fb = commands.add_parser(
        "fb", help="capture the guest framebuffer to a PNG (default /tmp/abgfb.png)",
    )
    fb.add_argument("output", nargs="?", type=Path, default=Path("/tmp/abgfb.png"))
    fb.add_argument("--label", default="abg")
    fb.add_argument("--base", type=_value, default=None)
    fb.add_argument("--width", type=int, default=None)
    fb.add_argument("--height", type=int, default=None)
    fb.add_argument("--stride", type=int, default=None)
    fb.add_argument("--timeout", type=float, default=300)

    windows = commands.add_parser("windows")
    w = windows.add_subparsers(dest="windows_command", required=True)
    for name in ("status", "ping", "agent", "bluetooth", "diagnostics", "shutdown"):
        w.add_parser(name)
    agent_update = w.add_parser("agent-update", help="validate, atomically promote, and restart the supervised guest agent")
    agent_update.add_argument(
        "local", nargs="?", type=Path,
    )
    # auto prefers SSH when the guest is reachable and falls back to the
    # serial agent otherwise; serial is always available, including before
    # the guest has networking.
    ps = w.add_parser("ps"); ps.add_argument("powershell"); ps.add_argument("--slow", action="store_true")
    ps.add_argument("--transport", choices=("auto", "ssh", "serial"), default="auto")
    run = w.add_parser("run"); run.add_argument("command_line")
    run.add_argument("--transport", choices=("auto", "ssh", "serial"), default="auto")
    for recovery_name, command_help in (
        ("recovery-run", "authenticated bounded CMD command in recovery WinPE"),
        ("recovery-ps", "authenticated bounded PowerShell command in recovery WinPE"),
    ):
        recovery = w.add_parser(recovery_name, help=command_help)
        recovery.add_argument("command_line")
        recovery.add_argument("--key-file", type=Path, required=True)
        recovery.add_argument("--timeout", type=float, default=150)
    for recovery_name in ("recovery-ping", "recovery-info"):
        recovery = w.add_parser(recovery_name)
        recovery.add_argument("--key-file", type=Path, required=True)
        recovery.add_argument("--timeout", type=float, default=30)
    push = w.add_parser("push"); push.add_argument("local", type=Path); push.add_argument("remote")
    push.add_argument("--transport", choices=("auto", "ssh", "proxy", "serial"), default="auto")
    pull = w.add_parser("pull"); pull.add_argument("remote"); pull.add_argument("local", type=Path)
    pull.add_argument("--transport", choices=("auto", "ssh", "serial"), default="auto")
    debug = w.add_parser("debug")
    debug.add_argument("diagnostic")
    debug.add_argument("args", nargs="*", type=_value)
    debug.add_argument("--kw", action="append", default=[])
    debug.add_argument("--timeout", type=float, default=180)
    raw = w.add_parser("call")
    raw.add_argument("method"); raw.add_argument("args", nargs="*", type=_value)
    raw.add_argument("--kw", action="append", default=[]); raw.add_argument("--timeout", type=float, default=180)
    kd = w.add_parser("kd")
    kd_sub = kd.add_subparsers(dest="kd_command", required=True)
    kd_start = kd_sub.add_parser("start"); kd_start.add_argument("--host", default="127.0.0.1"); kd_start.add_argument("--port", type=int, default=50000)
    kd_sub.add_parser("stop"); kd_sub.add_parser("status")
    kd_decode = kd_sub.add_parser("decode"); kd_decode.add_argument("capture", nargs="?", type=Path)

    windbg = commands.add_parser(
        "windbg",
        help="run headless WinDbg/DbgEng in a Windows QEMU debugger VM",
    )
    wb = windbg.add_subparsers(dest="windbg_command", required=True)
    wb_start = wb.add_parser("start")
    wb_start.add_argument("--target", choices=("mac", "qemu"), default="mac")
    wb_start.add_argument("--debugger-disk", type=Path, required=True)
    wb_start.add_argument("--debugger-firmware", type=Path, required=True)
    wb_start.add_argument("--target-disk", type=Path)
    wb_start.add_argument("--target-firmware", type=Path)
    wb_start.add_argument("--qemu")
    wb_start.add_argument("--target-qemu")
    wb_start.add_argument("--accel", choices=("hvf", "tcg"), default="hvf")
    wb_start.add_argument(
        "--kernel-irqchip", choices=("auto", "on", "off"), default="auto",
        help="HVF GIC setting; auto uses off for the patched Asahi QEMU build",
    )
    wb_start.add_argument("--memory", default="4G", help="memory for both VMs unless overridden")
    wb_start.add_argument("--target-memory")
    wb_start.add_argument("--smp", type=int, default=2, help="CPUs for both VMs unless overridden")
    wb_start.add_argument("--target-smp", type=int)
    wb_start.add_argument("--kd-port", type=int, default=50000)
    wb_start.add_argument("--control-port", type=int, default=50001)
    wb_start.add_argument("--guest-control-port", type=int, default=5959)
    wb_start.add_argument(
        "--control-transport", choices=("serial", "tcp"), default="tcp",
        help="debugger-agent control path; TCP is the normal Windows virt path",
    )
    wb_start.add_argument("--control-socket", type=Path)
    wb_start.add_argument("--target-socket", type=Path)
    wb_start.add_argument("--symbols")
    wb_start.add_argument("--agent-timeout", type=float, default=180)
    wb_start.add_argument("--qemu-arg", action="append", default=[])
    wb.add_parser("status")
    wb.add_parser("stop")
    wb_exec = wb.add_parser("exec", help="send one command to the live debugger")
    wb_exec.add_argument("command")
    wb_exec.add_argument("--timeout", type=float, default=120)
    wb.add_parser("break", help="break into the target")
    wb.add_parser("continue", help="continue the target")
    wb_events = wb.add_parser("events", help="show debugger output events")
    wb_events.add_argument("--limit", type=int, default=100)
    wb_events.add_argument("--wait", type=float, default=0)

    usb4 = commands.add_parser(
        "usb4",
        help="bounded USB4/Type5 ACIO phase ladder for a Type-C port "
             "(never commits the PIPE mux)",
    )
    u4 = usb4.add_subparsers(dest="usb4_command", required=True)
    u4.add_parser("preflight", help="strictly read-only pre-power sample; mutates nothing")
    u4_status = u4.add_parser("status", help="bounded phase/error telemetry snapshot")
    u4_status.add_argument("--port", type=int, default=1)
    u4_abort = u4.add_parser(
        "abort",
        help="rings stopped -> DART unmapped -> Fact(0) -> ACIO powered down -> PHY on DUMMY",
    )
    u4_abort.add_argument("--port", type=int, default=1)
    u4_ladder = u4.add_parser(
        "ladder",
        help="walk the ladder to a named bounded stop; stops before PIPE commit",
    )
    u4_ladder.add_argument("--port", type=int, default=1)
    u4_ladder.add_argument(
        "--stop", default="preflight", choices=_USB4_STOPS,
        help="deepest stop to reach (ordered); default is the read-only preflight",
    )
    # An ASSERTION, not the source of truth. Default None means "no assertion":
    # the ladder measures the CD3217 and uses what it measures. `store_true`
    # defaulting to False was a guessed orientation wearing a default's
    # clothing, and guessed orientation is on this port's do-not-revive list.
    u4_ladder.add_argument(
        "--flipped", action=argparse.BooleanOptionalAction, default=None,
        help="assert the cable orientation; omit to use the MEASURED CD3217 "
             "orientation. A contradiction between this and the measurement "
             "is refused, never silently resolved",
    )
    # Same shape as --flipped: TBT-vs-native-USB4 is a MEASURED property of the
    # negotiated contract (DATA_STATUS bit 16 vs bit 23), and m1n1 turns this
    # value straight into ATCPHY_MODE_TBT vs ATCPHY_MODE_USB4. A `store_true`
    # default silently asserted "this link is not Thunderbolt".
    u4_ladder.add_argument(
        "--thunderbolt", action=argparse.BooleanOptionalAction, default=None,
        help="assert the negotiated transport; omit to use the MEASURED "
             "CD3217 contract. A contradiction with the measurement is "
             "refused, never silently resolved",
    )

    vdm = commands.add_parser("vdm")
    v = vdm.add_subparsers(dest="vdm_command", required=True)
    v.add_parser("status"); v.add_parser("probe")
    v.add_parser("reboot")

    mu = commands.add_parser("mu")
    m = mu.add_subparsers(dest="mu_command", required=True)
    m.add_parser("profiles"); m.add_parser("doctor")
    build = m.add_parser("build"); _add_feature_flags(build)
    build.add_argument(
        "--force-build", action="store_true",
        help="rebuild even when the sealed artifact matches current source",
    )

    boot = commands.add_parser("boot")
    b = boot.add_subparsers(dest="boot_command", required=True)
    b.add_parser("profiles"); b.add_parser("status")
    wait_boot = b.add_parser("wait"); wait_boot.add_argument("--timeout", type=float, default=600)
    validate = b.add_parser("validate"); _add_feature_flags(validate, boot=True); _add_artifact_flags(validate)
    prepare = b.add_parser("prepare"); _add_feature_flags(prepare, boot=True); _add_artifact_flags(prepare)
    prepare.add_argument("--jobs", type=int)
    prepare.add_argument("--force-build", action="store_true", help="rebuild Mu and m1n1 even when source is unchanged")
    start = b.add_parser("start"); _add_feature_flags(start, boot=True); _add_artifact_flags(start)
    run_boot = b.add_parser("run"); _add_feature_flags(run_boot, boot=True); _add_artifact_flags(run_boot)
    run_boot.add_argument("--jobs", type=int)
    run_boot.add_argument("--force-build", action="store_true", help="rebuild Mu and m1n1 even when source is unchanged")
    windows_boot = b.add_parser("windows", help="build, boot, and wait for Windows or a fault")
    _add_feature_flags(windows_boot, boot=True)
    _add_artifact_flags(windows_boot)
    windows_boot.add_argument("--jobs", type=int)
    windows_boot.add_argument("--force-build", action="store_true", help="rebuild Mu and m1n1 even when source is unchanged")
    windows_boot.add_argument("--timeout", type=float, default=900)
    windows_boot.add_argument("--stream", action="store_true", help="stream combined logs until the guest exits, resets, or faults")
    tail = b.add_parser("tail"); tail.add_argument("--lines", type=int, default=80)
    return parser


def execute(args, client: Client):
    if args.command == "status": return client.request("system.status", timeout=3)
    if args.command == "fb": return _capture_framebuffer(args, client)
    if args.command == "logs":
        _logs(client, lines=args.lines, stream=args.stream)
        return None
    if args.command == "events":
        return client.request("system.events", {
            "after": args.after, "limit": args.limit,
            "wait": args.timeout if args.follow else 0, "kinds": args.kind,
        }, timeout=args.timeout + 5)
    if args.command == "service":
        if args.service_command == "start": return client.request("system.status", timeout=3)
        if args.service_command == "stop": return client.request("system.shutdown")
        return client.request("system.methods")
    if args.command == "m1n1":
        name = args.m1n1_command
        if name in ("status", "connect", "disconnect", "methods", "doctor", "artifact", "chainload"):
            return client.request(f"m1n1.{name}")
        if name == "build":
            return client.request("m1n1.build", {
                "jobs": args.jobs,
                "initialize": not args.no_init,
                "validate_only": args.validate_only,
                "force_build": args.force_build,
            }, timeout=7200)
        if name == "call":
            if args.scope not in ("iface", "p", "u"):
                raise ValueError("direct m1n1 scopes are iface, p, and u")
            return client.request("m1n1.call", {"scope": args.scope, "method": args.method, "args": args.args, "kwargs": _kwargs(args.kw)})
        if name == "eval": return client.request("m1n1.eval", {"code": args.code})
        if name == "read": return client.request("m1n1.call", {"scope": "iface", "method": "readmem", "args": [args.address, args.size]})
        if name == "write":
            data = bytes.fromhex(args.data.replace(" ", ""))
            import base64
            return client.request("m1n1.call", {"scope": "iface", "method": "writemem", "args": [args.address, {"type": "bytes", "base64": base64.b64encode(data).decode()}]})
    if args.command == "hv":
        name = args.hv_command
        if name in ("status", "methods", "continue", "exit"):
            return client.request(f"hv.{name}", timeout=3 if name == "status" else 30)
        if name == "break": return client.request("hv.pause")
        if name == "reboot": return client.request("hv.reboot")
        if name == "stack": return client.request("hv.call", {"scope": "hv", "method": "bt", "args": [] if args.frame is None else [args.frame]})
        if name == "state":
            return client.request("hv.call", {
                "scope": "debug",
                "method": "win_cpu_states",
                "args": [args.symbols, args.max_frames],
                "timeout": args.timeout,
            }, timeout=args.timeout)
        if name == "call": return client.request("hv.call", {"scope": args.scope, "method": args.method, "args": args.args, "kwargs": _kwargs(args.kw), "timeout": args.timeout})
        if name == "eval": return client.request("hv.eval", {"code": args.code, "timeout": args.timeout})
        if name == "gdb":
            if args.gdb_command == "start": return client.request("hv.call", {"scope": "hv", "method": "gdbserver", "args": [args.socket]})
            return client.request("hv.call", {"scope": "hv", "method": "shutdown_gdbserver"})
    if args.command == "windows":
        name = args.windows_command
        if name in ("status", "ping", "agent", "bluetooth", "diagnostics"):
            return client.request(f"windows.{name}")
        if name == "shutdown":
            return _request_with_lifecycle_progress(
                client, "windows.shutdown", {}, timeout=420,
            )
        if name == "agent-update":
            return client.request(
                "windows.agent.update",
                {"local": str(args.local.expanduser().resolve()) if args.local else None},
                timeout=900,
            )
        if name == "ps":
            return client.request("windows.ps", {
                "command": args.powershell, "slow": args.slow,
                "transport": args.transport,
            })
        if name == "run":
            return client.request("windows.run", {
                "command": args.command_line, "transport": args.transport,
            })
        if name.startswith("recovery-"):
            recovery_method = name.removeprefix("recovery-")
            params = {
                "key_file": str(args.key_file.expanduser().resolve()),
                "timeout": args.timeout,
            }
            if recovery_method in ("run", "ps"):
                params["command"] = args.command_line
            return client.request(
                f"windows.recovery.{recovery_method}", params,
                timeout=args.timeout + 20,
            )
        if name == "push": return client.request("windows.push", {"local": str(args.local), "remote": args.remote, "transport": args.transport}, timeout=3600)
        if name == "pull": return client.request("windows.pull", {"remote": args.remote, "local": str(args.local), "transport": args.transport}, timeout=3600)
        if name == "debug":
            return client.request("windows.debug", {"name": args.diagnostic, "args": args.args, "kwargs": _kwargs(args.kw), "timeout": args.timeout})
        if name == "call": return client.request("hv.call", {"scope": "debug", "method": args.method, "args": args.args, "kwargs": _kwargs(args.kw), "timeout": args.timeout})
        if name == "kd":
            if args.kd_command == "start":
                params = {"host": args.host, "port": args.port}
            elif args.kd_command == "decode":
                params = {"path": str(args.capture) if args.capture else None}
            else:
                params = {}
            return client.request(f"windows.kd.{args.kd_command}", params)
    if args.command == "windbg":
        name = args.windbg_command
        if name == "start":
            return client.request("windbg.start", {
                "target": args.target,
                "debugger_disk": str(args.debugger_disk),
                "debugger_firmware": str(args.debugger_firmware),
                "target_disk": str(args.target_disk) if args.target_disk else None,
                "target_firmware": str(args.target_firmware) if args.target_firmware else None,
                "qemu": args.qemu,
                "target_qemu": args.target_qemu,
                "accel": args.accel,
                "kernel_irqchip": args.kernel_irqchip,
                "memory": args.memory,
                "target_memory": args.target_memory,
                "smp": args.smp,
                "target_smp": args.target_smp,
                "kd_port": args.kd_port,
                "control_port": args.control_port,
                "guest_control_port": args.guest_control_port,
                "control_transport": args.control_transport,
                "control_socket": str(args.control_socket) if args.control_socket else None,
                "target_socket": str(args.target_socket) if args.target_socket else None,
                "symbols": args.symbols,
                "agent_timeout": args.agent_timeout,
                "qemu_args": args.qemu_arg,
            }, timeout=args.agent_timeout + 30)
        if name in ("status", "stop", "break", "continue"):
            return client.request(f"windbg.{name}")
        if name == "exec":
            return client.request("windbg.exec", {"command": args.command, "timeout": args.timeout}, timeout=args.timeout + 10)
        if name == "events":
            return client.request("windbg.events", {"limit": args.limit, "wait": args.wait}, timeout=args.wait + 10)
    if args.command == "usb4":
        name = args.usb4_command
        if name == "preflight":
            return client.request("usb4.preflight", {}, timeout=120)
        if name == "status":
            return client.request("usb4.status", {"port": args.port})
        if name == "abort":
            return client.request("usb4.abort", {"port": args.port}, timeout=120)
        if name == "ladder":
            return client.request("usb4.ladder", {
                "port": args.port,
                "stop": args.stop,
                "flipped": args.flipped,
                "thunderbolt": args.thunderbolt,
            }, timeout=300)
    if args.command == "vdm":
        if args.vdm_command == "status": return client.request("vdm.status")
        if args.vdm_command == "probe": return client.request("vdm.request", {"command": "nop"})
        return client.request("vdm.request", {"command": "reboot"})
    if args.command == "mu":
        if args.mu_command in ("profiles", "doctor"): return client.request(f"mu.{args.mu_command}")
        return _request_with_progress(
            client, "mu.build",
            {
                "profile": args.profile,
                "ans": not args.no_ans,
                "wireless": not args.no_wireless,
                "xhc2": not args.no_xhc2,
                "force_build": args.force_build,
            },
            timeout=7200,
        )
    if args.command == "boot":
        if args.boot_command in ("profiles", "status"):
            return client.request(f"boot.{args.boot_command}", timeout=3)
        if args.boot_command == "wait": return client.request("boot.wait", {"timeout": args.timeout}, timeout=args.timeout + 5)
        if args.boot_command == "tail":
            return client.request("boot.tail", {"lines": args.lines}, timeout=3)
        features = {
            "profile": args.profile,
            "ans": not args.no_ans,
            "wireless": not args.no_wireless,
            "xhc2": not args.no_xhc2,
            # A hidden XHC2 can never consume a right-port PIPE handoff.
            # Derive this rather than requiring the operator to remember two
            # independent opt-outs: phase-1 left USB3 must only arm port 1.
            "usb3_right": not args.no_xhc2 and not args.no_usb3_right,
            "usb3_left": args.usb3_left,
            "usb4_left": getattr(args, "usb4_left", False),
            "gpu_initdata": args.gpu_initdata,
            "skip_first_reboot": getattr(args, "skip_first_reboot", False),
            "m1n1_artifacts": (
                str(args.m1n1_artifacts) if args.m1n1_artifacts else None
            ),
            "mu_artifacts": str(args.mu_artifacts) if args.mu_artifacts else None,
            "winpe_image": (
                str(args.winpe_image) if args.winpe_image else None
            ),
            "winpe_image_sha256": args.winpe_image_sha256,
        }
        if args.boot_command == "validate": return client.request("boot.validate", features, timeout=600)
        if args.boot_command == "prepare":
            return _request_with_progress(
                client, "boot.prepare",
                {**features, "jobs": args.jobs, "force_build": args.force_build},
                timeout=9000,
            )
        if args.boot_command == "start":
            return client.request("boot.start", features, timeout=45)
        if args.boot_command == "run":
            return _request_with_progress(
                client, "boot.run",
                {
                    **features, "jobs": args.jobs,
                    "force_build": args.force_build,
                },
                timeout=9000,
            )
        if args.boot_command == "windows":
            launched, cursor = _request_with_progress(client, "boot.run", {
                **features, "jobs": args.jobs,
                "force_build": args.force_build,
            }, timeout=9000, return_cursor=True)
            outcome = _watch_boot(
                client, after=cursor, stream=args.stream, ready_timeout=args.timeout
            )
            return _boot_summary(launched, outcome)
        raise AssertionError(f"unhandled boot command: {args.boot_command}")
    raise AssertionError("unhandled command")


def main(argv=None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        config = Config.load(args.config)
        if args.command == "service" and args.service_command in ("install", "uninstall", "installed"):
            installer = ServiceInstaller(config)
            if args.service_command == "install":
                result = installer.install(args.config)
            elif args.service_command == "uninstall":
                result = installer.uninstall()
            else:
                result = installer.status()
        else:
            client = Client(config, autostart=not args.no_autostart)
            if args.command == "logs":
                _logs(client, lines=args.lines, stream=args.stream)
                return 0
            if args.command == "events" and args.follow:
                after = args.after
                while True:
                    result = client.request("system.events", {
                        "after": after, "limit": args.limit,
                        "wait": args.timeout, "kinds": args.kind,
                    }, timeout=args.timeout + 5)
                    for event in result["events"]:
                        print(json.dumps(event, separators=(",", ":"), ensure_ascii=False), flush=True)
                        after = max(after, event["id"])
                return 0
            result = execute(args, client)
        plain = _plain_command_output(args, result)
        if plain is not None:
            print(plain, end="" if plain.endswith("\n") else "\n")
        elif args.json_out or args.compact:
            print(json.dumps(
                result, indent=None if args.compact else 2,
                sort_keys=bool(args.compact), ensure_ascii=False,
            ))
        elif result is not None:
            print("\n".join(_render_plain(result)))
        if args.command == "boot" and args.boot_command in ("wait", "windows"):
            return _boot_exit_code(result)
        return 0
    except KeyboardInterrupt:
        # Streaming commands are routinely stopped by operators and agents.
        # Treat Ctrl-C as a clean local cancellation instead of dumping a
        # Python traceback that can be mistaken for a target-side fault.
        return 130
    except (AuroraDbgError, OSError, EOFError, ValueError, KeyError, RuntimeError) as exc:
        if args.json_out or args.compact:
            detail = {"error": type(exc).__name__, "message": str(exc)}
            if isinstance(exc, RpcError) and exc.data:
                detail["data"] = exc.data
            print(json.dumps(detail, indent=2, ensure_ascii=False), file=sys.stderr)
        else:
            print(_render_error(exc), file=sys.stderr)
        return 1
