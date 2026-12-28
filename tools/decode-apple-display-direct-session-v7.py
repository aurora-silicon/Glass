#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Decode AppleDisplayDirectSessionV1 (REG_BINARY in the ACPI\\AURA8180 device
key, written by the J813 DCP session gates 5b/5c) into JSON with a verdict.

Layout: common/display/AppleDisplayDirectSessionCore.c
asi_direct_gate_record(). Input is the raw bytes or a hex string (as reg query
prints it). With --expect FILE (JSON written by the replay test), every key
in FILE must match the decoded value; exit status 1 otherwise."""
import argparse
import json
import re
import struct
import sys
from pathlib import Path

MAGIC = 0x5344384A
OWNER_MAGIC = 0x4F44384A  # "J8DO", asi_direct_owner_record()
FIXED = 0x400
ARMS = {0x44313342: "5b", 0x44313343: "5c", 0x44313344: "5d", 0x44313347: "6",
        0x44313348: "7", 0x44313349: "8"}
STEPS = ["idle", "arena", "dart", "rtkit", "endpoints", "power", "afk",
         "remote-alloc", "iomfb-endpoint", "shmem", "init-complete", "client",
         "running"]
SESSION_STATUS = {
    0: "ok", -340: "argument", -341: "arena", -342: "dart", -343: "rtkit",
    -344: "endpoint", -345: "power", -346: "shmem", -347: "dcpep",
    -348: "client", -349: "state", -350: "crashed", -351: "swap",
    -352: "scanout", -353: "busy",
}
FAILURE_KINDS = {0: "none", 1: "flip", 2: "brightness", 3: "power", 4: "attach", 5: "wait"}
PLATFORM_STATUS = {
    0: "ok", -360: "probe-not-clean", -361: "map", -362: "attach",
    -363: "root-moved", -364: "root-in-os-ram", -365: "memory", -366: "init",
}
STREAMS = ["dcp-sid23", "piodma-sid16", "scanout-sid0"]
BUFFERS = ["crashlog", "syslog", "ioreport", "oslog"]
CLIENT = ["start_step", "start_status", "start_complete", "is_main_display",
          "boot_seen", "boot_step", "boot_status", "boot_ok", "dfb_width",
          "dfb_height", "callbacks_handled", "callbacks_unknown",
          "last_unknown", "short_requests", "short_replies", "last_short",
          "nested_failures", "swap_completions", "nits_valid", "nits",
          "hotplug_events", "memdesc_active", "piodma_rejects", "prop_rejects"]


def s32(v):
    return struct.unpack("<i", struct.pack("<I", v))[0]


def u32(d, o):
    return struct.unpack_from("<I", d, o)[0]


def u64(d, o):
    return struct.unpack_from("<Q", d, o)[0]


def tag(b):
    return "".join(chr(c) if 32 <= c < 127 else "." for c in b)


def endpoints(words):
    out = []
    for i, w in enumerate(words):
        for b in range(32):
            if w >> b & 1:
                out.append(hex(i * 32 + b))
    return out


def syslog_strings(data):
    return [m.decode("ascii") for m in re.findall(rb"[\x20-\x7e]{4,}", data)]


def decode_owner(data: bytes) -> dict:
    version = u32(data, 4) if len(data) >= 8 else 0
    size = {1: 0x60, 2: 0x80, 3: 0xC0, 4: 0xE0, 5: 0x500, 6: 0x900, 7: 0x1700}.get(version)
    if size is None or len(data) != size or u32(data, 8) != size:
        raise ValueError("not an AppleDisplayDirectOwnerV1 record")
    f = [u32(data, 0x0C + 4 * i) for i in range(10)]
    st = s32(f[9])
    return {"kind": "owner", "owner_version": version, "panel_on": bool(f[0]), "d3_requests": f[1],
            "d0_requests": f[2], "redundant_requests": f[3], "blanks": f[4],
            "restores": f[5], "blank_failures": f[6], "restore_failures": f[7],
            "saved_nits": f[8], "last_status": SESSION_STATUS.get(st, st),
            "last_change_us": u64(data, 0x34), "max_service_gap_us": u64(data, 0x3C),
            "service_rounds": u32(data, 0x44), "service_messages": u32(data, 0x48),
            "service_status": SESSION_STATUS.get(s32(u32(data, 0x4C)), s32(u32(data, 0x4C))),
            **({} if version < 2 else {
                "surface_attached": bool(u32(data, 0x50)),
                "attach_status": SESSION_STATUS.get(s32(u32(data, 0x54)), s32(u32(data, 0x54))),
                "surface_iova": hex(u64(data, 0x58)), "surface_physical": hex(u64(data, 0x60)),
                "attach_swap_id": hex(u32(data, 0x68)),
                "attach_submit_ret": u32(data, 0x6C) & 0x7FFFFFFF,
                "attach_completed": bool(u32(data, 0x6C) >> 31),
                "brightness_sets": u32(data, 0x70), "brightness_deferred": u32(data, 0x74),
                "brightness_failures": u32(data, 0x78), "last_brightness_nits": u32(data, 0x7C)}),
            **({} if version < 3 else {
                "flip_enabled": bool(u32(data, 0x80) & 0xFF),
                "flip_in_flight": bool((u32(data, 0x80) >> 8) & 0xFF),
                "flip_front": (u32(data, 0x80) >> 16) & 0xFF,
                "flip_enable_status": SESSION_STATUS.get(s32(u32(data, 0x84)), s32(u32(data, 0x84))),
                "flips": u32(data, 0x88), "flips_completed": u32(data, 0x8C),
                "flip_waits": u32(data, 0x90), "flip_wait_timeouts": u32(data, 0x94),
                "flip_failures": u32(data, 0x98), "flip_front_draws": u32(data, 0x9C),
                "flip_draws": u32(data, 0xA0), "flip_copy_failures": u32(data, 0xA4),
                "flip_max_wait_us": u64(data, 0xA8), "flip_back_physical": hex(u64(data, 0xB0)),
                "flip_copied_pixels": u64(data, 0xB8)}),
            **({} if version < 4 else {
                "flip_back_iova": hex(u64(data, 0xC0)),
                "flip_degraded": bool(u32(data, 0xC8) & 0xFF),
                "first_failure": FAILURE_KINDS.get((u32(data, 0xC8) >> 8) & 0xFF,
                                                   (u32(data, 0xC8) >> 8) & 0xFF),
                "first_failure_swap_id": hex(u32(data, 0xCC)),
                "first_failure_call_status": s32(u32(data, 0xD0)),
                "first_failure_start_ret": u32(data, 0xD4),
                "first_failure_submit_ret": u32(data, 0xD8) & 0x7FFFFFFF,
                "first_failure_submitted": bool(u32(data, 0xD8) >> 31),
                "first_failure_ms": u32(data, 0xDC)}),
            **({} if version < 5 else owner_v5(data)),
            **({} if version < 6 else owner_v6(data)),
            **({} if version < 7 else owner_v7(data))}


EVENT_KINDS = {1: "send", 2: "reply", 3: "fail", 4: "callback", 5: "crash", 6: "late", 7: "wait entered"}


def owner_v5(data: bytes) -> dict:
    """0.8.4.0: late replies (item 73), the timeline (item 78), the service
    thread's split measurements (item 79), the crash time."""
    events = u32(data, 0xE0)
    timeline = []
    for i in range(min(events, 64)):
        off = 0x100 + 16 * i
        tag = data[off + 8:off + 12].decode("latin-1")
        kind = data[off + 4]
        value = u32(data, off + 12)
        timeline.append({"t_ms": round(u32(data, off) / 100.0, 2),
                         "kind": EVENT_KINDS.get(kind, kind), "tag": tag,
                         "value": s32(value) if kind == 3 else hex(value)})
    return {"events": events, "late_replies": u32(data, 0xE4) & 0xFFFF,
            "late_in_drain": u32(data, 0xE4) >> 16,
            "late_swaps_reused": u32(data, 0xE8) & 0xFFFF,
            "late_submits_accepted": u32(data, 0xE8) >> 16,
            "flip_resyncs": u32(data, 0xEC), "max_lock_wait_us": u32(data, 0xF0),
            "max_sched_late_us": u32(data, 0xF4), "max_record_write_us": u32(data, 0xF8),
            "crash_ms": u32(data, 0xFC), "timeline": timeline}


