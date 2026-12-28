#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Decode AppleDisplayDirectCrashlogV1 (the J813 DCP's RTKit crashlog, copied
read-only by AppleDisplay: arm 'D13L' or capture-on-crash), or a raw crashlog
region read from the hypervisor.

Record layout: common/display/AppleDisplayDirectSessionCore.h,
asi_direct_crashlog_record(). Version 1 (0.8.3.0, 0.8.4.0) has a 0x80-byte
header; version 2 (failure model items 80-86) a 0x100-byte header that adds
the layout, the re-read result and the display DARTs' error registers, and
(items 88-95, the owner's crash capture) a tail after the kept bytes: the
last 8 syslog lines from our syslog buffer and the last ep 0x20 records from
our AFK RX ring, as fixed windows clipped to our buffers. The tail's
DCP-written queue sizes are checked here against the ring bound; a record
whose size runs past it is refused (not shown).

The kept bytes are either a bare RTKit log, as Linux reads it
(drivers/soc/apple/rtkit-crashlog.c) and m1n1 (proxyclient/m1n1/fw/asc/
crash.py): a 0x20-byte header {'CLHE', version, size, flags, 16 bytes}, then
sections {fourcc, u32, flags, len including this 16-byte header} up to a
'CLHE' footer; or, on the J813 firmware (boot 109), a 'CLGH' container:
{tag, version, size, name, entry count}, then 24-byte entries {tag, 3 words,
offset, length} from +20, offsets relative to the container, each entry a
container or a log. Containers are walked with the driver's rules (items
81, 82): the first error ends the walk and is reported with the driver's
status names. Fourccs are big-endian character codes stored as little-endian
u32 ('CLHE' is the bytes "EHLC", 'CLGH' "HGLC").

Input: the raw record; a raw region (starts with 'CLGH' or 'CLHE'); a text
file holding either as base64; or the JSON crashlog-read.ps1 printed (gzip +
base64 in "gz_b64", checked against "sha256"). Anything else is refused.

Output: JSON (default), or --text: the panic strings, versions, call stacks
and every mailbox history with times. With --expect FILE, every key in FILE
must equal the flattened result (the value of "panic_contains" need only be
contained in the panic text); exit 1 if not.

