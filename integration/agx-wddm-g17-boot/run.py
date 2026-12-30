#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline replay of the production J813 G17 startup core against a hardware/firmware model."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess

ROOT = Path(__file__).resolve().parents[2]
HERE = Path(__file__).resolve().parent
REVISION = "e50ba38b24140fc0751b811ea093c8f843bcec76"
MIN_CHECKS = 150
EXPECTED_DOORBELLS = ["ap  -> fw1 ep 20 00810c20001b0000", "ap  -> fw0 ep 20 00810c20001a8000"]
# Stage B (E): the pre-stage-B happy path (receipts g17-boot-01 at 32ec3e8 and
# stageB-base at df9208b): its transcript, and its 784-byte version 1 trace.
PINNED_TRANSCRIPT_SHA256 = "e747849544885efec26d14074cba30594b1b56fe39c2dbd9331a6202ecbdc7c0"
PINNED_TRACE_V1_SHA256 = "853749f413947dc4f7ce7c0ae8b9f916e9589e6d07f307f6ad0e2d1f57ba1742"
TRACE_V1_SIZE = 784
TRACE_V2_SIZE = 1024
TRACE_V3_SIZE = 1184  # stage B group 3: + struct agxw_kmd_wait_record
# Mutants of the code after a power loss or a SoC sleep: replayed with those
# sections alone.
SLEEP_MUTANTS = [
    ("hold-reads-a-coprocessor", "    b->soc_saved[0] = sgx_read(b, PMGR_GPX);\n",
     "    b->soc_saved[0] = sgx_read(b, PMGR_GPX) + 0u * hw_read32(b, AGXW_G17_WINDOW_GFX, CPU_CONTROL);\n",
     "S1 S14"),
    ("hold-ignores-the-floor", "b->current_effort != 0u || b->roles", "b->roles", "S2: a floor set"),
    ("hold-ignores-a-report", "|| agxw_g17_boot_reports_need_wake(b))\n        return AGXW_G17_BOOT_ERR_BUSY",
     ")\n        return AGXW_G17_BOOT_ERR_BUSY", "S2: a report waiting"),
    ("held-access-let-through", "    if (!b->soc_held)\n        return 0;", "    if (b != NULL)\n        return 0;",
     "S3: a doorbell"),
    ("held-stop-allowed", "b->retained_stop == 0u) || b->soc_held ||", "b->retained_stop == 0u) ||",
     "S3: no stop"),
    ("held-tlb-swallowed", "static inline int agxw_boot_tlb_off(struct agxw_g17_boot *b)\n{\n",
     "static inline int agxw_boot_tlb_off(struct agxw_g17_boot *b)\n{\n    if (b->soc_held)\n        return 1;\n",
     "S3: a TLB invalidation"),
    ("restart-without-a-sleep", "    if (slept == 0u)\n", "    if (0)\n", "S5: no sleep"),
    ("raise-not-waited-for", "PS_ACTUAL(v = sgx_read(b, offset)) != PS_ACTIVE; i++)",
     "PS_ACTUAL(v = sgx_read(b, offset)) != PS_ACTIVE && i < 1; i++)", "S7"),
    ("gfx-before-gfx1", "order[AGXW_G17_ROLES] = {AGXW_G17_ROLE_GFX1, AGXW_G17_ROLE_GFX};\n    uint32_t v,",
     "order[AGXW_G17_ROLES] = {AGXW_G17_ROLE_GFX, AGXW_G17_ROLE_GFX1};\n    uint32_t v,", "S4 S6 S14"),
    ("mailbox-left-off", "hw_read32(b, w, I2A_CONTROL) | CONTROL_RECV_ENABLE", "hw_read32(b, w, I2A_CONTROL)",
     "S7"),
    ("gating-forgotten", "    sgx_write(b, GATING_CONTROL, sgx_read(b, GATING_CONTROL) & ~GATING_DISABLE);\n",
     "", "S4 S6 S14"),
    ("boot-control-forgotten", "    if (v == 0x30000u)\n        sgx_write(b, BOOT_CONTROL, v | 1u);\n    else if",
     "    if (v == 0x30000u)\n        (void)v;\n    else if", "S4 S6 S14"),
    ("cold-epmap-reply", "if (p->allow_warm_epmap && b->warm) {", "if (0) {", "S7"),
    ("ring-from-before", "        r->rx.head = r->rx.count = 0;\n", "", "S8: the old message"),
    ("flags-from-before", "        r->hello_done = r->epmap_done = r->iop_ack = r->ap_ack = r->crashed = 0;\n", "",
     "S8 S10"),
    ("set-run-bit-ignored", "    if (b->roles[0].cpu_started || b->roles[1].cpu_started)\n", "    if (0)\n", "S9"),
    ("cold-patience", "b->warm ? RTKIT_WARM_WAIT_US : RTKIT_WAIT_US", "RTKIT_WAIT_US", "S8 S10"),
    ("failed-restart-left-open", "        agxw_g17_boot_fault(b, status, b->trace.detail);\n", "", "S9"),
    ("faulted-touched-after-a-sleep", "if (slept != 0u || memory_lost(b) != AGXW_G17_POWER_KEPT || soc_raise",
     "if (memory_lost(b) != AGXW_G17_POWER_KEPT || soc_raise", "S11: after a sleep"),
    ("owed-stop-forgotten", "        power_hook(b, AGXW_G17_POWER_HOOK_ON);\n        cpu_stop_all(b);\n",
     "        power_hook(b, AGXW_G17_POWER_HOOK_ON);\n", "S11: without one"),
    ("new-memory-not-seen", "    if (memory_lost(b) != AGXW_G17_POWER_KEPT)\n    {\n", "    if (0)\n    {\n", "S12"),
    ("auto-state-lost", "    return v | (saved & PS_AUTO) | PS_ACTIVE;", "    return v | (saved & 0u) | PS_ACTIVE;",
     "S13 S15"),
    ("auto-enable-lost", "(b->soc_saved[index] & PS_AUTO_ENABLE));", "0u);", "S4 S6 S14"),
    ("handler-not-told-restart", "    power_hook(b, AGXW_G17_POWER_HOOK_RESTART);\n", "", "S4 S6 S14"),
    ("power-on-note-dropped", "        if ((status = send(b, role, EP_CONTROL, POWER_TRANSITION_END)) != 0)\n"
     "            return status;\n    return 0;", "        (void)status;\n    return 0;", "S4 S6 S14"),
]
# Mutants of the hand-over to an updated driver (H1-H7).
HANDOVER_MUTANTS = [
    ("handover-callbacks-left", "    memset(&b->ops, 0, sizeof(b->ops));\n    memset(&b->config.uat_ops",
     "    memset(&b->config.uat_ops", "H2: 0: nothing of it"),
    ("handover-table-callbacks-left", "    memset(&b->mapper.ops, 0, sizeof(b->mapper.ops));\n", "",
     "H2: 0: nothing of it"),
    ("handover-config-left", "    memset(&b->config.graph_ops, 0, sizeof(b->config.graph_ops));\n", "",
     "H2: 0: nothing of it"),
    ("handover-backend-left", "    b->backend_ops = NULL;\n", "", "H2: 0: nothing of it"),
    ("handover-of-a-live-session", "if (!agxw_g17_boot_handover_ready(b) || !b->soc_held)\n",
     "if (!agxw_g17_boot_handover_ready(b))\n", "H1: not held"),
    ("handover-of-a-faulted-session", "!b->running || b->faulted || b->powered_off || b->suspended_off || b->warm ||",
     "!b->running || b->powered_off || b->suspended_off || b->warm ||", "H1: faulted"),
    ("handover-in-a-table-change", "        b->mapper.transaction_active || b->mapper.recovery_required ||\n"
     "        b->g15 != NULL", "        b->mapper.recovery_required ||\n        b->g15 != NULL",
     "H1: a map being changed"),
    ("handover-taken-from-its-driver", "!b->soc_held || b->backend_ops != NULL ||\n"
     "        b->ops.read32 != NULL || b->mapper.ops.read64 != NULL)", "!b->soc_held)", "H4: 0: not adopted"),
    ("handover-callback-unchecked", "ops->tlbi_all == NULL || ops->alloc_dma == NULL ||\n        uat_ops",
     "ops->tlbi_all == NULL ||\n        uat_ops", "H4: 0: a driver without callback 1"),
]
POWER_MUTANTS = {"idle-domain-is-a-loss", "upper-root-not-seen"} | \
    {m[0] for m in SLEEP_MUTANTS + HANDOVER_MUTANTS}