SNAP_KINDS = {1: "after map batch", 2: "after burst batch", 3: "baseline", 4: "at crash",
              5: "collect", 6: "first D590", 7: "burst control", 8: "timeout stop",
              9: "baseline moved stop"}
V2_LEVELS = {0: "TTBR invalid", 1: "CTE invalid", 2: "STE invalid", 3: "PTE invalid"}
V2_CODES = {1: "write protect", 2: "read protect", 3: "drop protect", 4: "AXI decode",
            5: "AXI error", 6: "fill region", 7: "region protect", 8: "CTRR write protect",
            9: "APF reject", 10: "BPF reject", 11: "STT mismatch", 12: "STT flush",
            13: "external", 14: "illegal SID"}


def dart_fault(bitmap, sid, status, lo, hi):
    code = status & 0xF
    return {"pending": bool(bitmap >> sid & 1), "status": hex(status),
            "code": V2_LEVELS[(status >> 12) & 3] if code == 0 else V2_CODES.get(code, code),
            "write": bool(status & 0x100), "address": hex(hi << 32 | lo)}


def owner_v6(data: bytes) -> dict:
    """Range build: read-only DART snapshots, the range invalidates, the
    DCP-driven unmaps, the burst."""
    snaps = {}
    names = ("dart_baseline", "dart_front_batch", "dart_back_batch", "dart_first_d590",
             "dart_crash", "dart_collect", "dart_burst", "dart_stop")
    for k, name in enumerate(names):
        w = struct.unpack_from("<17I", data, 0x500 + 0x50 * k)
        snaps[name] = None if not w[0] else {
            "taken": w[0], "status": s32(w[1]), "t_ms": round(w[2] / 100.0, 2), "batch": w[3],
            "kind": SNAP_KINDS.get(w[4], w[4]),
            "disp0_bitmap": hex(w[5]), "disp0_block_error": hex(w[6]), "disp0_diag_lock": hex(w[7]),
            "sid0": dart_fault(w[5], 0, w[8], w[9], w[10]),
            "dcp_bitmap": hex(w[11]), "dcp_block_error": hex(w[12]), "dcp_diag_lock": hex(w[13]),
            "sid23": dart_fault(w[11], 23, w[14], w[15], w[16])}
    r = struct.unpack_from("<8I", data, 0x780)
    b = struct.unpack_from("<6I", data, 0x7A0)
    st = struct.unpack_from("<5I", data, 0x7C0)
    unmaps = []
    for k in range(min(u32(data, 0x7E0), 16)):
        w, seq = struct.unpack_from("<2I", data, 0x800 + 8 * k)
        ph = w >> 16
        unmaps.append({"seq": seq, "stream": {0: "dcp sid23", 1: "piodma sid16", 2: "scanout sid0"}.get(w & 0xFF, w & 0xFF),
                       "phase": ["before front batch", "after front batch", "after back batch",
                                 "after first D590"][ph & 0xFF] if (ph & 0xFF) < 4 else ph & 0xFF,
                       "burst_batch": ph >> 8})
    unmaps.sort(key=lambda e: e["seq"])
    return {**snaps, "range_invalidates": r[0], "range_refused": r[1],
            "range_last_start": hex(r[2]), "range_last_end": hex(r[3]),
            "live_slots": hex(r[4]), "whole_sid0_invalidates": r[5], "map_batches": r[6],
            "runtime_unmaps_sid23": r[7] & 0xFFFF, "runtime_unmaps_sid16": r[7] >> 16,
            "burst_enabled": bool(b[0]), "burst_quiet": bool(b[1]), "burst_controls": b[2],
            "burst_batches": b[3], "burst_latched": s32(b[4]), "burst_last": s32(b[5]),
            "stop_reason": {0: None, 1: "invalidate timeout", 2: "DART record left baseline"}.get(st[0], st[0]),
            "stop_chunk": st[1], "stop_stream": st[2], "stop_command": hex(st[3]),
            "stop_elapsed_us": st[4], "unmap_count": u32(data, 0x7E0), "unmaps": unmaps,
            "burst_refusals": u32(data, 0x880),
            "burst_refused_not_admin": u32(data, 0x884), "burst_refused_no_token": u32(data, 0x888),
            "burst_refused_low_level": u32(data, 0x88C), "burst_refused_query_error": u32(data, 0x890)}