usage: decode-apple-display-direct-crashlog.py INPUT [--text] [--expect FILE]
"""
import argparse
import base64
import binascii
import gzip
import hashlib
import json
import re
import struct
import sys
from pathlib import Path

MAGIC = 0x4C43384A  # "J8CL"
HEADERS = {1: 0x80, 2: 0x100, 3: 0x180}
CLHE = 0x434C4845
CLGH = 0x434C4748
STATUS = {0: "ok", -300: "argument", -301: "count", -302: "memory", -305: "map",
          -306: "no_log_header", -307: "unsupported", -308: "not_found",
          -309: "ambiguous", -310: "incomplete", -311: "size", -312: "os_ram"}
SOURCES = {1: "dump arm D13L", 2: "owner crash"}
LAYOUTS = {0: "none", 1: "CLHE", 2: "CLGH"}
FLAGS = {0x01: "footer", 0x02: "Cstr", 0x04: "Cver", 0x08: "Ctim", 0x10: "Cmbx",
         0x20: "Crg8", 0x40: "Ccst", 0x80: "other entry"}
SECTION_FLAGS = {"Cstr": 0x02, "Cver": 0x04, "Ctim": 0x08, "Cmbx": 0x10, "Crg8": 0x20,
                 "Ccst": 0x40}
CLGH_HEADER, CLGH_ENTRY = 20, 24
MAX_ENTRIES, MAX_TOTAL, MAX_DEPTH = 16, 64, 3
# Item 86: T8110 ERROR bits. Linux apple-dart.c DART_T8110_ERROR_* (bits
# 0-5, flag 31, stream 27:20); the rest as m1n1 hw/dart8110.py R_ERROR names.
DARTS = (("disp0", "0x286300000, sid 0 scanout, sid 16 piodma"),
         ("dcp", "0x286340000, sid 23 DCP"))
DART_CODES = {0: "NO_TTBR", 1: "NO_PGD", 2: "NO_PMD", 3: "NO_PTE", 4: "WRITE_FAULT",
              5: "READ_FAULT", 6: "AXI_DECODE", 7: "AXI_ERROR", 8: "CTRR_WRITE_PROTECT",
              9: "DROP_PROTECT", 10: "APF_REJECT", 11: "STT_MISMATCH", 12: "STT_FLUSH",
              13: "EXTERNAL", 14: "BPF_REJECT"}
# v2.2+ per-sid exception status: code 3:0, level 13:12, write bit 8
# (e50ba38 apple-dart.c:167-180, names :3735-3783).
V2_CODES = {1: "write protect", 2: "read protect", 3: "drop protect", 4: "AXI decode",
            5: "AXI error", 6: "fill region", 7: "region protect", 8: "CTRR write protect",
            9: "APF reject", 10: "BPF reject", 11: "STT mismatch", 12: "STT flush",
            13: "external", 14: "illegal SID"}
V2_LEVELS = {0: "TTBR invalid", 1: "CTE invalid", 2: "STE invalid", 3: "PTE invalid"}
TICK_HZ = 24_000_000  # ASC timebase, assumed for the "before the crash" column
# Items 88-95: the owner's tail (asi_direct_crashlog_tail in the session core).
TAIL_SIZE = 0x1760
LINE_WINDOW, RECORD_WINDOW, UNREAD_WINDOW = 0x120, 0x100, 0x200
SYSLOG_STATUS = {0: "ok", -306: "no_init", -307: "placed", -310: "none"}
RING_STATUS = {0: "ok", -310: "none"}
LINE_FLAGS = {1: "outside", 2: "reused", 4: "past entries", 8: "backwards"}
QE_MAGIC = 0x20504F49  # "IOP " (Linux afk.c)


def u32(b, o):
    return struct.unpack_from("<I", b, o)[0]


def s32(b, o):
    return struct.unpack_from("<i", b, o)[0]


def u64(b, o):
    return struct.unpack_from("<Q", b, o)[0]


def fourcc(v):
    return v.to_bytes(4, "big").decode("latin-1")


def cstring(b):
    return b.split(b"\0", 1)[0].decode("utf-8", "replace")


def is_input(data):
    return len(data) >= 4 and u32(data, 0) in (MAGIC, CLGH, CLHE)


def load(path):
    raw = Path(path).read_bytes()
    if is_input(raw):
        return raw
    text = raw.decode("ascii", "replace").strip()
    if text.startswith("{"):
        j = json.loads(text.splitlines()[0] if "\n" in text else text)
        if not j.get("gz_b64"):
            raise ValueError("JSON without gz_b64: " + text[:200])
        data = gzip.decompress(base64.b64decode(j["gz_b64"]))
        if j.get("sha256") and hashlib.sha256(data).hexdigest() != j["sha256"].lower():
            raise ValueError("value hash differs from what the guest reported")
    else:
        try:
            data = base64.b64decode(text, validate=True)
        except (binascii.Error, ValueError):
            data = b""
    if not is_input(data):
        raise ValueError("not a J8CL record, a CLGH/CLHE region, base64 of one, "
                         "or crashlog-read.ps1 JSON")
    return data


def regs(p):
    if len(p) < 0x350:
        return {"error": f"Crg8 too small: {len(p):#x}"}
    x = struct.unpack_from("<31Q", p, 8)
    sp, pc, psr, cpacr, fpsr, fpcr = struct.unpack_from("<6Q", p, 8 + 31 * 8)
    tail = 8 + 37 * 8 + 64 * 8
    far, _, esr, _ = struct.unpack_from("<4Q", p, tail)
    return {"pc": hex(pc), "sp": hex(sp), "psr": hex(psr), "esr": hex(esr),
            "far": hex(far), "cpacr": hex(cpacr), "fpsr": hex(fpsr), "fpcr": hex(fpcr),
            "x": [hex(v) for v in x]}


def mailbox(p):
    """Cmbx: 16 bytes, type @16, @20, index @24, 24-byte entries from 28."""
    if len(p) < 28:
        return {"error": f"Cmbx too small: {len(p):#x}"}
    out = {"header": [hex(v) for v in struct.unpack_from("<4I", p, 0)],
           "mailbox_type": u32(p, 16), "unk": u32(p, 20), "index": u32(p, 24),
           "entries": []}
    for off in range(28, len(p) - 23, 24):
        ep, msg, ts = struct.unpack_from("<QQI", p, off)
        out["entries"].append({"endpoint": hex(ep), "message": hex(msg), "timestamp": hex(ts)})
    return out


def call_stack(p):
    """Ccst (m1n1 CrashCcst): task, u32, frames up to the first 0."""
    if len(p) < 8:
        return {"error": f"Ccst too small: {len(p):#x}"}
    frames = []
    for off in range(8, len(p) - 7, 8):
        v = u64(p, off)
        if not v:
            break
        frames.append(hex(v))
    return {"task": u32(p, 0), "unk": hex(u32(p, 4)), "frames": frames}


def tasks(p):
    """Crtk (m1n1 CrtkEntry): id u16, flags u16, ..., ptr @16, ptr_count @40,
    name[0x1c] @44, ptrs[ptr_count]."""
    out, off = [], 0
    while off + 72 <= len(p):
        tid, flags = struct.unpack_from("<HH", p, off)
        count = u32(p, off + 40)
        name = p[off + 44:off + 72].split(b"\0", 1)[0]
        if count > 64 or off + 72 + 8 * count > len(p) or not name:
            break
        out.append({"id": tid, "flags": hex(flags), "name": name.decode("latin-1"),
                    "stack": [hex(v) for v in struct.unpack_from(f"<{count}Q", p, off + 72)]})
        off += 72 + 8 * count
    return out


def version_text(p):
    """Cver: uuid(16), then the text; v0x303 logs put a u64 first (text @24)."""
    text, at = cstring(p[16:]), 16
    if not text and len(p) > 24:
        text, at = cstring(p[24:]), 24
    short = text
    m = re.search(r'"DisplayName"\s*:\s*"([^"]*)"', text)
    if m:
        short = m.group(1)
    return text, at, short


def crashlog(b):
    """One RTKit log, bare rules (item 76)."""
    if len(b) < 0x20 or u32(b, 0) != CLHE:
        return {"error": "no CLHE header", "first_bytes": b[:32].hex()}
    size = u32(b, 8)
    owner = u32(b, 0x1C)
    out = {"version": hex(u32(b, 4)), "size": size, "flags": hex(u32(b, 12)),
           "owner": fourcc(owner) if owner else "", "sections": [], "panic": [],
           "footer": False, "mailboxes": []}
    if size < 0x20 or size > len(b):
        out["error"] = f"header size {size:#x} outside 0x20..{len(b):#x}"
        return out
    off = 0x20
    while off < size:
        if size - off < 16:
            out["error"] = f"truncated section header at {off:#x}"
            break
        tag, length = u32(b, off), u32(b, off + 12)
        name = fourcc(tag)
        if tag == CLHE:
            out["footer"] = True
            out["footer_offset"] = hex(off)
            out["footer_equals_header"] = size - off == 0x20 and b[off:off + 0x20] == b[:0x20]
            break
        if length < 16 or length > size - off:
            out["error"] = f"section {name} at {off:#x} has length {length:#x}"
            break
        p = b[off + 16:off + length]
        sec = {"type": name, "offset": hex(off), "length": length,
               "flags": hex(u32(b, off + 8))}
        if name == "Cstr" and len(p) >= 4:
            text = cstring(p[4:])
            sec.update(id=hex(u32(p, 0)), text=text)
            out["panic"].append(text.rstrip("\r\n"))
        elif name == "Cver" and len(p) >= 16:
            text, at, short = version_text(p)
            sec.update(uuid=p[:16].hex(), text=text, text_offset=at)
            if at == 24:
                sec["word"] = hex(u64(p, 16))
            out.setdefault("firmware", text)
            out.setdefault("firmware_short", short)
        elif name == "Ctim" and len(p) >= 8:
            sec.update(time=u64(p, 0))
            out.setdefault("time", u64(p, 0))
        elif name == "Crg8":
            sec.update(regs(p))
            out["regs"] = {k: v for k, v in sec.items()
                           if k not in ("type", "offset", "length", "flags")}
        elif name == "Cmbx":
            m = mailbox(p)
            sec["mailbox"] = m
            out["mailboxes"].append(m)
            out.setdefault("mailbox", m)
        elif name == "Ccst":
            sec["call_stack"] = call_stack(p)
            out.setdefault("call_stack", sec["call_stack"])
        elif name == "Crtk":
            sec["tasks"] = tasks(p)
            out["tasks"] = sec["tasks"]
        elif name == "CasC" and len(p) >= 48:
            sec.update(dict(zip(("l2c_err_sts", "l2c_err_adr", "l2c_err_inf", "lsu_err_sts",
                                 "fed_err_sts", "mmu_err_sts"),
                                (hex(v) for v in struct.unpack_from("<6Q", p, 0)))))
        else:
            sec["head"] = p[:64].hex()
        out["sections"].append(sec)
        off += length
    cs = out.get("call_stack")
    if cs and "tasks" in out:
        named = [t["name"] for t in out["tasks"] if t["id"] == cs.get("task")]
        out["crashed_task"] = named[0] if named else None
    return out


class Walk:
    """Items 80-82, the driver's rules: asi_direct_crashlog_parse()."""

    def __init__(self, b):
        self.b = b
        self.entries = 0
        self.depth = 0
        self.flags = 0
        self.logs = []

    def log(self, base, avail, nested):
        b = self.b
        if avail < 0x20:
            return "size", f"log at {base:#x}: {avail:#x} bytes, under a 0x20 header"
        size = u32(b, base + 8)
        if size < 0x20 or size > avail:
            return "size", f"log at {base:#x}: size {size:#x} outside 0x20..{avail:#x}"
        off, footer, flags = 0x20, False, 0
        while off < size:
            if size - off < 16:
                return "size", f"log at {base:#x}: truncated section header at +{off:#x}"
            tag, length = u32(b, base + off), u32(b, base + off + 12)
            if tag == CLHE:
                if nested and size - off != 0x20:
                    return "size", (f"log at {base:#x}: footer at +{off:#x}, "
                                    f"not at size - 0x20 (+{size - 0x20:#x})")
                if nested and b[base + off:base + off + 0x20] != b[base:base + 0x20]:
                    return "incomplete", f"log at {base:#x}: footer differs from header (torn)"
                footer = True
                flags |= 0x01
                break
            if length < 16 or length > size - off:
                return "size", (f"log at {base:#x}: section {fourcc(tag)} at +{off:#x} "
                                f"has length {length:#x}")
            flags |= SECTION_FLAGS.get(fourcc(tag), 0)
            off += length
        if nested and not footer:
            return "incomplete", f"log at {base:#x}: no footer"
        c = crashlog(b[base:base + size])
        c["offset"] = hex(base)
        self.logs.append(c)
        self.flags |= flags
        return "ok", None

    def container(self, base, avail, depth, parent):
        b = self.b
        if depth > MAX_DEPTH:
            return "unsupported", f"container at {base:#x} is {depth} deep (max {MAX_DEPTH})"
        self.depth = max(self.depth, depth)
        if avail < CLGH_HEADER:
            return "size", f"container at {base:#x}: {avail:#x} bytes, under its header"
        size, count = u32(b, base + 8), u32(b, base + 16)
        node = {"offset": hex(base), "version": hex(u32(b, base + 4)), "size": hex(size),
                "name": fourcc(u32(b, base + 12)), "count": count, "entries": []}
        parent.append(node)
        if count > MAX_ENTRIES:
            return "count", f"container at {base:#x}: {count} entries (max {MAX_ENTRIES})"
        table = CLGH_HEADER + count * CLGH_ENTRY
        if size < table or size > avail:
            return "size", f"container at {base:#x}: size {size:#x} outside {table:#x}..{avail:#x}"
        spans = []
        for i in range(count):
            tag, w1, w2, w3, off, length = struct.unpack_from(
                "<6I", b, base + CLGH_HEADER + i * CLGH_ENTRY)
            self.entries += 1
            if self.entries > MAX_TOTAL:
                return "count", f"more than {MAX_TOTAL} entries in the tree"
            ent = {"tag": fourcc(tag), "words": [hex(w1), hex(w2), hex(w3)],
                   "offset": hex(base + off), "length": hex(length)}
            node["entries"].append(ent)
            if off < table or off > size or length == 0 or length > size - off:
                return "size", (f"entry {fourcc(tag)} of {base:#x}: +{off:#x} len {length:#x} "
                                f"outside {table:#x}..{size:#x}")
            for o_off, o_len in spans:
                if off < o_off + o_len and o_off < off + length:
                    return "ambiguous", f"entry {fourcc(tag)} of {base:#x} overlaps another"
            spans.append((off, length))
            at = base + off
            kind = u32(b, at) if length >= 4 else 0
            if kind == CLGH:
                ent["container"] = []
                status = self.container(at, length, depth + 1, ent["container"])
            elif kind == CLHE:
                status = self.log(at, length, True)
                ent["log"] = len(self.logs) - 1 if status[0] == "ok" else None
            else:
                ent["other"] = b[at:at + 32].hex()
                self.flags |= 0x80
                status = ("ok", None)
            if status[0] != "ok":
                return status
        return "ok", None


