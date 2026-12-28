#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host check of ApplePmpTemps.c, unchanged, against a modelled PMP SRAM.

One group of checks per rule T-1 to T-8 in ApplePmpTemps.h. With --mutate, errors are planted in the
source one by one, and each has to be caught. Writes <out>/pmp-temps.json.
"""

import argparse
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import subprocess
import sys
import tempfile

REPO = Path(__file__).resolve().parents[2]
DRIVER = REPO / "drivers" / "ApplePmp"

HARNESS = r"""
#include "ApplePmpTemps.h"
#include <stdio.h>
#include <string.h>

#define SRAM 0x20000u
#define DATA 0x8000u
#define STRIDE 0xA4u
static uint8_t sram[SRAM];
static unsigned reads, torn_at, torn_left, out_of_range;
static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL %s:%d %s\n", group, __LINE__, #c); } } while (0)
static const char *group = "";

static uint32_t rd(void *ctx, uint32_t off)
{
    uint32_t v;
    (void)ctx;
    reads++;
    if ((off & 3u) != 0u || off > SRAM - 4u) { out_of_range++; return 0; }
    memcpy(&v, sram + off, 4);
    if (torn_left != 0u && off == torn_at) { torn_left--; v += torn_left; }
    return v;
}
static void wr(uint32_t off, uint32_t v) { memcpy(sram + off, &v, 4); }

static const char *const names[] = { "Ta000i", "Ta001i", "Tp000i", "Tp00li", "Te007i", "Te003i" };
#define N 6u
static uint8_t prop[40 * 56];

static uint32_t make_prop(unsigned n, const char *last)
{
    unsigned i;
    memset(prop, 0, sizeof prop);
    for (i = 0; i < n; i++) strcpy((char *)prop + i * 56 + 40, names[i]);
    if (last) strcpy((char *)prop + n++ * 56 + 40, last);
    return n * 56u;
}
static void record(uint32_t off, const char *name, int32_t sample, uint32_t valid)
{
    unsigned i;
    memset(sram + off, 0x5A, STRIDE);
    for (i = 0; name[i]; i++) sram[off + i] = (uint8_t)(name[i] >= 'A' && name[i] <= 'Z' ? name[i] + 32 : name[i]);
    sram[off + i] = 0;
    wr(off + 0x34u, (uint32_t)sample); wr(off + 0x40u, valid);
}
static void array(uint32_t off, unsigned n)
{
    unsigned i;
    for (i = 0; i < n; i++) record(off + i * STRIDE, names[i], (int32_t)((40 + (int)i) * 64), 1u);
}
static void clear(void) { memset(sram, 0, SRAM); wr(0x234u, DATA); torn_left = 0; }
static struct apple_pmp_temps t;
static struct apple_pmp_temps_sample s;
static void init(uint32_t bytes) { struct apple_pmp_temps_ops o = { 0, rd }; apple_pmp_temps_init(&t, &o, SRAM, prop, bytes); }
static void pass(void) { unsigned i; for (i = 0; i < 1000 && !apple_pmp_temps_search(&t, 0x1000u); i++) ; CHECK(i < 1000); }