def owner_v7(data: bytes) -> dict:
    sources = {0: "other call/wait", 1: "service", 2: "flip wait"}
    count = u32(data, 0x908)
    ring = []
    for i in range(min(count, 256)):
        t, swap, source = struct.unpack_from("<3I", data, 0xA00 + 12 * i)
        ring.append({"dispatch_ms": t / 100.0, "swap_id": hex(swap),
                     "source": sources.get(source, source)})
    snaps = owner_v6(data)
    names = ("dart_baseline", "dart_front_batch", "dart_back_batch", "dart_first_d590",
             "dart_crash", "dart_collect", "dart_burst", "dart_stop")
    for i, name in enumerate(names):
        if snaps[name] is not None:
            st, lo, hi = struct.unpack_from("<3I", data, 0x500 + 0x50 * i + 68)
            snaps[name]["sid16"] = dart_fault(int(snaps[name]["disp0_bitmap"], 16), 16, st, lo, hi)
    hist = list(struct.unpack_from("<41I", data, 0x910))
    return {**{name: snaps[name] for name in names},
            "nominal_frame_us": u32(data, 0x900),
            "nominal_frame_note": "60 Hz only; minimum/idle panel refresh is not established",
            "waits_over_nominal_frame": u32(data, 0x904),
            "wait_histogram_ms": hist, "wait_histogram_last_bucket": ">=40 ms",
            "wait_histogram_sum": sum(hist), "frame_done_count": count,
            "frame_done_dispatch": ring,
            "frame_done_note": "Host callback dispatch time, not firmware send time",
            "record_writes": u32(data, 0x1600), "record_write_total_us": u64(data, 0x1608),
            "collect_sequence": u32(data, 0x1628),
            "worst_service_gap": {"at_us": u64(data, 0x1610),
                "prior_processing_us": u32(data, 0x1618), "prior_record_write_us": u32(data, 0x161C),
                "scheduler_late_us": u32(data, 0x1620), "lock_wait_us": u32(data, 0x1624)}}