def walk(b):
    """The layout at offset 0, walked like the driver walks it."""
    w = Walk(b)
    out = {"layout": "none", "walk_status": "no_log_header", "walk_error": None,
           "top_size": None, "top_version": None, "entries": 0, "depth": 0, "tree": [],
           "logs": []}
    if len(b) < 4 or u32(b, 0) not in (CLHE, CLGH):
        out["walk_error"] = "neither 'CLHE' nor 'CLGH' at offset 0: " + b[:32].hex()
        return out
    if u32(b, 0) == CLHE:
        out["layout"] = "CLHE"
        if len(b) < 0x20:
            out["walk_error"] = "shorter than a CLHE header"
            return out
        out["top_version"], out["top_size"] = hex(u32(b, 4)), hex(u32(b, 8))
        status, error = w.log(0, len(b), False)
        out["bare"] = crashlog(b)
    else:
        out["layout"] = "CLGH"
        if len(b) >= CLGH_HEADER:
            out["top_version"], out["top_size"] = hex(u32(b, 4)), hex(u32(b, 8))
        status, error = w.container(0, len(b), 1, out["tree"])
    if status == "ok" and not w.flags & (0x02 | 0x20):
        status, error = "incomplete", "no log holds a Cstr or a Crg8 section"
    out.update(walk_status=status, walk_error=error, entries=w.entries, depth=w.depth,
               logs=w.logs, shape=[n for bit, n in FLAGS.items() if w.flags & bit])
    return out