SHARED_MUTANTS = {
    "old-equality-check": "agxw_boot_common.c",
    "held-access-let-through": "agxw_boot_common.h",
    "held-tlb-swallowed": "agxw_boot_common.h",
    "cold-epmap-reply": "agxw_rtkit_common.c",
}
TIMESTAMP_OFFSET = 216  # offsetof(struct agxw_g17_boot_trace, timestamp), uint64


def v1_prefix(trace):
    """The version 1 fields of a trace, with the header as version 1 wrote it."""
    head = bytearray(trace[:TRACE_V1_SIZE])
    struct.pack_into("<II", head, 4, 1, TRACE_V1_SIZE)
    return bytes(head)


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    core = ROOT / "drivers/AppleAgxWddm/core"
    uat = ROOT / "drivers/AppleAgxWddm/core"
    sources = [HERE / "replay.c", HERE / "run.py", HERE / "FAILURE-MODEL.md",
               ROOT / "tests/image_pointers.h",
               HERE / "decode-g17-counter-check-v1.py", HERE / "decode-g17-waits-v1.py",
               HERE / "decode-trace-v2.c", HERE / "decode-trace-v3.c",
               core / "agxw_kmd_wait.h",
               core / "agxw_boot_common.c", core / "agxw_boot_common.h",
               core / "agxw_rtkit_common.c", core / "agxw_rtkit_common.h",
               core / "agxw_g14_v27_2_boot.c", core / "agxw_g15_boot.c",
               core / "agxw_g16x_boot.c", core / "agxw_g18_boot.c",
               core / "agxw_agx3_boot.c", core / "agxw_agx3_boot.h", core / "agxw_agx3_graph.c",
               core / "agxw_agx3_graph.h", core / "agxw_agx3_generated.h", core / "agxw_kernel_uat.c",
               core / "agxw_kernel_uat.h", uat / "agx_uat.c", uat / "agx_uat.h"]
    report = {"result": "incomplete",
              "scope": "offline production C startup core against a modelled J813; "
                       "not hardware qualification",
              "linux_reference": REVISION,
              "sources": {str(p.relative_to(ROOT)): sha(p) for p in sources},
              "commands": []}

    def run(command, name, timeout=600):
        command = list(map(str, command))
        report["commands"].append(command)
        with (out / name).open("wb") as log:
            return subprocess.run(command, cwd=ROOT, stdout=log, stderr=subprocess.STDOUT,
                                  timeout=timeout).returncode

    try:
        cc = os.environ.get("CC", "clang")
        build = [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-g",
                 "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined",
                 "-fno-omit-frame-pointer", "-I", core, "-I", uat, HERE / "replay.c",
                 core / "agxw_boot_common.c", core / "agxw_rtkit_common.c",
                 core / "agxw_agx3_boot.c", core / "agxw_g14_v27_2_boot.c", core / "agxw_g15_boot.c",
                 core / "agxw_g16x_boot.c", core / "agxw_g18_boot.c",
                 core / "agxw_agx3_graph.c", core / "agxw_kernel_uat.c",
                 uat / "agx_uat.c", "-o", out / "replay"]
        assert run(build, "build.log") == 0, "build failed"
        rc = run([out / "replay", out], "replay.log")
        log = (out / "replay.log").read_text()
        report["replay_returncode"] = rc
        report["failures"] = [line for line in log.splitlines()
                              if line.startswith(("FAIL", "VIOLATION"))]
        result = [line for line in log.splitlines() if line.startswith("RESULT ")]
        assert rc == 0 and result and result[-1].startswith("RESULT PASS "), "replay failed"
        report["checks"] = int(result[-1].split()[-1])
        assert report["checks"] >= MIN_CHECKS, "too few checks"
        transcript = (out / "transcript.txt").read_text().splitlines()
        doorbells = [line for line in transcript if " ep 20 0081" in line]
        assert doorbells == EXPECTED_DOORBELLS, f"doorbells {doorbells}"
        trace = (out / "trace.bin").read_bytes()
        magic, version, size, stage, failed = struct.unpack_from("<5I", trace)
        assert (magic, version, size, failed) == (0x42373147, 3, len(trace), 0), "trace header"
        assert size == TRACE_V3_SIZE, "trace v3 size"
        assert stage == 20, "trace stage is not RUNNING"
        report["trace"] = {"bytes": len(trace), "sha256": sha(out / "trace.bin"), "stage": stage}
        report["transcript"] = {"messages": len(transcript),
                                "sha256": sha(out / "transcript.txt")}
        # Stage B (E): count mode reproduces the pre-stage-B receipt byte for
        # byte; time mode sends the same messages and keeps every version 1
        # field except the counter timestamp.
        counted = (out / "trace-count.bin").read_bytes()
        prefix = v1_prefix(counted)
        same = {
            "transcript_count_equals_pinned":
                sha(out / "transcript-count.txt") == PINNED_TRANSCRIPT_SHA256,
            "transcript_time_equals_pinned": report["transcript"]["sha256"] == PINNED_TRANSCRIPT_SHA256,
            "trace_count_v1_equals_pinned":
                hashlib.sha256(prefix).hexdigest() == PINNED_TRACE_V1_SHA256,
        }
        timed = bytearray(v1_prefix(trace))
        timed[TIMESTAMP_OFFSET:TIMESTAMP_OFFSET + 8] = prefix[TIMESTAMP_OFFSET:TIMESTAMP_OFFSET + 8]
        same["trace_time_v1_equals_pinned_but_timestamp"] = \
            hashlib.sha256(bytes(timed)).hexdigest() == PINNED_TRACE_V1_SHA256
        # COUNTER-RATE-FAILURES.md (CR6): at 1 GHz the boot sends the firmware the
        # same messages as the pinned 24 MHz run.
        same["transcript_1ghz_equals_pinned"] = sha(out / "transcript-1ghz.txt") == PINNED_TRANSCRIPT_SHA256
        report["stage_b_early"] = same
        assert all(same.values()), f"stage B early-arrival comparison {same}"
        # The version 3 decoder (new file name; decode-trace.c and
        # decode-trace-v2.c are unchanged) reads version 1, 2 and 3 traces.
        build_decoder = [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", core, "-I", uat,
                         HERE / "decode-trace-v3.c", "-o", out / "decode-trace-v3"]
        assert run(build_decoder, "build-decoder.log") == 0, "decoder build failed"
        (out / "trace-v1.bin").write_bytes(prefix)
        v2 = bytearray(trace[:TRACE_V2_SIZE])
        struct.pack_into("<II", v2, 4, 2, TRACE_V2_SIZE)
        (out / "trace-v2.bin").write_bytes(bytes(v2))
        decoded = {}
        for name in ("trace.bin", "trace-count.bin", "trace-v1.bin", "trace-v2.bin"):
            rc = run([out / "decode-trace-v3", out / name], name + ".json.log")
            text = (out / (name + ".json.log")).read_text()
            assert rc == 0, f"decoder refused {name}"
            (out / (name.replace(".bin", "") + ".json")).write_text(text)
            decoded[name] = json.loads(text)
        assert decoded["trace-v1.bin"]["version"] == 1 and "waits" not in decoded["trace-v1.bin"]
        assert decoded["trace-v2.bin"]["version"] == 2 and "kmd_waits" not in decoded["trace-v2.bin"]
        assert decoded["trace-v2.bin"]["waits"] == decoded["trace.bin"]["waits"]
        assert decoded["trace.bin"]["version"] == 3 and "kmd_waits" in decoded["trace.bin"]
        waits = decoded["trace.bin"]["waits"]
        report["waits"] = waits
        assert all(w["timeouts"] == 0 and w["backstops"] == 0 for w in waits.values()), "happy-path expiry"
        # The new records, as the core wrote them, through their decoders.
        dec = {}
        for script, blob in (("decode-g17-counter-check-v1.py", "counter-check-1ghz.bin"),
                             ("decode-g17-waits-v1.py", "waits-1ghz.bin")):
            assert run(["python3", "-I", HERE / script, out / blob], blob + ".json") == 0, "decode " + blob
            dec[blob] = json.loads((out / (blob + ".json")).read_text())
        c = dec["counter-check-1ghz.bin"]
        assert (c["check"], c["counter_hz"], c["measured_hz"], c["ticks_per_us"], c["qpc_hz"]) == \
            ("ok", 1000000000, 1000000000, 1000, 1000000000) and len(c["windows"]) == 5, c
        w = dec["waits-1ghz.bin"]["waits"]
        assert w["epmap"]["last_end"] == "condition" and w["epmap"]["last_polls"] >= 1, w
        assert w["initdata"]["last_end"] == "condition", w
        report["records"] = dec
        # Mutants (COUNTER-RATE-FAILURES.md): each must fail the replay.
        mutants = []
        for name, old, new, witness in [
            ("old-equality-check", "if (hz == 0u || (hz % 1000000u) != 0u",
             "if (hz != UINT64_C(24000000) || (hz % 1000000u) != 0u",
             "1 GHz (boot 160): admitted and RUNNING"),
            ("deadline-24mhz-constant", "now - start >= (uint64_t)deadline_us * b->ticks_per_us",
             "now - start >= (uint64_t)deadline_us * 24u", "expires at"),
            ("idle-domain-is-a-loss", "    return memory_lost(b);\n",
             "    if (PS_ACTUAL(sgx_read(b, PMGR_GFX)) != PS_ACTIVE)\n"
             "        return AGXW_G17_POWER_LOST_ROOT;\n"
             "    return memory_lost(b);\n", "R6: a GFX word"),
            ("upper-root-not-seen", "ld64(g[AGXW_G17_REGION_TTBS].cpu, 8) != (b->trace.upper_root | TTB_VALID)",
             "0", "R2: a new TTBAT root 1"), *SLEEP_MUTANTS, *HANDOVER_MUTANTS]:
            target = core / SHARED_MUTANTS.get(name, "agxw_agx3_boot.c")
            source = target.read_text()
            assert source.count(old) == 1, name
            d = out / ("mutant-" + name)
            d.mkdir()
            mutated = d / target.name
            mutated.write_text(source.replace(old, new, 1))
            mb = build.copy()
            if target.suffix == ".h":
                # Load the mutated inline helpers before quoted includes find
                # the original header beside each production translation unit.
                mb[1:1] = ["-include", mutated]
            else:
                mb[mb.index(target)] = mutated
            mb[mb.index("-o") + 1] = str(d / "replay")
            assert run(mb, "mutant-" + name + "-build.log") == 0, "mutant build " + name
            # A power-loss mutant needs only those sections (seconds, not the whole replay).
            section = ["power"] if name in POWER_MUTANTS else []
            mrc = run([d / "replay", d, *section], "mutant-" + name + ".log", timeout=900)
            mlog = (out / ("mutant-" + name + ".log")).read_text()
            fails = [l for l in mlog.splitlines() if l.startswith("FAIL") and witness in l]
            killed = mrc != 0 and bool(fails)
            if name == "old-equality-check":  # it reproduces boot 160's admit exactly
                killed = killed and "detail c0f000003b9aca00" in fails[0]
            mutants.append({"name": name, "killed": killed, "first": fails[0][:200] if fails else None})
            assert killed, "mutant survived: " + name
        report["mutants"] = mutants
        report["result"] = "passed"
    except Exception as error:
        report["error"] = f"{type(error).__name__}: {error}"
        raise
    finally:
        (out / "result.json").write_text(json.dumps(report, indent=2) + "\n")
        print(json.dumps({"result": report["result"], "receipt": str(out / "result.json")}))


if __name__ == "__main__":
    main()