def live_check(r: dict, previous: dict | None = None, settled: bool = False) -> dict:
    errors = []
    if r.get("kind") != "owner" or "flips" not in r:
        return {"ok": False, "errors": ["requires a flip-capable owner record"]}
    delta = r["flips"] - r["flips_completed"]
    if delta not in (0, 1) or delta != int(r["flip_in_flight"]):
        errors.append("submitted-completed must be 0 or 1 and equal in-flight")
    if settled and (delta or r["flip_in_flight"]):
        errors.append("settled collect still has an in-flight flip")
    if r["flip_waits"] != r["flips_completed"]:
        errors.append("waits must equal completed")
    for key in ("flip_wait_timeouts", "flip_failures", "flip_copy_failures"):
        if r[key] != 0:
            errors.append(key + " is nonzero")
    if not r["flip_enabled"] or r.get("flip_degraded") or not r["panel_on"]:
        errors.append("flip path must be enabled, nondegraded and panel on")
    if r.get("service_status") != "ok" or r.get("crash_ms", 0) or r.get("stop_reason"):
        errors.append("service failed, crashed or stopped")
    if r.get("first_failure") not in (None, "none"):
        errors.append("a first failure is recorded")
    if r["flips_completed"] == 0:
        errors.append("no completed flips")
    if previous is None and not settled:
        errors.append("live acceptance requires a previous collect to establish progress")
    if previous is not None and r["flips_completed"] <= previous.get("flips_completed", 0):
        errors.append("completed must increase against previous collect")
    if "wait_histogram_sum" in r and r["wait_histogram_sum"] != r["flip_waits"]:
        errors.append("wait histogram does not account for every wait")
    baseline = r.get("dart_baseline")
    if r.get("owner_version", 0) >= 7:
        for key in ("dart_baseline", "dart_front_batch", "dart_back_batch", "dart_first_d590", "dart_collect"):
            if r.get(key) is None:
                errors.append(key + " is missing")
        if not r.get("collect_sequence"):
            errors.append("no explicit fresh collect sequence")
    if baseline is not None:
        fields = ("disp0_bitmap", "disp0_block_error", "disp0_diag_lock", "sid0",
                  "dcp_bitmap", "dcp_block_error", "dcp_diag_lock", "sid23", "sid16")
        if baseline.get("status") != 0:
            errors.append("DART baseline read failed")
        for key in ("dart_front_batch", "dart_back_batch", "dart_first_d590", "dart_crash", "dart_collect", "dart_stop"):
            snap = r.get(key)
            if snap is not None and (snap.get("status") != 0 or any(snap.get(f) != baseline.get(f) for f in fields)):
                errors.append(key + " changed from DART baseline or failed to read")
    return {"ok": not errors, "errors": errors, "in_flight_delta": delta,
            "progress_checked": previous is not None, "settled": settled}