def shown(b):
    """Bytes as text for a person: printable ASCII as is, the rest escaped."""
    return "".join(chr(c) if 0x20 <= c < 0x7F and c != 0x5C else f"\\x{c:02x}" for c in b)


def ring_record(w, off, ring, noted=None):
    """A queue entry {magic, size, channel, type} at ring offset `off` in a
    saved window. Its size is DCP's: one that runs past the ring bound is
    refused and its bytes are not shown (item 93)."""
    if len(w) < 16:
        return {"state": "outside"}
    magic, size, channel, kind = struct.unpack_from("<4I", w, 0)
    rec = {"size": size, "channel": channel, "type": kind}
    if magic != QE_MAGIC:
        rec["state"] = "overwritten" if noted else "no queue header"
        return rec
    if size > ring - off - 16:
        rec["state"] = "refused"
        rec["error"] = (f"DCP-written size {size:#x} at ring offset {off:#x} runs past the "
                        f"ring bound {ring:#x}")
        return rec
    if noted is not None and (size, channel, kind) != noted:
        rec["state"] = "overwritten"
        return rec
    payload = w[16:16 + size]
    rec.update(state="ok", saved=len(payload), payload=payload.hex(),
               strings=[s.decode("latin-1") for s in re.findall(rb"[ -~]{4,}", payload)])
    if len(payload) < size:
        rec["cut"] = True  # the window ends first
    return rec


