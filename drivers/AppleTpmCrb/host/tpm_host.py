# SPDX-License-Identifier: MIT
"""Host side of the emulated TPM 2.0 CRB: NV store, engines and wire checks.

m1n1's EL2 CRB device (src/hv_tpm.c) validates each guest command's wire
header and raises one HV_TPM proxy event per command. Its proxy client
(proxyclient/m1n1/hv/tpm.py) imports this module and calls:

    profile = TpmProfile(path).open(create=...)   # loud on bad state
    engine = SwtpmEngine(profile.dir); engine.start()
    probe(engine)                                # before guest Startup
    engine.send(command_bytes) -> response_bytes
    engine.stop(); profile.close()

or attaches a caller-managed MssimEngine for the Microsoft TPM 2.0 simulator
(ms-tpm-20-ref). The transport only carries bytes. The constants, rules and
golden frames below mirror drivers/AppleTpmCrb/AppleTpmCrbCore.{h,c}, which
is the shared contract with m1n1 and Project Mu.

Fail closed: a missing binary, a corrupt or unsealed NV store, a broken
socket or a malformed answer raises. TpmHostDevice.execute() turns any
exception into a declined event, and the EL2 device answers the guest with a
well-formed TPM_RC_FAILURE -- a TPM that failed, never one that lied.

Only the Python standard library is used; the protocol is raw TPM command and
response bytes.
"""

from __future__ import annotations

import errno
import hashlib
import json
import os
import shutil
import socket
import struct
import subprocess
import tempfile
import time
from pathlib import Path

try:
    import fcntl
except ImportError:  # pragma: no cover - non-POSIX host
    fcntl = None

__all__ = [
    "TPM_RSP_HEADER_LEN",
    "TPM_DATA_SIZE",
    "TPM_ST_NO_SESSIONS",
    "TPM_ST_SESSIONS",
    "TPM_RC_SUCCESS",
    "TPM_RC_INITIALIZE",
    "TPM_RC_FAILURE",
    "TPM2_CC_GET_CAPABILITY",
    "TPM_CAP_TPM_PROPERTIES",
    "TPM_PT_MANUFACTURER",
    "TpmHostError",
    "TpmProfileError",
    "TpmResponseError",
    "TpmTransportError",
    "TpmProfile",
    "SwtpmEngine",
    "MssimEngine",
    "parse_response",
    "failure_response",
    "probe_command",
    "probe",
]

# --- Wire contract (mirrors AppleTpmCrbCore.h; pinned by the contract test) ---

TPM_RSP_HEADER_LEN = 10
TPM_DATA_SIZE = 0xF80  # 0x1000 locality page - 0x80 data buffer offset

TPM_ST_NO_SESSIONS = 0x8001
TPM_ST_SESSIONS = 0x8002

TPM_RC_SUCCESS = 0x00000000
TPM_RC_INITIALIZE = 0x00000100
TPM_RC_FAILURE = 0x00000101

TPM2_CC_GET_CAPABILITY = 0x0000017A
TPM_CAP_TPM_PROPERTIES = 0x00000006
TPM_PT_MANUFACTURER = 0x00000105
_TPM_PROBE_LEN = 22

# --- swtpm profile layout ---

PROFILE_FORMAT = 1
PROFILE_ENGINE = "swtpm"
PROFILE_METADATA_NAME = "aurora-tpm-profile.json"
# Exclusive per-profile lock, held with flock() while the profile is open.
# The file is never sealed, hashed or removed: unlinking a lock file would
# let a second process lock a fresh inode while the first one still runs.
PROFILE_LOCK_NAME = "aurora-tpm-profile.lock"
SWTPM_PERMALL = "tpm2-00.permall"
SWTPM_TPM12_PERMALL = "tpm-00.permall"

# Sanity bounds on the NV store size. Integrity comes from the sha256 the
# profile seals on close; these bounds only catch an empty, truncated or
# absurd file before hashing it.
MIN_PERMALL_SIZE = 128
MAX_PERMALL_SIZE = 16 * 1024 * 1024