def decode(data: bytes) -> dict:
    if len(data) < FIXED:
        raise ValueError(f"record is {len(data)} bytes, needs {FIXED}")
    magic, version, total, arm = struct.unpack_from("<IIII", data, 0)
    if magic != MAGIC or version != 1:
        raise ValueError(f"not an AppleDisplayDirectSessionV1 record ({magic:#x} v{version})")
    if total != len(data):
        raise ValueError(f"record says {total} bytes, got {len(data)}")
    out = {
        "gate": ARMS.get(arm, hex(arm)),
        "platform_status": PLATFORM_STATUS.get(s32(u32(data, 0x10)), s32(u32(data, 0x10))),
        "probe": {"status": s32(u32(data, 0x14)), "cpu_control": hex(u32(data, 0x18)),
                  "i2a_control": hex(u32(data, 0x1C)), "a2i_control": hex(u32(data, 0x20))},
        "start_status": SESSION_STATUS.get(s32(u32(data, 0x24)), s32(u32(data, 0x24))),
        "service": {"status": SESSION_STATUS.get(s32(u32(data, 0x28)), s32(u32(data, 0x28))),
                    "rounds": u32(data, 0x2C), "messages": u32(data, 0x30)},
        "memory": {"allocations": u32(data, 0x34), "tables": u32(data, 0x38),
                   "bytes": u64(data, 0x3C)},
        "gate_us": u64(data, 0x44),
        "streams": {},
    }
    for i, name in enumerate(STREAMS):
        o = 0x4C + 0x28 * i
        out["streams"][name] = {
            "attach": s32(u32(data, o)), "tcr": hex(u32(data, o + 4)),
            "ttbr": hex(u32(data, o + 8)), "pa_width": u32(data, o + 12),
            "root": hex(u64(data, o + 16)), "invalidations": u32(data, o + 24),
            "invalidate_failures": u32(data, o + 28)}
    if u32(data, 0x320):
        def swap(o):
            return {"swap_id": hex(u32(data, o)),
                    "status": SESSION_STATUS.get(s32(u32(data, o + 4)), s32(u32(data, o + 4))),
                    "call_status": s32(u32(data, o + 8)), "start_ret": u32(data, o + 12),
                    "submit_ret": u32(data, o + 16), "submitted": bool(u32(data, o + 20)),
                    "completed": bool(u32(data, o + 24)), "start_us": u64(data, o + 32),
                    "submit_us": u64(data, o + 40), "complete_us": u64(data, o + 48)}
        sl = [u32(data, 0x320 + 4 * i) for i in range(9)]
        out["sleep"] = {
            "status": SESSION_STATUS.get(s32(sl[1]), s32(sl[1])),
            "nits_before": sl[2], "restore_nits": sl[3], "hold_reports": sl[4],
            "hold_min_nits": sl[5], "hold_last_nits": sl[6], "after_reports": sl[7],
            "nits_after": sl[8],
            "scanout": {"iova": hex(u64(data, 0x344)), "length": hex(u64(data, 0x34C)),
                        "width": u32(data, 0x354), "height": u32(data, 0x358),
                        "stride": u32(data, 0x35C)},
            "blank": swap(0x360), "restore": swap(0x398),
        }
        pl = [u32(data, 0x3E4 + 4 * i) for i in range(5)]
        out["sleep"]["powerlog"] = {"millinits_before": pl[0], "hold_reports": pl[1],
                                    "hold_min_millinits": pl[2], "after_reports": pl[3],
                                    "after_last_millinits": pl[4]}
        out["sleep"]["backlight_off_seen"] = (sl[4] > 0 and sl[5] == 0) or (pl[1] > 0 and pl[2] == 0)
        out["sleep"]["backlight_back_seen"] = (sl[7] > 0 and sl[8] > 0) or (pl[3] > 0 and pl[4] > 0)
    syslog_len = u32(data, 0x3FC)
    if FIXED + syslog_len != total:
        raise ValueError("syslog length does not match the record size")
    syslog = data[FIXED:FIXED + syslog_len]
    out["syslog"] = {"bytes": syslog_len, "strings": syslog_strings(syslog)[:64]}
    if u32(data, 0xC4) != 1:
        out["session"] = None
        return out
    flags = u32(data, 0xD8)
    step = u32(data, 0xC8)
    status = s32(u32(data, 0xCC))
    sess = {
        "step": STEPS[step] if step < len(STEPS) else step, "step_index": step,
        "status": SESSION_STATUS.get(status, status), "status_code": status,
        "cause": s32(u32(data, 0xD0)), "first_busy_slot": hex(u32(data, 0xD4)),
        "started": bool(flags & 1), "crashed": bool(flags & 2),
        "serviceable": bool(flags & 4), "stopped_early": bool(flags & 8),
        "cpu_writes_refused": u32(data, 0xDC),
        "step_us": {STEPS[i]: u64(data, 0xE4 + 8 * i) for i in range(13)
                    if i <= step},
    }
    o = 0x14C
    rt = [u32(data, o + 4 * i) for i in range(15)]
    sess["rtkit"] = {
        "boot_step": rt[0], "hello": f"{rt[1] & 0xFFFF}..{rt[1] >> 16}",
        "poll_attempts": rt[2], "rx": rt[3], "tx": rt[4],
        "iop_power": hex(rt[5]), "ap_power": hex(rt[6]), "ap_acked": bool(rt[7]),
        "optional_failed": hex(rt[8]), "inherited_buffers": hex(rt[9]),
        "unexpected_mgmt": rt[10], "last_unexpected_type": hex(rt[11]),
        "cpu_control": hex(rt[12]), "cpu_status": hex(rt[13]), "epmap_rounds": rt[14],
        "endpoints": endpoints([u32(data, o + 0x3C + 4 * i) for i in range(8)]),
        "last_rx": hex(u64(data, o + 0x5C)), "last_tx": hex(u64(data, o + 0x64)),
        "buffers": {},
    }
    for i, name in enumerate(BUFFERS):
        b = 0x1B8 + 0x10 * i
        sess["rtkit"]["buffers"][name] = {
            "iova": hex(u64(data, b)), "size": hex(u32(data, b + 8)),
            "placed_by_firmware": bool(u32(data, b + 12))}
    o = 0x1F8
    afk = [u32(data, o + 4 * i) for i in range(9)]
    sess["afk"] = {"started": bool(afk[0]), "stride": hex(afk[1]), "messages": afk[2],
                   "init_ack_missing": afk[3], "errors": afk[4],
                   "first_error": s32(afk[5]), "entries": afk[6],
                   "last_channel": afk[7], "last_type": hex(afk[8]),
                   "first_error_payload": hex(u64(data, o + 0x24))}
    sess["remote_alloc_messages"] = u32(data, 0x224)
    sess["foreign_messages"] = u32(data, 0x228)
    sess["iomfb_messages_outside_wait"] = u32(data, 0x22C)
    o = 0x230
    d = [u32(data, o + 4 * i) for i in range(11)]
    sess["dcpep"] = {
        "initialized": bool(d[0]), "init_status": s32(d[1]), "init_messages": d[2],
        "init_ignored": d[3], "callbacks_seen": d[4], "callbacks_declined": d[5],
        "last_declined": tag(data[o + 0x18:o + 0x1C]), "foreign": d[7],
        "unrecognised": d[8], "abandoned_calls": d[9], "channel_dirty": bool(d[10]),
        "init_elapsed_us": u64(data, o + 0x2C),
        "set_shmem": hex(u64(data, o + 0x34)),
        "init_first": hex(u64(data, o + 0x3C)), "init_last": hex(u64(data, o + 0x44)),
        "last_callbacks": [tag(data[o + 0x4C + 4 * i:o + 0x50 + 4 * i]) for i in range(8)],
    }
    o = 0x2A4
    c = [u32(data, o + 4 * i) for i in range(len(CLIENT))]
    sess["client"] = dict(zip(CLIENT, c))
    for k in ("start_status", "boot_status"):
        sess["client"][k] = s32(sess["client"][k])
    sess["buffers"] = {"mapped": u32(data, 0x304), "failures": u32(data, 0x308),
                       "last_failure": s32(u32(data, 0x30C))}
    sess["shmem"] = {"iova": hex(u64(data, 0x310)), "size": hex(u32(data, 0x318))}
    # 0.8.2.0 (item 72): ms from the session start at which the DCP crashed.
    sess["crash_ms"] = u32(data, 0x31C)
    sess["system_endpoint"] = {"announces": u32(data, 0x3D0), "powerlog_channel": u32(data, 0x3D4),
                               "mnits_reports": u32(data, 0x3D8), "last_millinits": u32(data, 0x3DC),
                               "parse_errors": u32(data, 0x3E0)}
    out["session"] = sess
    return out


