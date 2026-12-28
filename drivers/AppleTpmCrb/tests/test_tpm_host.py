#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host tests for drivers/AppleTpmCrb/host/tpm_host.py.

The transports are exercised end to end over real loopback TCP sockets
against fake servers that speak the swtpm control/data protocol and the
ms-tpm-20-ref simulator protocol. No swtpm or simulator binary is needed for
those tests; the one test that runs the real swtpm binary skips cleanly when
it is not installed, and runs wherever swtpm is on PATH (Linux or macOS).
"""

from __future__ import annotations

import hashlib
import importlib.util
import json
import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import unittest
from pathlib import Path
from unittest import mock

HOST_PATH = Path(__file__).resolve().parents[1] / "host" / "tpm_host.py"


def _load_host():
    spec = importlib.util.spec_from_file_location("ntasi_tpm_host", HOST_PATH)
    module = importlib.util.module_from_spec(spec)
    sys.modules["ntasi_tpm_host"] = module
    spec.loader.exec_module(module)
    return module


tpm_host = _load_host()

# Golden frames, literal on purpose (mirrored by AppleTpmCrbCoreTests.c).
STARTUP_CLEAR_CMD = bytes([0x80, 0x01, 0x00, 0x00, 0x00, 0x0c,
                           0x00, 0x00, 0x01, 0x44, 0x00, 0x00])
STARTUP_CLEAR_RSP = bytes([0x80, 0x01, 0x00, 0x00, 0x00, 0x0a,
                           0x00, 0x00, 0x00, 0x00])
RC_INITIALIZE_RSP = bytes([0x80, 0x01, 0x00, 0x00, 0x00, 0x0a,
                           0x00, 0x00, 0x01, 0x00])
RC_FAILURE_RSP = bytes([0x80, 0x01, 0x00, 0x00, 0x00, 0x0a,
                        0x00, 0x00, 0x01, 0x01])
PROBE_CMD = bytes([0x80, 0x01, 0x00, 0x00, 0x00, 0x16, 0x00, 0x00, 0x01, 0x7a,
                   0x00, 0x00, 0x00, 0x06, 0x00, 0x00, 0x01, 0x05,
                   0x00, 0x00, 0x00, 0x01])


def capability_response():
    body = (struct.pack(">IBI", tpm_host.TPM_CAP_TPM_PROPERTIES, 0, 1) +
            struct.pack(">II", tpm_host.TPM_PT_MANUFACTURER, 0x49465800))
    return struct.pack(">HII", tpm_host.TPM_ST_NO_SESSIONS,
                       10 + len(body), 0) + body


def recv_exact(conn, count):
    data = bytearray()
    while len(data) < count:
        chunk = conn.recv(count - len(data))
        if not chunk:
            return None
        data.extend(chunk)
    return bytes(data)


class FakeSwtpm:
    """Loopback swtpm: control channel (CMD_INIT/CMD_SHUTDOWN) + data channel."""

    def __init__(self, init_result=0, shutdown_result=0,
                 response=STARTUP_CLEAR_RSP, header_size=None, drop_data=False):
        self.init_result = init_result
        self.shutdown_result = shutdown_result
        self.response = response
        self.header_size = header_size
        self.drop_data = drop_data
        self.ctrl_events = []
        self.data_commands = []
        self._ctrl_listener = self._listen()
        self._data_listener = self._listen()
        self.ctrl_port = self._ctrl_listener.getsockname()[1]
        self.data_port = self._data_listener.getsockname()[1]
        self._threads = [
            threading.Thread(target=self._serve_ctrl, daemon=True),
            threading.Thread(target=self._serve_data, daemon=True),
        ]
        for thread in self._threads:
            thread.start()

    @staticmethod
    def _listen():
        listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        listener.settimeout(5.0)
        return listener

    def _serve_ctrl(self):
        conn = None
        try:
            conn, _ = self._ctrl_listener.accept()
            conn.settimeout(2.0)
            while True:
                header = recv_exact(conn, 4)
                if header is None:
                    break
                code = struct.unpack(">I", header)[0]
                if code == tpm_host.SWTPM_CMD_INIT:
                    flags = struct.unpack(">I", recv_exact(conn, 4))[0]
                    self.ctrl_events.append(("init", flags))
                    conn.sendall(struct.pack(">I", self.init_result))
                elif code == tpm_host.SWTPM_CMD_SHUTDOWN:
                    self.ctrl_events.append(("shutdown", None))
                    conn.sendall(struct.pack(">I", self.shutdown_result))
                else:
                    self.ctrl_events.append(("unknown", code))
                    conn.sendall(struct.pack(">I", 1))
        except OSError:
            pass
        finally:
            if conn is not None:
                conn.close()

    def _serve_data(self):
        conn = None
        try:
            conn, _ = self._data_listener.accept()
            conn.settimeout(2.0)
            while True:
                header = recv_exact(conn, 10)
                if header is None:
                    break
                size = struct.unpack_from(">I", header, 2)[0]
                body = recv_exact(conn, size - 10)
                if body is None:
                    break
                self.data_commands.append(header + body)
                if self.drop_data:
                    break
                if self.header_size is not None:
                    conn.sendall(struct.pack(">HI", 0x8001, self.header_size) +
                                 bytes(4))
                    break
                conn.sendall(self.response)
        except OSError:
            pass
        finally:
            if conn is not None:
                conn.close()

    def close(self):
        for listener in (self._ctrl_listener, self._data_listener):
            try:
                listener.close()
            except OSError:
                pass
        for thread in self._threads:
            thread.join(timeout=1.0)


class FakeProcess:
    def __init__(self, args, **options):
        self.args = list(args)
        self.options = options
        self.returncode = None
        self.terminated = False
        self.killed = False

    def poll(self):
        return self.returncode

    def terminate(self):
        self.terminated = True
        self.returncode = 0

    def kill(self):
        self.killed = True
        self.returncode = -9

    def wait(self, timeout=None):
        if self.returncode is None:
            raise subprocess.TimeoutExpired("fake-swtpm", timeout)
        return self.returncode


class ProfileTestBase(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory(prefix="tpm-host-test-")
        self.addCleanup(self._tmp.cleanup)
        self.tmp = Path(self._tmp.name)

    def make_profile(self, name="p0"):
        profile = tpm_host.TpmProfile(self.tmp / name).open(create=True)
        self.addCleanup(safe_close, profile)
        return profile


def safe_close(profile):
    try:
        profile.close()
    except Exception:
        pass


def safe_stop(engine):
    try:
        if engine.running:
            engine.stop()
    except Exception:
        pass


class TpmProfileTests(ProfileTestBase):
    def test_create_fresh_profile_and_reopen(self):
        path = self.tmp / "fresh"
        profile = tpm_host.TpmProfile(path)
        self.assertIs(profile.open(create=True), profile)
        self.assertEqual(profile.dir, str(path))
        metadata = json.loads((path / "aurora-tpm-profile.json").read_text())
        self.assertEqual(metadata["format"], 1)
        self.assertEqual(metadata["engine"], "swtpm")
        self.assertEqual(metadata["tpm_version"], 2)
        self.assertIsNone(metadata["permall_sha256"])
        profile.close()
        self.assertIsNone(profile.dir)

        reopened = tpm_host.TpmProfile(path).open(create=False)
        self.assertEqual(reopened.dir, str(path))
        reopened.close()

    def test_create_refuses_non_empty_profile(self):
        profile = self.make_profile()
        with self.assertRaises(tpm_host.TpmProfileError):
            tpm_host.TpmProfile(profile.path).open(create=True)

    def test_create_adopts_an_empty_directory(self):
        path = self.tmp / "empty"
        path.mkdir()
        profile = tpm_host.TpmProfile(path).open(create=True)
        self.assertEqual(profile.dir, str(path))
        profile.close()

    def test_open_missing_directory_refuses_with_hint(self):
        with self.assertRaises(tpm_host.TpmProfileError) as caught:
            tpm_host.TpmProfile(self.tmp / "absent").open(create=False)
        self.assertIn("create=True", str(caught.exception))

    def test_open_refuses_a_plain_directory(self):
        plain = self.tmp / "plain"
        plain.mkdir()
        with self.assertRaises(tpm_host.TpmProfileError):
            tpm_host.TpmProfile(plain).open(create=False)

    def test_open_refuses_corrupt_metadata(self):
        path = self.tmp / "corrupt"
        profile = tpm_host.TpmProfile(path).open(create=True)
        profile.close()
        (path / "aurora-tpm-profile.json").write_text("{not json")
        with self.assertRaises(tpm_host.TpmProfileError):
            tpm_host.TpmProfile(path).open(create=False)

    def test_open_refuses_unknown_format_and_engine_mismatch(self):
        path = self.tmp / "mismatch"
        profile = tpm_host.TpmProfile(path).open(create=True)
        profile.close()
        meta_path = path / "aurora-tpm-profile.json"
        metadata = json.loads(meta_path.read_text())

        metadata["format"] = 99
        meta_path.write_text(json.dumps(metadata))
        with self.assertRaises(tpm_host.TpmProfileError):
            tpm_host.TpmProfile(path).open(create=False)

        metadata["format"] = 1
        metadata["engine"] = "mssim"
        meta_path.write_text(json.dumps(metadata))
        with self.assertRaises(tpm_host.TpmProfileError):
            tpm_host.TpmProfile(path).open(create=False)

    def test_open_refuses_a_tpm12_state_file(self):
        path = self.tmp / "legacy"
        profile = tpm_host.TpmProfile(path).open(create=True)
        profile.close()
        (path / "tpm-00.permall").write_bytes(bytes(600))
        with self.assertRaises(tpm_host.TpmProfileError):
            tpm_host.TpmProfile(path).open(create=False)

    def test_sealed_state_roundtrip_and_tamper_refuses(self):
        path = self.tmp / "sealed"
        profile = tpm_host.TpmProfile(path).open(create=True)
        state = bytes(range(256)) * 2
        (path / "tpm2-00.permall").write_bytes(state)
        profile.close()

        metadata = json.loads((path / "aurora-tpm-profile.json").read_text())
        self.assertEqual(metadata["permall_size"], len(state))
        self.assertEqual(metadata["permall_sha256"],
                         hashlib.sha256(state).hexdigest())

        reopened = tpm_host.TpmProfile(path).open(create=False)
        reopened.close()

        tampered = bytearray(state)
        tampered[-1] ^= 0x01
        (path / "tpm2-00.permall").write_bytes(bytes(tampered))
        with self.assertRaises(tpm_host.TpmProfileError) as caught:
            tpm_host.TpmProfile(path).open(create=False)
        self.assertIn("integrity", str(caught.exception))

    def test_unsealed_state_refuses(self):
        path = self.tmp / "unsealed"
        profile = tpm_host.TpmProfile(path).open(create=True)
        (path / "tpm2-00.permall").write_bytes(bytes(600))
        profile.close()  # seal it so cleanup is quiet
        # Remove the sealed record: the state is now of unknown provenance.
        metadata = json.loads((path / "aurora-tpm-profile.json").read_text())
        metadata["permall_sha256"] = None
        metadata["permall_size"] = None
        (path / "aurora-tpm-profile.json").write_text(json.dumps(metadata))
        with self.assertRaises(tpm_host.TpmProfileError) as caught:
            tpm_host.TpmProfile(path).open(create=False)
        self.assertIn("never sealed", str(caught.exception))

    def test_missing_sealed_state_refuses(self):
        path = self.tmp / "missing"
        profile = tpm_host.TpmProfile(path).open(create=True)
        (path / "tpm2-00.permall").write_bytes(bytes(600))
        profile.close()
        (path / "tpm2-00.permall").unlink()
        with self.assertRaises(tpm_host.TpmProfileError):
            tpm_host.TpmProfile(path).open(create=False)

    def test_too_small_state_is_refused(self):
        path = self.tmp / "tiny"
        profile = tpm_host.TpmProfile(path).open(create=True)
        tiny = bytes(64)
        (path / "tpm2-00.permall").write_bytes(tiny)
        with self.assertRaises(tpm_host.TpmProfileError) as caught:
            profile.close()
        self.assertIn("smaller", str(caught.exception))

        # Even if the metadata claims the tiny file, open still refuses it.
        metadata = {
            "engine": "swtpm",
            "format": 1,
            "tpm_version": 2,
            "permall_size": len(tiny),
            "permall_sha256": hashlib.sha256(tiny).hexdigest(),
        }
        (path / "aurora-tpm-profile.json").write_text(json.dumps(metadata))
        with self.assertRaises(tpm_host.TpmProfileError) as caught:
            tpm_host.TpmProfile(path).open(create=False)
        self.assertIn("smaller", str(caught.exception))

    def test_double_open_and_close_without_open(self):
        profile = self.make_profile()
        with self.assertRaises(tpm_host.TpmProfileError):
            profile.open(create=False)
        profile.close()
        profile.close()  # idempotent

    def test_second_open_of_same_profile_is_refused(self):
        profile = self.make_profile()
        with self.assertRaises(tpm_host.TpmProfileError) as caught:
            tpm_host.TpmProfile(profile.path).open(create=False)
        self.assertIn("in use", str(caught.exception))
        with self.assertRaises(tpm_host.TpmProfileError) as caught:
            tpm_host.TpmProfile(profile.path).open(create=True)
        self.assertIn("in use", str(caught.exception))

        profile.close()
        reopened = tpm_host.TpmProfile(profile.path).open(create=False)
        reopened.close()

        # A failed open does not leave the lock held by the caller.
        holder = tpm_host.TpmProfile(profile.path).open(create=False)
        with self.assertRaises(tpm_host.TpmProfileError):
            tpm_host.TpmProfile(profile.path).open(create=False)
        holder.close()
        tpm_host.TpmProfile(profile.path).open(create=False).close()

    def test_create_on_empty_directory_with_stale_lock_file(self):
        path = self.tmp / "stale-lock"
        path.mkdir()
        (path / tpm_host.PROFILE_LOCK_NAME).write_bytes(b"")
        profile = tpm_host.TpmProfile(path).open(create=True)
        self.assertEqual(profile.dir, str(path))
        profile.close()
        tpm_host.TpmProfile(path).open(create=False).close()

    def test_lock_file_is_not_profile_state(self):
        path = self.tmp / "lock-not-state"
        profile = tpm_host.TpmProfile(path).open(create=True)
        state = bytes(range(256)) * 2
        (path / "tpm2-00.permall").write_bytes(state)
        profile.close()

        metadata = json.loads((path / "aurora-tpm-profile.json").read_text())
        for key, value in metadata.items():
            self.assertNotIn("lock", str(value))
            self.assertNotIn(tpm_host.PROFILE_LOCK_NAME, str(value))
        self.assertNotIn("lock", metadata)
        self.assertEqual(metadata["permall_size"], len(state))
        self.assertEqual(metadata["permall_sha256"],
                         hashlib.sha256(state).hexdigest())

        reopened = tpm_host.TpmProfile(path).open(create=False)
        reopened.close()

        # The lock file never turns a bad state into a good one.
        tampered = bytearray(state)
        tampered[0] ^= 0x01
        (path / "tpm2-00.permall").write_bytes(bytes(tampered))
        with self.assertRaises(tpm_host.TpmProfileError) as caught:
            tpm_host.TpmProfile(path).open(create=False)
        self.assertIn("integrity", str(caught.exception))

    def test_failed_open_releases_the_lock(self):
        path = self.tmp / "bad-state"
        profile = tpm_host.TpmProfile(path).open(create=True)
        profile.close()
        (path / "tpm2-00.permall").write_bytes(bytes(600))  # never sealed
        with self.assertRaises(tpm_host.TpmProfileError):
            tpm_host.TpmProfile(path).open(create=False)
        # The failed open did not keep the lock: another open reports the
        # same validation error, not "already in use".
        with self.assertRaises(tpm_host.TpmProfileError) as caught:
            tpm_host.TpmProfile(path).open(create=False)
        self.assertNotIn("in use", str(caught.exception))
        self.assertIn("never sealed", str(caught.exception))

    def test_crashed_process_releases_the_lock(self):
        path = self.tmp / "crash-lock"
        holder = self.make_profile("crash-lock")
        holder.close()
        script = (
            "import importlib.util, sys, time\n"
            "spec = importlib.util.spec_from_file_location('h', sys.argv[1])\n"
            "m = importlib.util.module_from_spec(spec)\n"
            "spec.loader.exec_module(m)\n"
            "p = m.TpmProfile(sys.argv[2]).open(create=False)\n"
            "print('locked', flush=True)\n"
            "time.sleep(30)\n"
        )
        child = subprocess.Popen(
            [sys.executable, "-B", "-c", script, str(HOST_PATH), str(path)],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        self.addCleanup(lambda: child.poll() is None and child.kill())
        self.assertEqual(child.stdout.readline().strip(), b"locked")
        with self.assertRaises(tpm_host.TpmProfileError) as caught:
            tpm_host.TpmProfile(path).open(create=False)
        self.assertIn("in use", str(caught.exception))

        child.kill()  # SIGKILL: no cleanup code of the child can run
        child.wait(timeout=5)
        child.stdout.close()
        child.stderr.close()
        reopened = tpm_host.TpmProfile(path).open(create=False)
        reopened.close()

        # The lock file stays behind as an ignored file, not as state.
        entries = sorted(entry.name for entry in path.iterdir())
        self.assertIn(tpm_host.PROFILE_LOCK_NAME, entries)
        self.assertIn("aurora-tpm-profile.json", entries)
        self.assertNotIn("tpm2-00.permall", entries)
        tpm_host.TpmProfile(path).open(create=False).close()


class SwtpmEngineTests(ProfileTestBase):
    def start_engine(self, server):
        profile = self.make_profile()
        processes = []

        def factory(args, **options):
            process = FakeProcess(args, **options)
            processes.append(process)
            return process

        engine = tpm_host.SwtpmEngine(
            profile.dir, swtpm="/fake/swtpm", timeout=2.0,
            process_factory=factory,
            ctrl_port=server.ctrl_port, data_port=server.data_port)
        self.addCleanup(safe_stop, engine)
        return engine, processes, profile

    def test_start_inits_ctrl_sends_and_stops(self):
        server = FakeSwtpm(response=STARTUP_CLEAR_RSP)
        self.addCleanup(server.close)
        engine, processes, profile = self.start_engine(server)

        engine.start()
        self.assertTrue(engine.running)
        self.assertEqual(server.ctrl_events, [("init", 0)])
        self.assertEqual(processes[0].args[0:6],
                         ["/fake/swtpm", "socket", "--tpm2", "--tpmstate",
                          "dir=%s" % profile.dir, "--ctrl"])
        self.assertEqual(processes[0].args[6:9], [
            "type=tcp,port=%d,bindaddr=127.0.0.1" % server.ctrl_port,
            "--server",
            "type=tcp,port=%d,bindaddr=127.0.0.1" % server.data_port,
        ])

        rsp = engine.send(STARTUP_CLEAR_CMD)
        self.assertEqual(rsp, STARTUP_CLEAR_RSP)
        self.assertEqual(tpm_host.parse_response(rsp), STARTUP_CLEAR_RSP)
        self.assertEqual(server.data_commands, [STARTUP_CLEAR_CMD])

        engine.stop()
        self.assertFalse(engine.running)
        self.assertEqual(server.ctrl_events[-1], ("shutdown", None))
        self.assertTrue(processes[0].terminated)
        engine.stop()  # idempotent

    def test_probe_runs_get_capability(self):
        server = FakeSwtpm(response=capability_response())
        self.addCleanup(server.close)
        engine, _, _ = self.start_engine(server)
        engine.start()
        rsp = tpm_host.probe(engine)
        self.assertEqual(rsp, capability_response())
        self.assertEqual(server.data_commands, [PROBE_CMD])
        engine.stop()

    def test_start_without_binary_raises(self):
        profile = self.make_profile()
        with mock.patch.object(tpm_host.shutil, "which", return_value=None):
            engine = tpm_host.SwtpmEngine(profile.dir, timeout=0.5)
            with self.assertRaises(tpm_host.TpmTransportError) as caught:
                engine.start()
        self.assertIn("swtpm binary not found", str(caught.exception))
        self.assertFalse(engine.running)

    def test_start_refuses_directory_without_profile(self):
        engine = tpm_host.SwtpmEngine(str(self.tmp), swtpm="/fake/swtpm",
                                      timeout=0.5)
        with self.assertRaises(tpm_host.TpmHostError):
            engine.start()
        self.assertFalse(engine.running)

    def test_start_fails_when_ctrl_init_is_refused(self):
        server = FakeSwtpm(init_result=0x12)
        self.addCleanup(server.close)
        engine, processes, _ = self.start_engine(server)
        with self.assertRaises(tpm_host.TpmTransportError) as caught:
            engine.start()
        self.assertIn("CMD_INIT", str(caught.exception))
        self.assertFalse(engine.running)
        self.assertTrue(processes[0].terminated)

    def test_start_fails_when_process_exits_early(self):
        server = FakeSwtpm()
        self.addCleanup(server.close)
        profile = self.make_profile()

        class DeadProcess(FakeProcess):
            def __init__(self, args, **options):
                super().__init__(args, **options)
                self.returncode = 1

        engine = tpm_host.SwtpmEngine(
            profile.dir, swtpm="/fake/swtpm", timeout=1.0,
            process_factory=DeadProcess, ctrl_port=server.ctrl_port,
            data_port=server.data_port)
        self.addCleanup(safe_stop, engine)
        with self.assertRaises(tpm_host.TpmTransportError) as caught:
            engine.start()
        self.assertIn("exited", str(caught.exception))
        self.assertFalse(engine.running)

    def test_send_before_start_raises(self):
        profile = self.make_profile()
        engine = tpm_host.SwtpmEngine(profile.dir, swtpm="/fake/swtpm")
        with self.assertRaises(tpm_host.TpmTransportError):
            engine.send(STARTUP_CLEAR_CMD)

    def test_impossible_response_size_breaks_the_channel(self):
        server = FakeSwtpm(header_size=0x2000)
        self.addCleanup(server.close)
        engine, processes, _ = self.start_engine(server)
        engine.start()
        with self.assertRaises(tpm_host.TpmTransportError):
            engine.send(STARTUP_CLEAR_CMD)
        with self.assertRaises(tpm_host.TpmTransportError):
            engine.send(STARTUP_CLEAR_CMD)
        engine.stop()
        self.assertTrue(processes[0].terminated)

    def test_dropped_data_connection_raises(self):
        server = FakeSwtpm(drop_data=True)
        self.addCleanup(server.close)
        engine, _, _ = self.start_engine(server)
        engine.start()
        with self.assertRaises(tpm_host.TpmTransportError):
            engine.send(STARTUP_CLEAR_CMD)
        engine.stop()

    def test_stop_reports_shutdown_failure_and_terminates(self):
        server = FakeSwtpm(shutdown_result=7)
        self.addCleanup(server.close)
        engine, processes, _ = self.start_engine(server)
        engine.start()
        with self.assertRaises(tpm_host.TpmTransportError) as caught:
            engine.stop()
        self.assertIn("CMD_SHUTDOWN", str(caught.exception))
        self.assertFalse(engine.running)
        self.assertTrue(processes[0].terminated)

    @unittest.skipUnless(shutil.which("swtpm"),
                         "swtpm binary not installed")
    def test_real_swtpm_profile_roundtrip(self):
        path = str(self.tmp / "real")

        def session(profile_dir):
            engine = tpm_host.SwtpmEngine(profile_dir, timeout=20.0)
            engine.start()
            try:
                probe_rsp = tpm_host.probe(engine)
                rsp = tpm_host.parse_response(engine.send(STARTUP_CLEAR_CMD))
                self.assertEqual(struct.unpack_from(">I", rsp, 6)[0], 0)
                cap = tpm_host.probe(engine)
                cap = tpm_host.parse_response(engine.send(
                    tpm_host.probe_command()))
                self.assertEqual(struct.unpack_from(">I", cap, 6)[0], 0)
                return probe_rsp, cap
            finally:
                engine.stop()

        profile = tpm_host.TpmProfile(path).open(create=True)
        try:
            probe_rsp, cap = session(profile.dir)
            # Before TPM2_Startup the engine either refuses with
            # TPM_RC_INITIALIZE or already answers; both are live engines.
            self.assertIn(struct.unpack_from(">I", probe_rsp, 6)[0],
                          (tpm_host.TPM_RC_SUCCESS,
                           tpm_host.TPM_RC_INITIALIZE))
            self.assertIn(b"IBM\x00", cap)  # swtpm TPM 2.0 manufacturer
        finally:
            profile.close()

        # The closed session sealed the NV store: reopen, verify the sealed
        # file, then run a second engine on the persisted state.
        reopened = tpm_host.TpmProfile(path).open(create=False)
        permall = Path(path) / "tpm2-00.permall"
        state = permall.read_bytes()
        metadata = json.loads(
            (Path(path) / "aurora-tpm-profile.json").read_text())
        self.assertEqual(metadata["permall_size"], len(state))
        self.assertEqual(metadata["permall_sha256"],
                         hashlib.sha256(state).hexdigest())
        try:
            probe_rsp, _ = session(reopened.dir)
            self.assertEqual(struct.unpack_from(">I", probe_rsp, 6)[0],
                             tpm_host.TPM_RC_INITIALIZE)
        finally:
            reopened.close()

        tpm_host.TpmProfile(path).open(create=False).close()
        tampered = bytearray(permall.read_bytes())
        tampered[-1] ^= 0x01
        permall.write_bytes(bytes(tampered))
        with self.assertRaises(tpm_host.TpmProfileError):
            tpm_host.TpmProfile(path).open(create=False)


class FakeMssim:
    """Loopback ms-tpm-20-ref command port speaking the mssim exchange."""

    def __init__(self, response=STARTUP_CLEAR_RSP, result=0,
                 length_override=None):
        self.response = response
        self.result = result
        self.length_override = length_override
        self.requests = []
        self.session_ended = False
        self.listen_error = None
        self._listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self._listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._listener.bind(("127.0.0.1", 0))
        self._listener.listen(1)
        self._listener.settimeout(5.0)
        self.port = self._listener.getsockname()[1]
        self._thread = threading.Thread(target=self._serve, daemon=True)
        self._thread.start()

    def _serve(self):
        conn = None
        try:
            conn, _ = self._listener.accept()
            conn.settimeout(2.0)
            while True:
                header = recv_exact(conn, 4)
                if header is None:
                    break
                code = struct.unpack(">I", header)[0]
                if code == tpm_host.MSSIM_TPM_SESSION_END:
                    self.session_ended = True
                    break
                if code != tpm_host.MSSIM_TPM_SEND_COMMAND:
                    self.requests.append(("bad-command", code))
                    break
                locality = recv_exact(conn, 1)[0]
                length = struct.unpack(">I", recv_exact(conn, 4))[0]
                payload = recv_exact(conn, length)
                self.requests.append((code, locality, payload))
                if self.length_override is not None:
                    conn.sendall(struct.pack(">I", self.length_override))
                    break
                conn.sendall(struct.pack(">I", len(self.response)) +
                             self.response + struct.pack(">I", self.result))
        except OSError:
            pass
        finally:
            if conn is not None:
                conn.close()

    def join(self):
        self._thread.join(timeout=2.0)

    def close(self):
        try:
            self._listener.close()
        except OSError:
            pass
        self._thread.join(timeout=1.0)


class MssimEngineTests(unittest.TestCase):
    def make_engine(self, server):
        engine = tpm_host.MssimEngine(port=server.port, timeout=2.0)
        self.addCleanup(engine.stop)
        return engine

    def test_send_uses_mssim_send_command_framing(self):
        server = FakeMssim(response=STARTUP_CLEAR_RSP)
        self.addCleanup(server.close)
        engine = self.make_engine(server)
        rsp = engine.send(STARTUP_CLEAR_CMD)
        self.assertEqual(rsp, STARTUP_CLEAR_RSP)
        self.assertEqual(tpm_host.parse_response(rsp), STARTUP_CLEAR_RSP)
        self.assertEqual(server.requests, [(8, 0, STARTUP_CLEAR_CMD)])
        engine.stop()
        server.join()
        self.assertTrue(server.session_ended)
        engine.stop()  # idempotent

    def test_probe_against_fake_simulator(self):
        server = FakeMssim(response=capability_response())
        self.addCleanup(server.close)
        engine = self.make_engine(server)
        self.assertEqual(tpm_host.probe(engine), capability_response())
        self.assertEqual(server.requests, [(8, 0, PROBE_CMD)])

    def test_connect_failure_raises(self):
        probe_socket = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        probe_socket.bind(("127.0.0.1", 0))
        port = probe_socket.getsockname()[1]
        probe_socket.close()
        engine = tpm_host.MssimEngine(port=port, timeout=1.0)
        with self.assertRaises(tpm_host.TpmTransportError):
            engine.send(STARTUP_CLEAR_CMD)

    def test_nonzero_result_code_raises(self):
        server = FakeMssim(result=1)
        self.addCleanup(server.close)
        engine = self.make_engine(server)
        with self.assertRaises(tpm_host.TpmTransportError):
            engine.send(STARTUP_CLEAR_CMD)

    def test_oversized_response_length_raises(self):
        server = FakeMssim(length_override=0x2000)
        self.addCleanup(server.close)
        engine = self.make_engine(server)
        with self.assertRaises(tpm_host.TpmTransportError):
            engine.send(STARTUP_CLEAR_CMD)

    def test_short_command_rejected_before_connecting(self):
        engine = tpm_host.MssimEngine(port=1, timeout=1.0)
        with self.assertRaises(tpm_host.TpmResponseError):
            engine.send(b"\x80\x01")
        self.assertFalse(engine.connected)


class ScriptedEngine:
    def __init__(self, answer):
        self.answer = answer
        self.sent = []

    def send(self, cmd):
        self.sent.append(bytes(cmd))
        if isinstance(self.answer, Exception):
            raise self.answer
        return self.answer


class FrameTests(unittest.TestCase):
    def test_probe_command_golden(self):
        self.assertEqual(tpm_host.probe_command(), PROBE_CMD)
        self.assertEqual(len(PROBE_CMD), 22)

    def test_failure_response_golden(self):
        frame = tpm_host.failure_response()
        self.assertEqual(frame, RC_FAILURE_RSP)
        self.assertEqual(tpm_host.parse_response(frame), RC_FAILURE_RSP)

    def test_parse_response_accepts_valid_frames(self):
        self.assertEqual(tpm_host.parse_response(STARTUP_CLEAR_RSP),
                         STARTUP_CLEAR_RSP)
        self.assertEqual(tpm_host.parse_response(bytearray(STARTUP_CLEAR_RSP)),
                         STARTUP_CLEAR_RSP)
        self.assertEqual(tpm_host.parse_response(memoryview(RC_FAILURE_RSP)),
                         RC_FAILURE_RSP)
        sessions = bytes([0x80, 0x02, 0x00, 0x00, 0x00, 0x0a,
                          0x00, 0x00, 0x00, 0x00])
        self.assertEqual(tpm_host.parse_response(sessions), sessions)
        longest = struct.pack(">HI", 0x8001, tpm_host.TPM_DATA_SIZE) + \
            bytes(tpm_host.TPM_DATA_SIZE - 6)
        self.assertEqual(len(tpm_host.parse_response(longest)),
                         tpm_host.TPM_DATA_SIZE)

    def test_parse_response_rejects_malformed_frames(self):
        cases = [
            STARTUP_CLEAR_RSP[:9],
            bytes([0x80, 0x03, 0x00, 0x00, 0x00, 0x0a, 0, 0, 0, 0]),
            bytes([0x00, 0x01, 0x00, 0x00, 0x00, 0x0a, 0, 0, 0, 0]),
            bytes([0x80, 0x01, 0x00, 0x00, 0x00, 0x0b, 0, 0, 0, 0]),
            STARTUP_CLEAR_RSP + b"\x00",
            struct.pack(">HI", 0x8001, tpm_host.TPM_DATA_SIZE + 1) +
            bytes(tpm_host.TPM_DATA_SIZE - 5),
        ]
        for case in cases:
            with self.assertRaises(tpm_host.TpmResponseError):
                tpm_host.parse_response(case)
        with self.assertRaises(TypeError):
            tpm_host.parse_response("not bytes")

    def test_probe_accepts_success_and_initialize(self):
        engine = ScriptedEngine(capability_response())
        self.assertEqual(tpm_host.probe(engine), capability_response())
        self.assertEqual(engine.sent, [PROBE_CMD])

        engine = ScriptedEngine(RC_INITIALIZE_RSP)
        self.assertEqual(tpm_host.probe(engine), RC_INITIALIZE_RSP)

    def test_probe_rejects_failure_garbage_and_transport_errors(self):
        with self.assertRaises(tpm_host.TpmResponseError):
            tpm_host.probe(ScriptedEngine(RC_FAILURE_RSP))
        with self.assertRaises(tpm_host.TpmResponseError):
            tpm_host.probe(ScriptedEngine(STARTUP_CLEAR_RSP[:9]))
        with self.assertRaises(tpm_host.TpmTransportError):
            tpm_host.probe(ScriptedEngine(
                tpm_host.TpmTransportError("cable gone")))


if __name__ == "__main__":
    unittest.main()