# --- swtpm control channel (include/swtpm/tpm_ioctl.h, socket flavour) ---
# All messages are big-endian. Request: command code (u32) + optional
# payload. Response: TPM result (u32, 0 = success) + optional payload.
SWTPM_CMD_INIT = 0x02
SWTPM_CMD_SHUTDOWN = 0x03

# --- ms-tpm-20-ref simulator protocol (TPM_SEND_COMMAND exchange) ---

MSSIM_TPM_SEND_COMMAND = 8
MSSIM_TPM_SESSION_END = 20


class TpmHostError(RuntimeError):
    """Base class for every host transport failure."""


class TpmProfileError(TpmHostError):
    """The NV store or the profile directory cannot be used as it is."""


class TpmResponseError(TpmHostError):
    """A TPM frame is malformed or carries an unusable response code."""


class TpmTransportError(TpmHostError):
    """The engine could not be started, reached or stopped."""


def _be32(data, offset=0):
    return struct.unpack_from(">I", data, offset)[0]


def _as_bytes(data, what):
    if not isinstance(data, (bytes, bytearray, memoryview)):
        raise TypeError("%s must be bytes-like, not %s" % (what, type(data).__name__))
    return bytes(data)


def parse_response(rsp):
    """Validate a raw TPM 2.0 response frame and return it as bytes.

    Mirrors ntasi_tpm_rsp_frame_check(): the response is only acceptable if
    10 <= len <= TPM_DATA_SIZE, the tag is 0x8001 (NO_SESSIONS) or 0x8002
    (SESSIONS), and the header's size field equals the byte count EXACTLY.
    A mismatch means the transport lost or invented bytes, and there is no
    safe way to guess which. Raises TpmResponseError on any violation.
    """
    rsp = _as_bytes(rsp, "TPM response")
    if len(rsp) < TPM_RSP_HEADER_LEN or len(rsp) > TPM_DATA_SIZE:
        raise TpmResponseError(
            "TPM response length %d is outside %d..%d"
            % (len(rsp), TPM_RSP_HEADER_LEN, TPM_DATA_SIZE))
    tag = struct.unpack_from(">H", rsp, 0)[0]
    if tag not in (TPM_ST_NO_SESSIONS, TPM_ST_SESSIONS):
        raise TpmResponseError("TPM response tag 0x%04x is not a TPM 2.0 tag" % tag)
    declared = _be32(rsp, 2)
    if declared != len(rsp):
        raise TpmResponseError(
            "TPM response header declares %d bytes but %d were received"
            % (declared, len(rsp)))
    return rsp


def failure_response():
    """The well-formed TPM_RC_FAILURE frame (mirrors ntasi_tpm_failure_frame)."""
    return struct.pack(">HII", TPM_ST_NO_SESSIONS, TPM_RSP_HEADER_LEN,
                       TPM_RC_FAILURE)


def probe_command():
    """TPM2_GetCapability(TPM_CAP_TPM_PROPERTIES, TPM_PT_MANUFACTURER, 1)."""
    return struct.pack(">HIIIII", TPM_ST_NO_SESSIONS, _TPM_PROBE_LEN,
                       TPM2_CC_GET_CAPABILITY, TPM_CAP_TPM_PROPERTIES,
                       TPM_PT_MANUFACTURER, 1)


def probe(engine):
    """Prove that `engine` parses TPM 2.0 commands before the guest does.

    Sends TPM2_GetCapability, which is legal before TPM2_Startup() and does
    not consume the guest's own Startup transition. The answer must pass
    parse_response() and carry either success or TPM_RC_INITIALIZE (a live
    engine that simply has not been started yet). Anything else -- a dead
    socket, garbage, an error code -- raises, and the caller must not attach
    a TPM at all.
    """
    rsp = parse_response(engine.send(probe_command()))
    rc = _be32(rsp, 6)
    if rc not in (TPM_RC_SUCCESS, TPM_RC_INITIALIZE):
        raise TpmResponseError(
            "TPM2_GetCapability probe was refused: rc=0x%08x" % rc)
    return rsp