def verdict(r: dict) -> tuple:
    s = r.get("session")
    if r["platform_status"] != "ok":
        return "fail", f"platform: {r['platform_status']}"
    if s is None:
        return "fail", "no session"
    if s["cpu_writes_refused"]:
        return "fail", "the core refused a CPU write"
    if s["crashed"]:
        return "fail", "DCP crashed"
    if s["status"] != "ok":
        return "fail", f"session stopped at {s['step']}: {s['status']} (cause {s['cause']})"
    if r["gate"] == "5b":
        if not (s["stopped_early"] and s["step"] == "power" and s["rtkit"]["ap_acked"]):
            return "fail", "5b did not stop powered at the RTKit step"
        return "pass", "RTKit awake and powered; no application endpoint"
    if r["gate"] == "5d":
        sl = r.get("sleep")
        if not sl:
            return "fail", "5d record has no sleep section"
        if not (s["started"] and s["step"] == "running"):
            return "fail", "5d did not finish the IOMFB start"
        for name in ("blank", "restore"):
            w = sl[name]
            if not w["submitted"]:
                return "fail", (f"{name} swap not accepted: {w['status']} "
                                f"(call {w['call_status']}, start {w['start_ret']}, submit {w['submit_ret']})")
        if sl["status"] != "ok":
            return "fail", f"screen sleep stopped: {sl['status']}"
        notes = []
        if not (sl["blank"]["completed"] and sl["restore"]["completed"]):
            notes.append("a swap completion (D590) was not seen")
        if not sl["backlight_off_seen"]:
            notes.append("no 0-nit report while blank")
        if not sl["backlight_back_seen"]:
            notes.append("no brightness report after the restore")
        return "pass", "blank and restore accepted" + ("; " + ", ".join(notes) if notes else "")
    if r["gate"] == "6":
        if not (s["started"] and s["step"] == "running"):
            return "fail", "gate 6 did not finish the IOMFB start"
        return "pass", "panel owner started (see AppleDisplayDirectOwnerV1 for power cycles)"
    if r["gate"] == "7":
        if not (s["started"] and s["step"] == "running"):
            return "fail", "gate 7 did not finish the IOMFB start"
        return "pass", ("panel owner started (AppleDisplayDirectOwnerV1 says whether "
                        "Windows' buffer is attached and counts brightness sets)")
    if r["gate"] == "5c":
        cl = s["client"]
        if not (s["started"] and s["step"] == "running" and cl["start_complete"]
                and cl["is_main_display"] and cl["boot_ok"]):
            return "fail", "5c did not finish the IOMFB start"
        return "pass", "IOMFB started through A412"
    return "fail", f"unknown gate {r['gate']}"