def unread(w, start, limit, ring, stride, wrapped):
    """Records DCP wrote that we never drained, walked inside one window."""
    out, pos = [], 0
    end = min(limit, len(w))
    while pos + 16 <= end:
        off = start + pos
        magic, size = struct.unpack_from("<2I", w, pos)
        if magic == QE_MAGIC and off + 16 + size > ring and wrapped and off != 0:
            break  # a wrap marker: DCP went on at offset 0 (rx_peek)
        rec = ring_record(w[pos:], off, ring)
        rec["offset"] = hex(off)
        out.append(rec)
        if rec["state"] != "ok":
            break
        pos += (16 + size + stride - 1) // stride * stride
    return out


def tail(t):
    st = s32(t, 0)
    msg_size = u32(t, 0x10)
    sy = {"status": SYSLOG_STATUS.get(st, st), "buffer": u32(t, 4), "inits": u32(t, 8),
          "entries": u32(t, 0x0C), "msg_size": msg_size, "logs": u32(t, 0x14),
          "backwards": u32(t, 0x18), "lines": []}
    for k in range(min(u32(t, 0x1C), 8)):
        o = 0x20 + k * 0x140
        index, seq, off, saved, flags = struct.unpack_from("<5I", t, o)
        w = t[o + 0x20:o + 0x20 + min(saved, LINE_WINDOW)]
        text = w[0x20:0x20 + msg_size].split(b"\0", 1)[0] if len(w) > 0x20 else b""
        sy["lines"].append({
            "index": index, "log": seq, "offset": None if off == 0xFFFFFFFF else hex(off),
            "saved": len(w), "flags": [n for bit, n in LINE_FLAGS.items() if flags & bit],
            "head": w[:8].hex(), "context": shown(w[8:0x20].split(b"\0", 1)[0]),
            "text": shown(text), "bytes": w.hex()})
    st = s32(t, 0xA20)
    rg = {"status": RING_STATUS.get(st, st), "records": [], "unread": []}
    if st == 0:
        size, stride, rptr, wptr, drained, n, u_off, u_bytes, w_bytes = struct.unpack_from(
            "<9I", t, 0xA24)
        rg.update(size=size, stride=stride, rptr=hex(rptr), wptr=hex(wptr), drained=drained)
        for k in range(min(n, 8)):
            o = 0xA60 + k * 0x120
            off, seq, nsize, ch, kind, saved = struct.unpack_from("<6I", t, o)
            w = t[o + 0x20:o + 0x20 + min(saved, RECORD_WINDOW)]
            rec = ring_record(w, off, size, (nsize, ch, kind))
            rec.update(offset=hex(off), drain=seq,
                       drained_as={"size": nsize, "channel": ch, "type": kind})
            rg["records"].append(rec)
        wrapped = wptr < rptr
        if u_off != 0xFFFFFFFF:
            limit = (wptr - rptr) if wptr > rptr else (0 if wptr == rptr else UNREAD_WINDOW)
            rg["unread"] += unread(t[0x1360:0x1360 + min(u_bytes, UNREAD_WINDOW)], u_off, limit,
                                   size, stride or 0x40, wrapped)
            if wrapped and w_bytes:
                rg["unread"] += unread(t[0x1560:0x1560 + min(w_bytes, UNREAD_WINDOW)], 0, wptr,
                                       size, stride or 0x40, wrapped)
    refused = sum(1 for r in rg["records"] + rg["unread"] if r["state"] == "refused")
    rg.update(refused=refused, check="refused" if refused else "ok")
    return {"syslog": sy, "ring": rg}


def dart(rec, o):
    """Record v2: the legacy ERROR set (1bc038d)."""
    st = s32(rec, o)
    d = {"status": STATUS.get(st, st)}
    if st != 0:
        return d
    err, mask, lo, hi, streams = struct.unpack_from("<5I", rec, o + 4)
    d.update(error=hex(err), mask=hex(mask), streams=hex(streams),
             fault=bool(err >> 31), sid=(err >> 20) & 0xFF,
             codes=[n for bit, n in DART_CODES.items() if err & (1 << bit)],
             secondary=bool(err & (1 << 19)), write=bool(err & (1 << 28)),
             address=hex(hi << 32 | lo))
    return d


def v2_name(status):
    code = status & 0xF
    return V2_LEVELS[(status >> 12) & 3] if code == 0 else V2_CODES.get(code, f"code {code}")