int main(void)
{
    const uint32_t at = DATA + 0x3344u;
    unsigned i, before;

    group = "T-1";
    clear(); array(at, N);
    { struct apple_pmp_temps_ops o = { 0, rd }; apple_pmp_temps_init(&t, &o, SRAM, NULL, 0); }
    CHECK(t.count == 0); pass(); CHECK(!apple_pmp_temps_read(&t, &s) && s.valid_mask == 0);
    init(make_prop(N, NULL) - 1u); CHECK(t.count == 0);
    make_prop(N, NULL); prop[40] = 1; init(N * 56u); CHECK(t.count == 0);
    init(make_prop(N, "MTR_TOP_AGX")); CHECK(t.count == N && !strcmp(t.name[3], "Tp00li"));
    make_prop(N, NULL); memset(prop + 40, 'a', 16); init(N * 56u); CHECK(t.count == 0);
    for (i = 0; i < 40; i++) sprintf((char *)prop + i * 56 + 40, "Tp%03u", i);
    init(sizeof prop); CHECK(t.count == APPLE_PMP_TEMPS_MAX);

    group = "T-2";
    clear(); init(make_prop(N, NULL)); pass();
    CHECK(t.array == 0 && t.passes == 1 && !apple_pmp_temps_read(&t, &s));
    array(at, N); pass();
    CHECK(t.array == at && t.records == N && apple_pmp_temps_read(&t, &s));
    CHECK(s.valid_mask == 0x3Fu && s.milli_c[0] == 40000 && s.hottest == 5 && s.milli_c[5] == 45000);
    /* the last place in the SRAM, the first of the data, and data that begin nowhere */
    clear(); array(SRAM - 0x44u - (N - 1u) * STRIDE, N - 1u);
    record(SRAM - 0xA4u, "x", 0, 0); clear(); array(DATA, N); init(N * 56u); pass(); CHECK(t.array == DATA);
    clear(); for (i = 0; i < N; i++) { uint8_t keep[STRIDE]; uint32_t o = SRAM - 0x44u - (N - 1u - i) * STRIDE;
        if (i + 1u < N) record(o, names[i], 64, 1u);
        else { memcpy(keep, sram, 1); memset(sram + o, 0, 0x44); memcpy(sram + o, "te003i", 7); wr(o + 0x34u, 64); wr(o + 0x40u, 1); } }
    init(N * 56u); pass(); CHECK(t.array == SRAM - 0x44u - (N - 1u) * STRIDE && t.records == N && apple_pmp_temps_read(&t, &s));
    clear(); array(at, N); wr(0x234u, 0xFFFFFFF0u); init(N * 56u); pass(); CHECK(t.array == at);
    clear(); array(at, N); wr(0x234u, 0x8001u); init(N * 56u); pass(); CHECK(t.array == at);

    group = "T-3";
    clear(); array(at, N); record(DATA + 0x100u, names[0], 64, 1u); memcpy(sram + DATA + 0x400u, "ta000i\0ta001i\0tp000i", 21);
    init(N * 56u); pass(); CHECK(t.array == at);
    clear(); array(at, N); array(at + 0x4000u, N); init(N * 56u); pass(); CHECK(t.array == 0 && t.candidates == 2);
    clear(); array(at, N - 1u); init(N * 56u); pass(); CHECK(t.array == at && t.records == N - 1u);
    CHECK(apple_pmp_temps_read(&t, &s) && s.valid_mask == 0x1Fu);
    clear(); array(at, N / 2u); init(N * 56u); pass(); CHECK(t.array == 0);
    clear(); array(at, N); wr(at + STRIDE + 0x40u, 2u); init(N * 56u); pass(); CHECK(t.array == 0);
    clear(); array(at, N); memcpy(sram + at, "ta000ix", 8); init(N * 56u); pass(); CHECK(t.array == 0);

    group = "T-4";
    clear(); array(at, N); init(N * 56u); before = reads;
    CHECK(!apple_pmp_temps_search(&t, 0x400u)); CHECK(reads - before <= 0x400u / 4u + 2u);
    for (i = 1; !apple_pmp_temps_search(&t, 0x400u); i++) ;
    CHECK(t.array == at && i >= (SRAM - DATA) / 0x400u - 2u && i <= (SRAM - DATA) / 0x400u + 1u);

    group = "T-5";
    clear(); array(at, N); init(N * 56u); pass();
    torn_at = at + 0x34u; torn_left = 6; CHECK(apple_pmp_temps_read(&t, &s) && (s.valid_mask & 1u) && s.milli_c[0] == 40000);
    torn_at = at + 0x34u; torn_left = 1000; CHECK(apple_pmp_temps_read(&t, &s) && s.valid_mask == 0x3Eu);
    torn_at = at + 0x40u; torn_left = 1000; CHECK(apple_pmp_temps_read(&t, &s) && s.valid_mask == 0x3Eu); torn_left = 0;
    /* in use at the first look, no longer at the second */
    wr(at + 0x40u, 0u); torn_left = 2; CHECK(apple_pmp_temps_read(&t, &s) && s.valid_mask == 0x3Eu && torn_left == 0); wr(at + 0x40u, 1u);

    group = "T-6";
    wr(at + 5u * STRIDE + 0x40u, 0u); CHECK(apple_pmp_temps_read(&t, &s) && s.valid_mask == 0x1Fu && s.hottest == 4);
    wr(at + 4u * STRIDE + 0x34u, 151u * 64u); CHECK(apple_pmp_temps_read(&t, &s) && s.valid_mask == 0x0Fu && s.hottest == 3);
    wr(at + 3u * STRIDE + 0x34u, (uint32_t)(-41 * 64)); CHECK(apple_pmp_temps_read(&t, &s) && s.valid_mask == 0x07u);
    for (i = 0; i < N; i++) wr(at + i * STRIDE + 0x34u, (uint32_t)(-5 * 64 - 32 - (int)i * 64));
    wr(at + 5u * STRIDE + 0x40u, 1u);
    CHECK(apple_pmp_temps_read(&t, &s) && s.valid_mask == 0x3Fu && s.hottest == 0 && s.milli_c[0] == -5500);
    wr(at + 0x40u, 0u); CHECK(apple_pmp_temps_read(&t, &s) && s.valid_mask == 0x3Eu && s.hottest == 1 && s.milli_c[1] == -6500);
    for (i = 0; i < N; i++) wr(at + i * STRIDE + 0x40u, 0u);
    CHECK(!apple_pmp_temps_read(&t, &s) && s.valid_mask == 0);

    group = "T-7";
    array(at, N); CHECK(apple_pmp_temps_read(&t, &s)); init(N * 56u);
    CHECK(t.array == 0 && t.passes == 0 && !apple_pmp_temps_read(&t, &s));

    group = "T-8";
    pass(); CHECK(t.array == at); memcpy(sram + at + 2u * STRIDE, "xp000i", 6);
    CHECK(apple_pmp_temps_read(&t, &s) && s.valid_mask == 0x3Bu);

    group = "bounds"; CHECK(out_of_range == 0);
    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}