def flatten_expect(r: dict) -> dict:
    s = r.get("session") or {}
    return {
        "gate": r["gate"], "verdict": r["verdict"],
        "step": s.get("step_index"), "status": s.get("status_code"),
        "stopped_early": s.get("stopped_early"),
        "crashed": s.get("crashed"), "crash_ms": s.get("crash_ms"),
        "start_complete": bool(s.get("client", {}).get("start_complete")),
        "afk_entries": s.get("afk", {}).get("entries"),
        "callbacks_seen": s.get("dcpep", {}).get("callbacks_seen"),
        "remote_alloc": s.get("remote_alloc_messages"),
        "allocations": r["memory"]["allocations"],
        "service_messages": r["service"]["messages"],
        "blank_completed": (r.get("sleep") or {}).get("blank", {}).get("completed"),
        "restore_completed": (r.get("sleep") or {}).get("restore", {}).get("completed"),
        "nits_before": (r.get("sleep") or {}).get("nits_before"),
        "hold_min_nits": (r.get("sleep") or {}).get("hold_min_nits"),
        "nits_after": (r.get("sleep") or {}).get("nits_after"),
        "backlight_off_seen": (r.get("sleep") or {}).get("backlight_off_seen"),
        "hold_min_millinits": ((r.get("sleep") or {}).get("powerlog") or {}).get("hold_min_millinits"),
        "after_last_millinits": ((r.get("sleep") or {}).get("powerlog") or {}).get("after_last_millinits"),
        "mnits_reports": (s.get("system_endpoint") or {}).get("mnits_reports"),
    }