def dart3(rec, o):
    """Record v3: PARAMS3 picks the layout (item 86)."""
    st = s32(rec, o)
    d = {"status": STATUS.get(st, st)}
    if st != 0:
        return d
    params3, err, mask, streams, block, exc, lo, hi = struct.unpack_from("<8I", rec, o + 4)
    version = params3 & 0xFFFF
    d.update(version=hex(version), params3=hex(params3), error=hex(err), mask=hex(mask),
             streams=hex(streams), block_error=hex(block), exceptions=hex(exc), faults=[])
    if version >= 0x0202:
        for j in range(2):
            sid, status, alo, ahi = struct.unpack_from("<4I", rec, o + 0x24 + 0x10 * j)
            if sid == 0xFFFFFFFF:
                continue
            f = {"sid": sid, "pending": bool(exc >> sid & 1) if sid < 32 else None,
                 "status": hex(status), "code": v2_name(status),
                 "write": bool(status & 0x100), "address": hex(ahi << 32 | alo)}
            d["faults"].append(f)
        others = [b for b in range(32) if exc >> b & 1 and b not in
                  [f["sid"] for f in d["faults"]]]
        d["other_pending_sids"] = others
        first = next((f for f in d["faults"] if f["pending"]), None)
        d.update(fault=bool(exc) or bool(block & 0x777),
                 sid=first["sid"] if first else (others[0] if others else None),
                 codes=[first["code"]] if first else [],
                 address=first["address"] if first else None, secondary=None,
                 write=first["write"] if first else None)
    else:
        d.update(fault=bool(err >> 31), sid=(err >> 20) & 0xFF,
                 codes=[n for bit, n in DART_CODES.items() if err & (1 << bit)],
                 secondary=bool(err & (1 << 19)), write=bool(err & (1 << 28)),
                 address=hex(hi << 32 | lo))
    return d


def decode(rec):
    if len(rec) < 8 or u32(rec, 0) != MAGIC or u32(rec, 4) not in HEADERS:
        raise ValueError("not an AppleDisplayDirectCrashlogV1 record (v1 or v2)")
    version = u32(rec, 4)
    header = HEADERS[version]
    if len(rec) < header:
        raise ValueError(f"record shorter than its {header:#x}-byte header")
    total, kept = u32(rec, 8), u32(rec, 0x38)
    tail_size = u32(rec, 0x120) if version >= 3 else 0
    if tail_size not in (0, TAIL_SIZE):
        raise ValueError(f"tail size {tail_size:#x} is neither 0 nor {TAIL_SIZE:#x}")
    if total != len(rec) or total != header + kept + tail_size:
        raise ValueError(f"record sizes disagree: total {total}, kept {kept}, "
                         f"tail {tail_size}, got {len(rec)}")
    data = rec[header:header + kept]
    flags = u32(rec, 0x48)
    sha = rec[0x50:0x70].hex()
    r = {"input": "record", "record_version": version,
         "locate_status": STATUS.get(s32(rec, 0x0C), s32(rec, 0x0C)),
         "source": SOURCES.get(u32(rec, 0x10), u32(rec, 0x10)),
         "requested_size": hex(u32(rec, 0x14)), "iova": hex(u64(rec, 0x18)),
         "physical": hex(u64(rec, 0x20)), "run_iova": hex(u64(rec, 0x28)),
         "run_length": hex(u64(rec, 0x30)), "kept": kept, "crash_ms": u32(rec, 0x3C),
         "parse_status": STATUS.get(s32(rec, 0x40), s32(rec, 0x40)),
         "sections": u32(rec, 0x44),
         "record_shape": [n for bit, n in FLAGS.items() if flags & bit],
         "captured": bool(flags >> 31), "clhe_size": hex(u32(rec, 0x4C)),
         "sha256": sha if kept else None,
         "sha_ok": (hashlib.sha256(data).hexdigest() == sha) if kept else None}
    if version >= 2:
        compared, changed, first = u32(rec, 0x84), u32(rec, 0x88), u32(rec, 0x8C)
        r.update(record_layout=LAYOUTS.get(u32(rec, 0x70), u32(rec, 0x70)),
                 record_logs=u32(rec, 0x74), record_top_version=hex(u32(rec, 0x78)),
                 record_entries=u32(rec, 0x7C), record_depth=u32(rec, 0x80),
                 reread_compared=compared, reread_changed_words=changed,
                 reread_first_change=hex(first) if changed else None,
                 stable=compared != 0 and changed == 0,
                 dart={name: (dart3(rec, 0x90 + 0x48 * i) if version >= 3 else
                              dart(rec, 0x90 + 0x18 * i))
                       for i, (name, _) in enumerate(DARTS)})
        r["tail"] = tail(rec[header + kept:]) if tail_size else None
    r["walk"] = walk(data) if kept else walk(b"")
    return r


def decode_input(data):
    if u32(data, 0) == MAGIC:
        return decode(data)
    return {"input": "region", "region_bytes": len(data),
            "region_sha256": hashlib.sha256(data).hexdigest(), "walk": walk(data)}


