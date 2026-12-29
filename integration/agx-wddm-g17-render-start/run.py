#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline E2E for the J813 G17 render start's WDK-free pieces (FAILURE-MODEL.md).

Builds replay.c with the production cores under ASan/UBSan and runs it. The
replay covers:
- the root-index setter;
- the J813 private range and the profile validators;
- the TTBAT context picker;
- the aperture-only plan;
- the boot core's replace/clear primitive;
- the DDI journal ring;
- the A9 stall probe's timing (a host replay of the service pass).

The run then decodes the journals the replay wrote with decode-ddi-journal.py,
and proves the decoder rejects a corrupted copy. It writes result.json: the
receipt with source hashes. It never touches hardware. The km glue is
verified only by the WDK build.
"""
import argparse
import hashlib
import json
import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HERE = Path(__file__).resolve().parent
MIN_CHECKS = 130

# One plausible mistake per security fix (FAILURE-MODEL.md F1-F4), applied to
# a copy of the core; the replay must fail on every one.
MUTANTS = [
    ("f1a_reservation_unaligned", "agxw_profile.c",
     "first = (range_start + leaf_coverage - 1u) & ~(leaf_coverage - 1u);",
     "first = range_start;"),
    ("f1b_span_ignores_start_index", "agxw_paging.c",
     "back = (uint64_t)start_index * logical_page_size;", "back = 0u;"),
    ("f1b_span_drops_last_entry", "agxw_paging.c",
     "*skip_count = (uint32_t)((hi - va0 + native - 1u) / native) - *skip_first;",
     "*skip_count = (uint32_t)((hi - va0) / native) - *skip_first;"),
    ("f1b_va_width_ignored", "agxw_paging.c",
     "(first_pte_virtual_address >= (UINT64_C(1) << va_bits) ||",
     "(first_pte_virtual_address >= (UINT64_C(1) << AGXW_VA_BITS) ||"),
    ("f1d_physical_only", "agxw_agx3_boot.c",
     "pa != page || pte != expected)", "pa != page)"),
    ("f1d_first_page_only", "agxw_agx3_boot.c",
     "for (uint32_t n = 0; n < o->pages; n++)\n            {\n                uint64_t va = o->va",
     "for (uint32_t n = 0; n < 1u; n++)\n            {\n                uint64_t va = o->va"),
    ("f1c_no_reassert", "agxw_agx3_boot.c",
     "status = agxw_kernel_uat_reconcile_pages(mapper, o->va, pages, o->pages, prot,",
     "status = 0 * agxw_kernel_uat_reconcile_pages(mapper, o->va, pages, 0u, prot,"),
    ("f2_relocate_noop", "agxw_vm.c",
     "f->slot = (uint8_t)to;", "(void)to;"),
    ("f3_clear_job_slot", "agxw_vm.c",
     "action |= (job_owned || !idle) ? AGXW_VM_G17_DESTROY_REDIRECT",
     "action |= (!idle) ? AGXW_VM_G17_DESTROY_REDIRECT"),
    ("f3_no_unlocked_redirect", "agxw_boot_common.c",
     "!(b->faulted || b->trace.retained))", "1)"),
    ("f4_detail_unchecked", "agxw_profile.c",
     "blob_size < offsetof(struct agxw_context_private, usc_exec_base) + sizeof(uint64_t))",
     "0)"),
    # A8 (boot 93, 0x119/1): one per fence-order guard of the G17 notify path.
    ("a8_repeat_admitted", "agxw_vm.c",
     "return ring->pushed == 0u || agxw_vm_g17_fence_newer(fence, ring->newest) ? 0 : -1;",
     "return 0;"),
    ("a8_stale_reported", "agxw_vm.c",
     "return agxw_vm_g17_fence_newer(f->fence, last_completed) ? AGXW_VM_G17_REPORT_SEND\n"
     "                                                             : AGXW_VM_G17_REPORT_STALE;",
     "return AGXW_VM_G17_REPORT_SEND;"),
    ("a8_cpu_fence_overtakes", "agxw_vm.c",
     "return (snapshot >> 32) != 0u && agxw_vm_g17_fence_newer(fence, (uint32_t)snapshot);",
     "return 0;"),
    # A9 (boot 95, a TDR after JOB_SUBMIT with nothing journaled): one per
    # rule of the stall probe's timing.
    ("a9_stall_every_pass", "agxw_agx3_boot.c",
     "crossed = reached & ~p->marks;", "crossed = reached;"),
    ("a9_same_head_restarts", "agxw_agx3_boot.c",
     "if (has_head && p->armed && p->fence == fence)", "if (0)"),
    ("a9_result_of_any_fence", "agxw_agx3_boot.c",
     "if (p == NULL || !p->armed || p->slot != slot || p->fence != fence)\n        return;\n"
     "    p->last_result = result;",
     "if (p == NULL || !p->armed)\n        return;\n    p->last_result = result;"),
    ("a9_threshold_late", "agxw_agx3_boot.c",
     "if (ms >= AGXW_G17_STALL_FIRST_MS)", "if (ms > AGXW_G17_STALL_FIRST_MS)"),
    # U10: the winsys's v3 submit record.
    ("u10_v3_refused", "agxw_profile.c",
     "if (submit->version == AGXW_SUBMIT_PRIVATE_VERSION_V3)\n    {",
     "if (0)\n    {"),
    ("u10_v3_read_set_unchecked", "agxw_profile.c",
     "(submit->flags & AGXW_SUBMIT_READ_SET_COMPLETE) == 0u ||", "0 ||"),
    ("u10_v3_reserved_unchecked", "agxw_profile.c",
     "if (submit->struct_size != sizeof(*v3) || v3->reserved != 0u ||",
     "if (submit->struct_size != sizeof(*v3) ||"),
]
# journal-a9.bin (replay.c test_a9_stall): (kind, fence, elapsed_ms, last
# service, passes, stage, phase, ta_stamp, fragment_stamp, signalled bits).
A9_RECORDS = [
    ("FIRST_PASS", 2, 2, "PENDING", 1, "DRAW_POLL", "DRAW", 1, 0, 1),
    ("STALL", 2, 700, "PENDING", 350, "DRAW_POLL", "DRAW", 1, 0, 1),
    ("STALL", 2, 1500, "PENDING", 750, "DRAW_POLL", "DRAW", 1, 0, 1),
    ("STALL", 3, 1600, "UNSERVICED", 1, "DRAW_POLL", "DRAW", 1, 0, 1),
    ("STALL", 4, 700, "RETIRED", 350, "DONE", "NONE", 1, 1, 3),
]


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    core = ROOT / "drivers/AppleAgxWddm/core"
    uat = ROOT / "drivers/AppleAgxWddm/core"
    cores = [core / n for n in ("agxw_boot_common.c", "agxw_rtkit_common.c",
                                "agxw_g14_v27_2_boot.c", "agxw_g15_boot.c",
                                "agxw_g16x_boot.c", "agxw_g18_boot.c",
                                "agxw_agx3_boot.c", "agxw_agx3_graph.c", "agxw_kernel_uat.c",
                                "agxw_paging.c", "agxw_profile.c", "agxw_contract.c",
                                "agxw_vm.c", "agxw_memory.c")] + [uat / "agx_uat.c"]
    sources = [HERE / n for n in ("replay.c", "run.py", "decode-ddi-journal.py",
                                  "FAILURE-MODEL.md")] + cores + [
        core / n for n in ("agxw_boot_common.h", "agxw_rtkit_common.h",
                           "agxw_agx3_boot.h", "agxw_paging.h", "agxw_profile.h", "agxw_vm.h",
                           "agxw_memory.h")] + [
        ROOT / "drivers/AppleAgxWddm/km" / n for n in ("AppleAgxWddmUnifiedRender.c",
                                                         "AppleAgxWddmUnifiedGpu.c",
                                                         "AppleAgxWddmPaging.c",
                                                         "AppleAgxWddmProcess.c",
                                                         "AppleAgxWddmContext.c")]
    report = {"result": "incomplete",
              "scope": "offline WDK-free cores and journal decoder for the G17 render start; "
                       "the km glue is only build-verified; not hardware qualification",
              "sources": {str(p.relative_to(ROOT)): sha(p) for p in sources},
              "commands": []}

    def run(command, name, timeout=600, stdin=None):
        command = list(map(str, command))
        report["commands"].append(command)
        with (out / name).open("wb") as log:
            return subprocess.run(command, cwd=ROOT, stdout=log, stderr=subprocess.STDOUT,
                                  timeout=timeout, stdin=stdin).returncode

    try:
        cc = os.environ.get("CC", "clang")
        build = [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-g",
                 "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined",
                 "-fno-omit-frame-pointer", "-I", core, "-I", uat, HERE / "replay.c",
                 *cores, "-o", out / "replay"]
        assert run(build, "build.log") == 0, "build failed"
        rc = run([out / "replay", out], "replay.log")
        log = (out / "replay.log").read_text()
        report["replay_returncode"] = rc
        report["failures"] = [line for line in log.splitlines() if line.startswith("FAIL")]
        result = [line for line in log.splitlines() if line.startswith("RESULT ")]
        assert rc == 0 and result and result[-1].startswith("RESULT PASS "), "replay failed"
        report["checks"] = int(result[-1].split()[-1])
        assert report["checks"] >= MIN_CHECKS, "too few checks"

        # The decoder against the replay's journal: header, ring order, names.
        decoder = [sys.executable, "-I", HERE / "decode-ddi-journal.py"]
        assert run(decoder + ["--json", out / "journal.bin"], "journal.json") == 0, "decode"
        decoded = json.loads((out / "journal.json").read_text())
        h, entries = decoded["header"], decoded["entries"]
        assert (h["total"], h["lost"], h["sync_ok"], h["sync_fail"], h["root_bits"]) == \
            (83, 1, 3, 1, 6), f"header {h}"
        assert h["sync_first_text"] == "0x00000000" and h["sync_last_text"] == "0xc0000184"
        assert len(entries) == 64 and [e["seq"] for e in entries] == list(range(19, 83))
        prewarm, pool, stale, repeat = entries[-8:-4]
        assert (prewarm["ddi"], prewarm["reason"], prewarm["status_text"], prewarm["detail_text"]) == \
            ("START", "JOB_POOL", "0x00000000",
             "prewarm_pass=1 blocks=41 bytes=0x2e58000 elapsed_us=812345"), prewarm
        assert (pool["ddi"], pool["reason"], pool["vm"], pool["ctx"], pool["detail_text"]) == \
            ("JOB_OPEN", "JOB_POOL", 1, 5, "pool_hits=39 live_allocations=2 live_us=1234"), pool
        assert (stale["ddi"], stale["reason"], stale["status_text"], stale["detail_text"]) == \
            ("NOTIFY", "FENCE_REFUSED", "STALE", "fence=4 last_completed=5"), stale
        assert (repeat["ddi"], repeat["reason"], repeat["status_text"], repeat["detail_text"]) == \
            ("SUBMIT", "FENCE_REFUSED", "REPEATED", "fence=2 newest_accepted=2"), repeat
        skip, reassert, redirect = entries[-4], entries[-3], entries[-2]
        assert (skip["reason"], skip["detail_text"]) == \
            ("DRIVER_RANGE_SKIP", "first_va=0x1000400000 skipped=1792 valid_skipped=0"), skip
        assert (reassert["reason"], reassert["detail_text"]) == \
            ("REASSERTED", "objects_reasserted=2 pages_checked=6"), reassert
        assert redirect["reason"] == "REDIRECTED" and "ctx=5 valid=1" in redirect["detail_text"]
        last = entries[-1]
        assert (last["ddi"], last["reason"], last["status_text"], last["vm"], last["ctx"]) == \
            ("SERVICE", "JOB_FAULTED", "ERR_TIMEOUT", 1, 5), f"last {last}"
        assert "failed_stage=DRAW_POLL" in last["detail_text"], last["detail_text"]
        assert run(decoder + [out / "journal.bin"], "journal.txt") == 0, "decode text"

        # A9: the stall probe's records, through the decoder.
        assert run(decoder + ["--json", out / "journal-a9.bin"], "journal-a9.json") == 0, "a9"
        assert run(decoder + [out / "journal-a9.bin"], "journal-a9.txt") == 0, "a9 text"
        a9 = json.loads((out / "journal-a9.json").read_text())["entries"]
        got = [(e["stall"]["kind"], e["stall"]["fence_lo16"], e["stall"]["elapsed_ms"],
                e["stall"]["last_service"], e["stall"]["passes"], e["stall"]["stage"],
                e["stall"]["phase"], e["stall"]["ta_stamp"], e["stall"]["fragment_stamp"],
                e["stall"]["signalled"]) for e in a9 if "stall" in e]
        assert got == A9_RECORDS, f"a9 records {got}"
        assert [(e["ddi"], e["reason"], e["vm"], e["ctx"]) for e in a9] == \
            [("SERVICE", "OK", 1, 5)] + [("SERVICE", "STALL", 1, 5)] * 4, "a9 entries"
        stuck = a9[1]["stall"]
        assert (stuck["outer"], stuck["inner"], stuck["completed"], stuck["linked"],
                stuck["ta_end"], stuck["faulted"]) == \
            ([3, 3, 4], [4, 4, 4, 1, 1, 4], 1, 1, 1, 0), f"a9 progress {stuck}"
        assert a9[1]["status_text"] == "PENDING" and \
            "elapsed_ms=700 last_service=PENDING passes=350" in a9[1]["detail_text"], a9[1]
        assert entries[-1]["reason"] == "JOB_FAULTED" and "stall" not in entries[-1], \
            "a fault is not decoded as a stall"
        report["journal_a9"] = {"sha256": sha(out / "journal-a9.bin"), "records": got}

        # The same bytes as a .reg export and as `reg query` output.
        blob = (out / "journal.bin").read_bytes()
        (out / "journal.reg").write_text(
            '"AgxwDdiJournal"=hex:' + ",".join(f"{b:02x}" for b in blob) + "\n")
        (out / "journal.query").write_text(
            "    AgxwDdiJournal    REG_BINARY    " + blob.hex().upper() + "\n")
        for name in ("journal.reg", "journal.query"):
            assert run(decoder + ["--json", out / name], name + ".json") == 0, name
            assert json.loads((out / (name + ".json")).read_text()) == decoded, name

        # Falsifiers: the decoder must refuse a corrupted or truncated journal.
        bad = bytearray(blob)
        bad[0] ^= 1
        (out / "journal-bad-magic.bin").write_bytes(bytes(bad))
        (out / "journal-short.bin").write_bytes(blob[:-24])
        bad = bytearray(blob)
        bad[80 + 16 * 24] ^= 1  # a ring slot's seq no longer matches its position
        (out / "journal-bad-ring.bin").write_bytes(bytes(bad))
        refused = {}
        for name in ("journal-bad-magic.bin", "journal-short.bin", "journal-bad-ring.bin"):
            refused[name] = run(decoder + [out / name], name + ".log")
        assert all(code == 2 for code in refused.values()), f"decoder accepted {refused}"
        report["decoder_refusals"] = refused
        report["journal"] = {"bytes": len(blob), "sha256": sha(out / "journal.bin"),
                             "entries_kept": len(entries)}

        # Mutation runs: every security fix has a mutant the replay must kill.
        mutants = []
        for name, filename, old, new_text in MUTANTS:
            source = core / filename
            text = source.read_text()
            work = out / "mutants" / name
            work.mkdir(parents=True)
            assert text.count(old) == 1, f"mutant {name}: anchor not unique"
            (work / filename).write_text(text.replace(old, new_text))
            mutated = [work / filename if p == source else p for p in cores]
            built = run([cc, "-std=c11", "-w", "-g", "-fsanitize=address,undefined",
                         "-fno-sanitize-recover=undefined", "-I", core, "-I", uat,
                         HERE / "replay.c", *mutated, "-o", work / "replay"],
                        f"mutant-{name}-build.log") == 0
            rc = run([work / "replay", work], f"mutant-{name}.log") if built else None
            mutants.append({"name": name, "file": filename, "built": built, "exit": rc,
                            "killed": bool(built and rc != 0)})
        report["mutants"] = {"total": len(mutants),
                             "killed": sum(m["killed"] for m in mutants), "runs": mutants}
        assert all(m["built"] for m in mutants), "a mutant did not build"
        assert all(m["killed"] for m in mutants), \
            "mutant survived: " + ", ".join(m["name"] for m in mutants if not m["killed"])
        report["result"] = "passed"
    except Exception as error:
        report["error"] = f"{type(error).__name__}: {error}"
        raise
    finally:
        (out / "result.json").write_text(json.dumps(report, indent=2) + "\n")
        print(json.dumps({"result": report["result"], "receipt": str(out / "result.json")}))


if __name__ == "__main__":
    main()