def load(path: str) -> bytes:
    raw = Path(path).read_bytes() if path != "-" else sys.stdin.buffer.read()
    text = raw.strip()
    if text and all(chr(c) in "0123456789abcdefABCDEF \r\n\t" for c in text):
        return bytes.fromhex(text.decode("ascii"))
    return raw


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("record")
    ap.add_argument("--expect")
    ap.add_argument("--live", action="store_true")
    ap.add_argument("--previous", help="previous owner binary/hex record")
    ap.add_argument("--settled", action="store_true")
    args = ap.parse_args()
    raw = load(args.record)
    if len(raw) >= 4 and u32(raw, 0) == OWNER_MAGIC:
        r = decode_owner(raw)
        if args.live or args.settled:
            previous = decode_owner(load(args.previous)) if args.previous else None
            r["live_check"] = live_check(r, previous, args.settled)
            print(json.dumps(r, indent=1))
            return 0 if r["live_check"]["ok"] else 1
        if args.expect:
            want = json.loads(Path(args.expect).read_text())
            bad = {k: (v, r.get(k)) for k, v in want.items() if r.get(k) != v}
            if bad:
                print(json.dumps({"mismatch": bad}, indent=1), file=sys.stderr)
                return 1
            print(f"{args.record}: matches {args.expect} (owner)")
            return 0
        print(json.dumps(r, indent=1))
        return 0
    r = decode(raw)
    r["verdict"], r["reason"] = verdict(r)
    if args.expect:
        want = json.loads(Path(args.expect).read_text())
        got = flatten_expect(r)
        got["syslog_contains"] = want.get("syslog_contains") if any(
            want.get("syslog_contains", "\0") in x for x in r["syslog"]["strings"]) else None
        bad = {k: (v, got.get(k)) for k, v in want.items() if got.get(k) != v}
        if bad:
            print(json.dumps({"mismatch": bad}, indent=1), file=sys.stderr)
            return 1
        print(f"{args.record}: matches {args.expect} ({r['gate']} {r['verdict']})")
        return 0
    print(json.dumps(r, indent=1))
    return 0


if __name__ == "__main__":
    sys.exit(main())