def flatten(r):
    w = r["walk"]
    logs = w["logs"]
    out = {k: v for k, v in r.items() if k not in ("walk", "dart", "tail")}
    t = r.get("tail") or {}
    sy, rg = t.get("syslog") or {}, t.get("ring") or {}
    lines = sy.get("lines") or []
    out.update(syslog_status=sy.get("status"), syslog_buffer=sy.get("buffer"),
               syslog_entries=sy.get("entries"), syslog_msg_size=sy.get("msg_size"),
               syslog_logs=sy.get("logs"), syslog_backwards=sy.get("backwards"),
               syslog_indexes=[x["index"] for x in lines] if t else None,
               syslog_flags=[x["flags"] for x in lines] if t else None,
               syslog_saved=[x["saved"] for x in lines] if t else None,
               syslog_texts=[x["text"] for x in lines] if t else None,
               ring_status=rg.get("status"), ring_size=rg.get("size"),
               ring_drained=rg.get("drained"),
               ring_saved=len(rg["records"]) if t else None,
               ring_record_states=[x["state"] for x in rg["records"]] if t else None,
               ring_unread_states=[x["state"] for x in rg["unread"]] if t else None,
               ring_check=rg.get("check"), ring_refused=rg.get("refused"))
    for name, _ in DARTS:
        d = (r.get("dart") or {}).get(name) or {}
        for key in ("status", "fault", "sid", "codes", "address", "secondary", "error",
                    "mask", "streams", "version", "exceptions", "block_error"):
            out[f"dart_{name}_{key}"] = d.get(key)
    panics = [p for c in logs for p in c.get("panic", [])]
    out.update(layout=w["layout"], walk_status=w["walk_status"], walk_error=w["walk_error"],
               top_size=w["top_size"], top_version=w["top_version"],
               entries=w["entries"], depth=w["depth"], logs=len(logs),
               log_offsets=[c["offset"] for c in logs],
               log_sizes=[hex(c["size"]) for c in logs],
               log_versions=[c["version"] for c in logs],
               log_owners=[c["owner"] for c in logs],
               log_footers=[c["footer"] for c in logs],
               panics=panics,
               log_firmware=[c.get("firmware_short", "") for c in logs],
               log_times=[c.get("time") for c in logs],
               call_stack_depths=[len((c.get("call_stack") or {}).get("frames", []))
                                  for c in logs],
               log_tasks=[c.get("crashed_task") for c in logs],
               mailbox_counts=[[len(m["entries"]) for m in c["mailboxes"]] for c in logs],
               mailbox_endpoints=[[sorted({e["endpoint"] for e in m["entries"]})
                                   for m in c["mailboxes"]] for c in logs])
    # Version 1's single-log keys, from the bare log (or the first log).
    c = w.get("bare") or (logs[0] if logs else {})
    regs_ = c.get("regs") or {}
    mbx = c.get("mailbox") or {}
    ents = mbx.get("entries") or []
    out.update(panic="\n".join(panics if w["layout"] == "CLGH" else c.get("panic", [])),
               firmware=c.get("firmware"), time=c.get("time"),
               footer=(all(out["log_footers"]) and bool(logs)) if w["layout"] == "CLGH"
               else c.get("footer"),
               error=w["walk_error"] if w["layout"] == "CLGH" else c.get("error"),
               pc=regs_.get("pc"), esr=regs_.get("esr"), far=regs_.get("far"),
               mailbox_count=len(ents), mailbox_index=mbx.get("index"),
               mailbox_first=ents[0] if ents else None,
               mailbox_last=ents[-1] if ents else None)
    return out


