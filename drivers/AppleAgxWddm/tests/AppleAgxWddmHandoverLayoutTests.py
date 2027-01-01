#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""One graphics driver hands its live structures to the next (U4 in
../FAILURE-MODES-live-update.md). Two drivers that write the same hand-over
version must mean the same structures by it.

handover-layout.json holds, for the current version, a hash of the definition of
every type that is handed over, and of every type, constant and enum inside it.
A definition that changed fails here until somebody decides:

  * the memory looks different, or a field means something else: raise
    AGXW_HANDOVER_VERSION (core/agxw_handover.h) and AgxwHandoverVersion
    (AppleAgxWddm.inx), then run this with --update;
  * it reads the same for a driver built before the change (a renamed field, a
    changed expression with the same value): run this with --update --same-layout.

What it cannot see: a field whose definition stays while its use changes. That
is the author's to notice, as it is for the version number.
"""
import argparse
import hashlib
import json
import pathlib
import re
import sys

DRIVER = pathlib.Path(__file__).resolve().parent.parent
REPO = DRIVER.parent.parent
LAYOUT = DRIVER / "tests" / "handover-layout.json"
SOURCES = (
    "drivers/AppleAgxWddm/core/*.h",
    "drivers/AppleAgxWddm/km/*.h",
    "drivers/AppleAgxWddm/km/AppleAgxWddmUnifiedGpu.c",
    "drivers/AppleAgxWddm/km/AppleAgxWddmUnifiedRender.c",
    "drivers/AppleRtkit/*.h",
    "drivers/AppleDart/*.h",
    "common/dcp/*.h",
    "common/display/*.h",
)
# What the record points to, and the record. Behind these there are only pages
# the hardware reads, whose meaning is the firmware's.
ROOTS = (
    "AGXW_HANDOVER_RECORD",
    "AGXW_HANDOVER_TICKET",
    "agxw_g17_platform",
    "AGXW_G17_IRQ_RING",
    "agxw_g17_job",
    "AGXW_G17R_TABLE",
    "asi_direct_session",
    "asi_direct_probe_result",
    "APPLE_DISPLAY_DIRECT_CARRY",
    # Numbers the takers count with.
    "AGXW_G17_ROLES",
    "AGXW_G17R_TABLES",
    "AGXW_G17_PRIMARY_CHUNK_PAGES",
    "AGXW_G17_PRIMARY_CHUNKS_MAX",
    "AGXW_G17_OWN_CHUNKS_PER_SLOT",
)
KEYWORDS = frozenset(
    "struct union enum typedef const volatile static unsigned signed char short int long void "
    "sizeof if else endif ifdef ifndef defined define float double".split())
WORD = re.compile(r"[A-Za-z_]\w*")


def strip(text):
    text = re.sub(r"\\\r?\n", " ", text)
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    return re.sub(r"//[^\n]*", " ", text)


def closing(text, at):
    depth = 0
    for i in range(at, len(text)):
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0:
                return i
    raise SystemExit("unbalanced braces")


def definitions(texts):
    """name -> the set of its definitions, white space folded."""
    found = {}

    def add(name, text):
        found.setdefault(name, set()).add(" ".join(text.split()))

    for text in texts:
        for m in re.finditer(r"^[ \t]*#[ \t]*define[ \t]+(\w+)(\([^)\n]*\))?([^\n]*)", text, re.M):
            if m.group(3).strip():
                add(m.group(1), (m.group(2) or "") + m.group(3))
        for m in re.finditer(r"(typedef\s+)?\b(struct|union|enum)\b[^;{}()=]*\{", text):
            end = closing(text, m.end() - 1)
            body = text[m.start():end + 1]
            head = WORD.findall(text[m.start():m.end()])
            names = [w for w in head[-1:] if w not in KEYWORDS]
            if m.group(1):
                tail = text[end + 1:text.index(";", end)]
                names += re.findall(r"(?:^|,)\s*(\w+)", tail)  # not "*PNAME"
            for name in names:
                add(name, body)
            if m.group(2) == "enum":
                for name in re.findall(r"(?:\{|,)\s*(\w+)", text[m.end() - 1:end]):
                    add(name, body)
        for m in re.finditer(r"\btypedef\s+([^;{}()]*?)\b(\w+)\s*;", text):
            if "*" not in m.group(1):
                add(m.group(2), m.group(1))
    return found


def by_value(text):
    """The names a definition depends on. What only a pointer names is not in it."""
    for m in WORD.finditer(text):
        if m.group() not in KEYWORDS and not re.match(r"\s*(?:const\s*)?\*", text[m.end():]):
            yield m.group()


def layout():
    files = sorted({f for s in SOURCES for f in REPO.glob(s)})
    found = definitions([strip(f.read_text(encoding="utf-8")) for f in files])
    missing = [r for r in ROOTS if r not in found]
    if missing:
        raise SystemExit("FAIL: no definition found for " + ", ".join(missing))
    todo, seen = list(ROOTS), {}
    while todo:
        name = todo.pop()
        if name in seen or name not in found:
            continue
        text = "\n".join(sorted(found[name]))
        seen[name] = hashlib.sha256(text.encode()).hexdigest()[:12]
        todo += by_value(text)
    return dict(sorted(seen.items()))


def one(pattern, path):
    values = re.findall(pattern, path.read_text(encoding="utf-8"), re.M)
    if len(values) != 1:
        raise SystemExit(f"FAIL: {len(values)} matches for {pattern!r} in {path.name}, expected 1")
    return values[0]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--update", action="store_true")
    parser.add_argument("--same-layout", action="store_true")
    options = parser.parse_args()

    version = int(one(r"^#define AGXW_HANDOVER_VERSION +(\d+)u$", DRIVER / "core/agxw_handover.h"))
    inx = DRIVER / "AppleAgxWddm.inx"
    written = int(one(r"^HKR,, AgxwHandoverVersion, %REG_DWORD%, (\d+)$", inx))
    image = one(r'^HKR,, AgxwHandoverImage, %REG_SZ%, "([^"]*)"$', inx)
    service = one(r"^ServiceBinary\s*=\s*(\S+)$", inx)
    if written != version:
        raise SystemExit(f"FAIL: AppleAgxWddm.inx says version {written}, the driver {version}")
    if image != service:
        raise SystemExit(f"FAIL: AgxwHandoverImage {image} is not the service's {service}")

    now = layout()
    kept = json.loads(LAYOUT.read_text()) if LAYOUT.exists() else {"version": 0, "types": {}}
    changed = sorted(n for n in now.keys() | kept["types"].keys()
                     if now.get(n) != kept["types"].get(n))
    if options.update:
        if changed and version == kept["version"] and not options.same_layout:
            raise SystemExit("FAIL: raise the version first, or say --same-layout: " +
                             ", ".join(changed))
        LAYOUT.write_text(json.dumps({"version": version, "types": now}, indent=1) + "\n")
        print(f"hand-over layout: version {version}, {len(now)} definitions written")
        return
    if changed or version != kept["version"]:
        raise SystemExit(f"FAIL: version {version} (recorded: {kept['version']}), changed: " +
                         (", ".join(changed) or "nothing") + "\n" + __doc__)
    print(f"hand-over layout: version {version}, {len(now)} definitions unchanged")


if __name__ == "__main__":
    main()