"""

# (rule, text in ApplePmpTemps.c, planted error)
MUTATIONS = [
    ("T-1", "prop_bytes % TEMP_SENSOR_REC_SIZE != 0u", "false"),
    ("T-1", "|| n >= APPLE_PMP_TEMP_NAME_BYTES", ""),
    ("T-1", "&& i < APPLE_PMP_TEMPS_MAX; i++", "&& i < 33u; i++"),
    ("T-2", "end = t->sram_size - RECORD_BYTES;", "end = t->sram_size - RECORD_BYTES - 4u;"),
    ("T-2", "(start & 3u) == 0u && start < t->sram_size", "true"),
    ("T-3", "if (t->candidates == 1u)", "if (t->candidates != 0u)"),
    ("T-3", "records * 2u > t->count", "records * 2u >= t->count"),
    ("T-3", "records * 2u > t->count", "records == t->count"),
    ("T-3", "sram_read(t, offset + RECORD_VALID_OFF) > 1u)", "false)"),
    ("T-3", "(sram_read(t, offset + 4u) & mask[1]) == word[1]", "true"),
    ("T-4", "end = t->cursor + max_bytes;", "end = t->sram_size - RECORD_BYTES;"),
    ("T-5", "sample != (int32_t)sram_read(t, offset + RECORD_SAMPLE_OFF)", "false"),
    ("T-5", "valid != sram_read(t, offset + RECORD_VALID_OFF) ||", ""),
    ("T-6", "valid != 1u || ", ""),
    ("T-6", "sample < SAMPLE_MIN || ", ""),
    ("T-6", "sample > SAMPLE_MAX || ", ""),
    ("T-6", "out->valid_mask == 0u || ", ""),
    ("T-7", "    memset(t, 0, sizeof(*t));\n", ""),
    ("T-8", " || !name_at(t, index, offset)", ""),
]


def run(source: str, cc: str) -> tuple[bool, str]:
    with tempfile.TemporaryDirectory() as d:
        return build_and_run(source, Path(d), cc)


def build_and_run(source: str, tmp: Path, cc: str) -> tuple[bool, str]:
    (tmp / "ApplePmpTemps.c").write_text(source)
    (tmp / "ApplePmpTemps.h").write_text((DRIVER / "ApplePmpTemps.h").read_text())
    (tmp / "harness.c").write_text(HARNESS)
    subprocess.run([cc, "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Wno-unused", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-o", str(tmp / "t"), str(tmp / "ApplePmpTemps.c"), str(tmp / "harness.c")], check=True)
    try:
        r = subprocess.run([str(tmp / "t")], capture_output=True, text=True, timeout=20)
    except subprocess.TimeoutExpired:
        return False, "timeout"
    return r.returncode == 0, (r.stdout + r.stderr).strip()


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--cc", default="cc")
    ap.add_argument("--mutate", action="store_true")
    args = ap.parse_args()
    source = (DRIVER / "ApplePmpTemps.c").read_text()
    result = {"planted": []}
    ok, text = run(source, args.cc)
    print(text)
    result["ok"], result["output"] = ok, text
    mutations = MUTATIONS if args.mutate else []
    for rule, old, _ in mutations:
        assert source.count(old) == 1, f"{rule}: {old!r} stands {source.count(old)} times"
    with ThreadPoolExecutor(4) as pool:
        runs = list(pool.map(lambda m: run(source.replace(m[1], m[2]), args.cc), mutations))
    for (rule, old, new), (passed, _) in zip(mutations, runs):
        result["planted"].append({"rule": rule, "text": old, "error": new, "caught": not passed})
        if passed:
            ok = False
            print(f"NOT CAUGHT {rule}: {old!r} -> {new!r}")
    if args.mutate:
        print(f"{sum(p['caught'] for p in result['planted'])} of {len(MUTATIONS)} planted errors caught")
    args.out.mkdir(parents=True, exist_ok=True)
    (args.out / "pmp-temps.json").write_text(json.dumps(result, indent=1) + "\n")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