def text(r):
    lines = []
    say = lines.append
    w = r["walk"]
    if r["input"] == "record":
        say(f"record v{r['record_version']}: source {r['source']}, crash_ms {r['crash_ms']}, "
            f"locate {r['locate_status']}, parse {r['parse_status']}, "
            f"captured {'yes' if r['captured'] else 'NO'}, kept {r['kept']:#x}, "
            f"sha {'ok' if r['sha_ok'] else r['sha_ok']}")
        say(f"  iova {r['iova']} physical {r['physical']} (run {r['run_iova']} "
            f"+{r['run_length']})")
        if r["record_version"] >= 2:
            if r["reread_compared"]:
                say(f"  re-read: {r['reread_compared']:#x} bytes, "
                    f"{r['reread_changed_words']} words changed"
                    + (f" (first at {r['reread_first_change']})"
                       if r["reread_changed_words"] else ""))
            else:
                say("  re-read: none")
            for name, what in DARTS:
                d = r["dart"][name]
                if d["status"] != "ok":
                    say(f"  DART {name} ({what}): not read ({d['status']})")
                elif not d["fault"]:
                    say(f"  DART {name} ({what}): no fault latched (v{d.get('version', '?')}, "
                        f"bitmap {d.get('exceptions')}, BLOCK_ERROR {d.get('block_error')}, "
                        f"ERROR {d['error']}, mask {d['mask']}, streams {d['streams']})")
                else:
                    say(f"  DART {name} ({what}): FAULT sid {d['sid']} "
                        f"{'+'.join(d['codes']) or 'no code bit'} "
                        f"{'write' if d.get('write') else 'read'} at DVA {d['address']}"
                        f"{' (later faults too: secondary)' if d['secondary'] else ''}; "
                        f"ERROR {d['error']}, mask {d['mask']}, streams {d['streams']}. "
                        "The register keeps the first fault since it was last cleared; "
                        "it may predate this run.")
            t = r.get("tail")
            if t is None:
                say("  syslog/ep 0x20 tail: none (a dump, or an older build)")
            else:
                sy, rg = t["syslog"], t["ring"]
                say(f"  syslog ({sy['status']}): our buffer {sy['buffer']:#x} bytes; DCP said "
                    f"{sy['entries']} entries of {sy['msg_size']:#x}; {sy['logs']} lines acked, "
                    f"{sy['backwards']} backwards; the last {len(sy['lines'])}:")
                for x in sy["lines"]:
                    flags = f" [{', '.join(x['flags'])}]" if x["flags"] else ""
                    say(f"    #{x['log']} idx {x['index']:#04x} @{x['offset']} "
                        f"({x['saved']:#x} bytes){flags} ctx '{x['context']}': {x['text']}")
                say(f"  ep 0x20 RX ring ({rg['status']}, check {rg['check']}"
                    + (f"; ring {rg['size']:#x}, stride {rg['stride']:#x}, rptr {rg['rptr']}, "
                       f"wptr {rg['wptr']}, {rg['drained']} drained" if rg["status"] == "ok"
                       else "") + "):")
                for x in rg["records"]:
                    say(f"    drained #{x['drain']} @{x['offset']}: {x['state']}"
                        + (f" ch {x['channel']} type {x['type']} size {x['size']:#x} "
                           f"{x.get('strings', [])[:4]}" if x["state"] == "ok" else
                           f" (drained as {x['drained_as']})"))
                for x in rg["unread"]:
                    say(f"    unread @{x['offset']}: {x['state']}"
                        + (f" ch {x['channel']} type {x['type']} size {x['size']:#x} "
                           f"{x.get('strings', [])[:4]}" if x["state"] == "ok"
                           else f" {x.get('error', '')}"))
    else:
        say(f"region: {r['region_bytes']:#x} bytes, sha256 {r['region_sha256']}")
    if r.get("kept") == 0:
        say("crashlog bytes: none kept")
        return "\n".join(lines)
    say(f"layout {w['layout']} v{w['top_version']} size {w['top_size']}: walk "
        f"{w['walk_status']}" + (f" ({w['walk_error']})" if w["walk_error"] else "")
        + (f", {w['entries']} entries, {w['depth']} deep" if w["layout"] == "CLGH" else ""))
    for i, c in enumerate(w["logs"], 1):
        say("")
        say(f"log {i} '{c['owner']}' at {c['offset']}: CLHE {c['version']} size "
            f"{c['size']:#x}, {len(c['sections'])} sections, "
            f"footer {'ok' if c['footer'] else 'MISSING'}")
        if c.get("firmware"):
            say(f"  version: {c['firmware_short']}"
                + (f"  [{c['firmware'][:160]}]" if c["firmware"] != c["firmware_short"] else ""))
        if c.get("time") is not None:
            say(f"  crash time: {c['time']:#x}")
        for p in c["panic"]:
            say(f"  panic: {p}")
        cs = c.get("call_stack")
        if cs:
            task = f" {c['crashed_task']}" if c.get("crashed_task") else ""
            say(f"  call stack (task {cs.get('task')}{task}): {' '.join(cs.get('frames', []))}")
        if c.get("regs"):
            g = c["regs"]
            say(f"  regs: pc {g.get('pc')} esr {g.get('esr')} far {g.get('far')} sp {g.get('sp')}")
        for n, m in enumerate(c["mailboxes"], 1):
            say(f"  mailbox {n}: type {m.get('mailbox_type')}, index {m.get('index')}, "
                f"{len(m['entries'])} entries (ticks before the crash at "
                f"{TICK_HZ // 1_000_000} MHz, assumed)")
            ref = (c.get("time") or 0) & 0xFFFFFFFF
            for k, e in enumerate(m["entries"]):
                ts = int(e["timestamp"], 16)
                before = (ref - ts) & 0xFFFFFFFF
                say(f"    #{k:03d} @{ts:08x} -{before / TICK_HZ * 1e3:10.3f} ms "
                    f"ep {e['endpoint']} {int(e['message'], 16):016x}")
        if c.get("error"):
            say(f"  error: {c['error']}")
    return "\n".join(lines)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("input")
    ap.add_argument("--expect")
    ap.add_argument("--text", action="store_true")
    args = ap.parse_args()
    r = decode_input(load(args.input))
    if args.expect:
        want = json.loads(Path(args.expect).read_text())
        got = flatten(r)
        bad = {}
        for k, v in want.items():
            if k == "panic_contains":
                if v not in got["panic"]:
                    bad[k] = (v, got["panic"])
            elif got.get(k) != v:
                bad[k] = (v, got.get(k))
        if bad:
            print(json.dumps({"mismatch": bad}, indent=1), file=sys.stderr)
            return 1
        print(f"{args.input}: matches {args.expect} (captured={r.get('captured')})")
        return 0
    print(text(r) if args.text else json.dumps(r, indent=1))
    return 0


if __name__ == "__main__":
    sys.exit(main())