# --- NV store profile ------------------------------------------------------

def _write_metadata(directory, metadata):
    target = directory / PROFILE_METADATA_NAME
    temporary = directory / (PROFILE_METADATA_NAME + ".tmp")
    fd = os.open(str(temporary),
                 os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as handle:
            json.dump(metadata, handle, sort_keys=True)
            handle.write("\n")
            handle.flush()
            os.fsync(handle.fileno())
        os.replace(str(temporary), str(target))
    except Exception:
        try:
            os.unlink(str(temporary))
        except OSError:
            pass
        raise


def _read_metadata(directory):
    path = directory / PROFILE_METADATA_NAME
    if not path.is_file():
        raise TpmProfileError(
            "%s is not a TPM profile: %s is missing" % (directory, path.name))
    try:
        metadata = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        raise TpmProfileError(
            "TPM profile %s has unreadable metadata: %s" % (directory, exc))
    if not isinstance(metadata, dict):
        raise TpmProfileError(
            "TPM profile %s metadata is not a JSON object" % directory)
    if metadata.get("format") != PROFILE_FORMAT:
        raise TpmProfileError(
            "TPM profile %s has format %r; this build speaks format %d"
            % (directory, metadata.get("format"), PROFILE_FORMAT))
    if metadata.get("engine") != PROFILE_ENGINE:
        raise TpmProfileError(
            "TPM profile %s was created for engine %r, not %r "
            "(profile/engine mismatch)" % (directory, metadata.get("engine"),
                                           PROFILE_ENGINE))
    if metadata.get("tpm_version") != 2:
        raise TpmProfileError(
            "TPM profile %s is for TPM version %r, not TPM 2.0 "
            "(profile/engine mismatch)"
            % (directory, metadata.get("tpm_version")))
    return metadata


def _hash_permall(permall):
    try:
        info = permall.stat()
    except OSError as exc:
        raise TpmProfileError("cannot stat %s: %s" % (permall, exc))
    if info.st_size < MIN_PERMALL_SIZE:
        raise TpmProfileError(
            "NV store %s is %d bytes, smaller than any swtpm TPM 2.0 state "
            "(%d bytes minimum): empty or corrupt" % (permall, info.st_size,
                                                       MIN_PERMALL_SIZE))
    if info.st_size > MAX_PERMALL_SIZE:
        raise TpmProfileError(
            "NV store %s is %d bytes, above the %d-byte sanity bound: not an "
            "swtpm TPM 2.0 state" % (permall, info.st_size, MAX_PERMALL_SIZE))
    digest = hashlib.sha256(permall.read_bytes()).hexdigest()
    return info.st_size, digest


class TpmProfile:
    """The persistent swtpm NV store, validated before an engine sees it.

    A profile directory holds:
      - aurora-tpm-profile.json: format, engine and the sealed NV store
        digest;
      - tpm2-00.permall: swtpm's TPM 2.0 permanent state, written by swtpm
        and sealed by close().

    open(create=False) verifies the directory, the metadata and (when
    present) the NV store's size and sha256 against the sealed record. Any
    disagreement raises TpmProfileError: a TPM that silently forgot its state
    would cost a BitLocker recovery prompt with no diagnostic pointing here.

    open(create=True) makes a fresh profile only in a missing or empty
    directory (a leftover lock file does not count as state). It never
    replaces existing state, and callers never fall back to it: the argument
    has to be passed explicitly.

    An exclusive flock() on aurora-tpm-profile.lock is held from open()
    until close(), so two engines can never share one profile directory. A
    second open raises TpmProfileError; a crashed process releases the lock
    automatically because the kernel closes its file descriptors.
    """

    def __init__(self, path):
        if path is None or str(path) == "":
            raise ValueError("a TPM profile needs a directory path")
        self.path = Path(path).expanduser()
        self.dir = None
        self._lock_fd = None

    def open(self, create=False):
        """Validate (or explicitly create) the profile. Returns self."""
        if self.dir is not None:
            raise TpmProfileError("TPM profile %s is already open" % self.path)

        if not self.path.exists():
            if not create:
                raise TpmProfileError(
                    "no TPM profile at %s: the directory does not exist "
                    "(pass create=True to make a fresh one)" % self.path)
            self.path.mkdir(parents=True)

        if not self.path.is_dir():
            raise TpmProfileError("%s is not a directory" % self.path)

        self._acquire_lock()
        try:
            if create:
                entries = sorted(entry.name for entry in self.path.iterdir()
                                 if entry.name != PROFILE_LOCK_NAME)
                if entries:
                    raise TpmProfileError(
                        "%s already contains %s: refusing to create a fresh "
                        "TPM profile over existing state (open it with "
                        "create=False, or choose an empty directory)"
                        % (self.path, entries[0]))
                metadata = {
                    "engine": PROFILE_ENGINE,
                    "format": PROFILE_FORMAT,
                    "permall_sha256": None,
                    "permall_size": None,
                    "tpm_version": 2,
                }
                _write_metadata(self.path, metadata)
            else:
                metadata = _read_metadata(self.path)
                self._validate_state(metadata)
        except BaseException:
            self._release_lock()
            raise

        self.dir = str(self.path)
        return self

    def _acquire_lock(self):
        if fcntl is None:
            raise TpmProfileError(
                "TPM profile %s cannot be locked: fcntl.flock is not "
                "available on this host" % self.path)
        lock_path = self.path / PROFILE_LOCK_NAME
        try:
            fd = os.open(str(lock_path), os.O_RDWR | os.O_CREAT, 0o600)
        except OSError as exc:
            raise TpmProfileError(
                "cannot open TPM profile lock %s: %s" % (lock_path, exc))
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError as exc:
            os.close(fd)
            if exc.errno in (errno.EACCES, errno.EAGAIN):
                raise TpmProfileError(
                    "TPM profile %s is already in use: another engine holds "
                    "the exclusive lock on %s (close that profile first)"
                    % (self.path, lock_path.name)) from exc
            raise TpmProfileError(
                "cannot lock TPM profile %s: %s" % (self.path, exc)) from exc
        self._lock_fd = fd

    def _release_lock(self):
        fd = self._lock_fd
        self._lock_fd = None
        if fd is None:
            return
        try:
            fcntl.flock(fd, fcntl.LOCK_UN)
        except OSError:
            pass
        finally:
            os.close(fd)

    def close(self):
        """Seal the NV store's current digest after the engine stopped."""
        if self.dir is None:
            return
        try:
            metadata = _read_metadata(self.path)
            permall = self.path / SWTPM_PERMALL
            if permall.exists():
                if not permall.is_file():
                    raise TpmProfileError(
                        "NV store %s is not a regular file" % permall)
                size, digest = _hash_permall(permall)
                metadata["permall_size"] = size
                metadata["permall_sha256"] = digest
                _write_metadata(self.path, metadata)
            elif metadata.get("permall_sha256") is not None:
                raise TpmProfileError(
                    "sealed NV store %s disappeared before the profile was "
                    "closed" % permall)
        finally:
            self.dir = None
            self._release_lock()

    def _validate_state(self, metadata):
        legacy = self.path / SWTPM_TPM12_PERMALL
        if legacy.exists():
            raise TpmProfileError(
                "TPM profile %s holds %s, a TPM 1.2 swtpm state file: this "
                "profile is for a TPM 2.0 swtpm engine (profile/engine "
                "mismatch)" % (self.path, legacy.name))

        permall = self.path / SWTPM_PERMALL
        recorded_sha = metadata.get("permall_sha256")
        recorded_size = metadata.get("permall_size")

        if not permall.exists():
            if recorded_sha is not None:
                raise TpmProfileError(
                    "TPM profile %s sealed NV store %s but the file is "
                    "missing" % (self.path, permall.name))
            return

        if not permall.is_file():
            raise TpmProfileError("NV store %s is not a regular file" % permall)
        size, digest = _hash_permall(permall)
        if recorded_sha is None:
            raise TpmProfileError(
                "TPM profile %s contains %s but never sealed it: the previous "
                "engine did not shut down cleanly, or the directory was "
                "modified outside a session" % (self.path, permall.name))
        if recorded_size != size or recorded_sha != digest:
            raise TpmProfileError(
                "TPM profile %s NV store integrity mismatch: %s is %d bytes "
                "sha256 %s, sealed record says %r bytes sha256 %s (corrupt or "
                "modified outside a sealed session)"
                % (self.path, permall.name, size, digest, recorded_size,
                   recorded_sha))


# --- Engine transports -----------------------------------------------------

def _read_exact(sock, count, what):
    data = bytearray()
    while len(data) < count:
        try:
            chunk = sock.recv(count - len(data))
        except OSError as exc:
            raise TpmTransportError("%s read failed: %s" % (what, exc))
        if not chunk:
            raise TpmTransportError(
                "%s closed the connection after %d of %d bytes"
                % (what, len(data), count))
        data.extend(chunk)
    return bytes(data)


def _free_ports(count):
    sockets = []
    try:
        for _ in range(count):
            sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            sock.bind(("127.0.0.1", 0))
            sockets.append(sock)
        return [sock.getsockname()[1] for sock in sockets]
    finally:
        for sock in sockets:
            sock.close()


class SwtpmEngine:
    """One swtpm TPM 2.0 engine bound to a profile directory.

    start() launches `swtpm socket --tpm2` on two loopback TCP ports, drives
    the control channel (CMD_INIT, later CMD_SHUTDOWN) and connects the data
    channel. send() writes one raw TPM command and reads one raw response.
    stop() shuts the TPM down through the control channel and terminates the
    process. Every failure raises TpmTransportError.
    """

    def __init__(self, profile_dir, swtpm=None, timeout=10.0, process_factory=None,
                 ctrl_port=0, data_port=0):
        if profile_dir is None or str(profile_dir) == "":
            raise ValueError("SwtpmEngine needs a profile directory")
        self.profile_dir = Path(profile_dir).expanduser()
        self.swtpm = swtpm
        self.timeout = float(timeout)
        self._process_factory = process_factory or subprocess.Popen
        self._ctrl_port = int(ctrl_port)
        self._data_port = int(data_port)
        self._process = None
        self._ctrl = None
        self._data = None
        self._log = None

    @property
    def running(self):
        return self._process is not None

    def start(self):
        if self._process is not None:
            raise TpmTransportError("swtpm engine is already started")
        if not self.profile_dir.is_dir():
            raise TpmTransportError(
                "swtpm profile directory %s does not exist" % self.profile_dir)
        # The engine only ever runs against an swtpm TPM 2.0 profile.
        _read_metadata(self.profile_dir)

        binary = self.swtpm or shutil.which("swtpm")
        if not binary:
            raise TpmTransportError(
                "swtpm binary not found on PATH; install swtpm or pass its "
                "path explicitly")
        binary = str(binary)

        if self._ctrl_port and self._data_port:
            ctrl_port, data_port = self._ctrl_port, self._data_port
        else:
            ports = _free_ports(2)
            ctrl_port = self._ctrl_port or ports[0]
            data_port = self._data_port or ports[1]

        args = [
            binary, "socket", "--tpm2",
            "--tpmstate", "dir=%s" % self.profile_dir,
            "--ctrl", "type=tcp,port=%d,bindaddr=127.0.0.1" % ctrl_port,
            "--server", "type=tcp,port=%d,bindaddr=127.0.0.1" % data_port,
        ]
        self._log = tempfile.TemporaryFile()
        try:
            self._process = self._process_factory(
                args, stdout=subprocess.DEVNULL, stderr=self._log)
            self._ctrl = self._connect_port(ctrl_port, "control")
            self._ctrl_init()
            self._data = self._connect_port(data_port, "data")
        except Exception:
            self._abort_start()
            raise

    def send(self, cmd):
        if self._process is None:
            raise TpmTransportError("swtpm engine is not started")
        if self._data is None:
            raise TpmTransportError(
                "swtpm data channel is broken and will not be reused")
        cmd = _as_bytes(cmd, "TPM command")
        if len(cmd) < TPM_RSP_HEADER_LEN or len(cmd) > TPM_DATA_SIZE:
            raise TpmResponseError(
                "TPM command length %d is outside %d..%d"
                % (len(cmd), TPM_RSP_HEADER_LEN, TPM_DATA_SIZE))
        try:
            self._data.sendall(cmd)
            header = _read_exact(self._data, TPM_RSP_HEADER_LEN, "swtpm")
            size = _be32(header, 2)
            if size < TPM_RSP_HEADER_LEN or size > TPM_DATA_SIZE:
                raise TpmTransportError(
                    "swtpm response header declares %d bytes, outside %d..%d: "
                    "the data channel is out of frame"
                    % (size, TPM_RSP_HEADER_LEN, TPM_DATA_SIZE))
            body = _read_exact(self._data, size - TPM_RSP_HEADER_LEN, "swtpm")
            return header + body
        except (OSError, TpmTransportError):
            self._drop_data()
            raise

    def stop(self):
        """Shut the TPM down cleanly; harmless when already stopped."""
        if self._process is None:
            return
        errors = []
        try:
            if self._ctrl is not None:
                try:
                    result = self._ctrl_command(SWTPM_CMD_SHUTDOWN)
                    if result != 0:
                        errors.append(
                            "swtpm CMD_SHUTDOWN returned 0x%x" % result)
                except (OSError, TpmTransportError) as exc:
                    errors.append("swtpm CMD_SHUTDOWN failed: %s" % exc)
        finally:
            self._close_sockets()
            try:
                self._stop_process()
            except Exception as exc:  # noqa: BLE001 - reported below
                errors.append("stopping the swtpm process failed: %s" % exc)
            self._close_log()
        if errors:
            raise TpmTransportError("; ".join(errors))

    def _ctrl_init(self):
        result = self._ctrl_command(SWTPM_CMD_INIT, struct.pack(">I", 0))
        if result != 0:
            raise TpmTransportError(
                "swtpm CMD_INIT failed with TPM result 0x%x" % result)

    def _ctrl_command(self, code, payload=b""):
        try:
            self._ctrl.sendall(struct.pack(">I", code) + payload)
        except OSError as exc:
            raise TpmTransportError("swtpm control write failed: %s" % exc)
        return _be32(_read_exact(self._ctrl, 4, "swtpm control"), 0)

    def _connect_port(self, port, what):
        deadline = time.monotonic() + self.timeout
        last_error = None
        while True:
            if self._process is not None:
                code = self._process.poll()
                if code is not None:
                    raise TpmTransportError(
                        "swtpm exited during startup (exit code %s)%s"
                        % (code, self._log_tail()))
            try:
                sock = socket.create_connection(("127.0.0.1", port), timeout=0.25)
                sock.settimeout(self.timeout)
                return sock
            except OSError as exc:
                last_error = exc
                if time.monotonic() >= deadline:
                    raise TpmTransportError(
                        "timed out connecting to the swtpm %s port on "
                        "127.0.0.1:%d: %s" % (what, port, last_error))
                time.sleep(0.02)

    def _abort_start(self):
        self._close_sockets()
        try:
            self._stop_process()
        except Exception:  # noqa: BLE001 - startup failure is reported
            pass
        self._close_log()

    def _drop_data(self):
        if self._data is not None:
            try:
                self._data.close()
            except OSError:
                pass
            self._data = None

    def _close_sockets(self):
        for sock in (self._data, self._ctrl):
            if sock is not None:
                try:
                    sock.close()
                except OSError:
                    pass
        self._data = None
        self._ctrl = None

    def _stop_process(self):
        process = self._process
        if process is None:
            return
        try:
            process.terminate()
        except OSError:
            pass
        try:
            process.wait(timeout=self.timeout)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait(timeout=self.timeout)
        finally:
            self._process = None

    def _close_log(self):
        if self._log is not None:
            try:
                self._log.close()
            except OSError:
                pass
            self._log = None

    def _log_tail(self):
        log = self._log
        if log is None:
            return ""
        try:
            log.flush()
            log.seek(0)
            data = log.read(4096)
        except (OSError, ValueError):
            return ""
        text = data.decode("utf-8", "replace").strip()
        if not text:
            return ""
        return ": " + text[-400:]


class MssimEngine:
    """Transport for a caller-managed Microsoft TPM 2.0 simulator.

    The ms-tpm-20-ref simulator (port 2321 by default) is started and powered
    by the caller; this engine opens the command port and runs the
    TPM_SEND_COMMAND exchange: u32 TPM_SEND_COMMAND, u8 locality 0, u32 length
    + command, then u32 length + response + u32 result (must be 0). stop()
    closes only this client connection and sends TPM_SESSION_END; the
    simulator process stays under the caller's control.
    """

    def __init__(self, host="127.0.0.1", port=2321, timeout=10.0):
        self.host = host
        self.port = int(port)
        self.timeout = float(timeout)
        self._sock = None

    @property
    def connected(self):
        return self._sock is not None

    def connect(self):
        if self._sock is not None:
            return self
        try:
            sock = socket.create_connection((self.host, self.port),
                                            timeout=self.timeout)
        except OSError as exc:
            raise TpmTransportError(
                "cannot connect to the TPM simulator at %s:%d: %s"
                % (self.host, self.port, exc))
        sock.settimeout(self.timeout)
        self._sock = sock
        return self

    def send(self, cmd):
        cmd = _as_bytes(cmd, "TPM command")
        if len(cmd) < TPM_RSP_HEADER_LEN or len(cmd) > TPM_DATA_SIZE:
            raise TpmResponseError(
                "TPM command length %d is outside %d..%d"
                % (len(cmd), TPM_RSP_HEADER_LEN, TPM_DATA_SIZE))
        if self._sock is None:
            self.connect()
        frame = (struct.pack(">I", MSSIM_TPM_SEND_COMMAND) + b"\x00" +
                 struct.pack(">I", len(cmd)) + cmd)
        try:
            self._sock.sendall(frame)
            length = _be32(_read_exact(self._sock, 4, "TPM simulator"), 0)
            if length < TPM_RSP_HEADER_LEN or length > TPM_DATA_SIZE:
                raise TpmTransportError(
                    "TPM simulator response length %d is outside %d..%d"
                    % (length, TPM_RSP_HEADER_LEN, TPM_DATA_SIZE))
            rsp = _read_exact(self._sock, length, "TPM simulator")
            result = _be32(_read_exact(self._sock, 4, "TPM simulator"), 0)
            if result != 0:
                raise TpmTransportError(
                    "TPM simulator refused the command (result 0x%x)" % result)
            return rsp
        except (OSError, TpmTransportError):
            self._drop()
            raise

    def stop(self):
        """Close this client connection; the simulator belongs to the caller."""
        sock = self._sock
        self._sock = None
        if sock is None:
            return
        try:
            sock.sendall(struct.pack(">I", MSSIM_TPM_SESSION_END))
        except OSError:
            pass
        try:
            sock.close()
        except OSError:
            pass

    def _drop(self):
        if self._sock is not None:
            try:
                self._sock.close()
            except OSError:
                pass
            self._sock = None
