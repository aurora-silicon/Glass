#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Present-recopy acceptance workflow (SNAPSHOT-FLIP-FAILURES.md, fix (b)).

Builds the actual display bodies of AppleAgxWddmDisplay.c (flip start, per-blt
flip trigger, flip worker, surface cache and snapshot-slot decision, present
completion, quiesce, finalize) twice: from the worktree (the code under test)
and from --base (default 96fbc24, the parent of the fix), each against the
same models (model-kmd.c) and the same DCP (dcp-model.c on the AppleDisplay
session core and simulated DCP). Every case runs on both; result.json records
which cases fail on the base and pass on the code, pins every input and keeps
each run's output. Offline; create-only output folder.
"""
import argparse, hashlib, json, os, pathlib, subprocess, sys

H = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(H))
import build_kmd  # noqa: E402

RETIRED = ("        if (retired == 0u) {\n            continue;\n        }\n"
           "        /* Before the first present both are retired: take the older. */\n")
PENDING_SKIP = ("        found++;\n        if (InterlockedCompareExchange(\n"
                "                &Adapter->DisplayPendingPresent.InUse, 0, 0) != 0 &&\n"
                "            Adapter->DisplayPendingPresent.Surface == surface) {\n            continue;\n        }\n")
PENDING_BREAK = ("        } else if (InterlockedCompareExchange(\n"
                 "                       &adapter->DisplayPendingPresent.InUse, 0, 0) != 0) {\n"
                 "            breakReason = AGXW_DISPLAY_WORKER_BREAK_PENDING_PRESENT;\n        }\n")
FILL = ("    status = AgxwStandardSnapshotFillLocked(\n"
        "        Adapter, View->Allocation, Length, target_slot);\n")
# The reviewer's three mutants, applied to the code under test; each must fail a case.
QUEUE_PENDING = ("        (InterlockedCompareExchange(\n"
                 "             &Adapter->DisplayPendingPresent.InUse, 0, 0) == 0 &&\n"
                 "         AgxwDisplayHasReadyFlip(Adapter));\n")
# Ruling 8 (b): the completion drain's cookie latch back on the CONTENT_PROMISED
# flag test, whatever condition the driver line puts there. On a tree whose
# latch already is that test the mutant equals the code and is reported so.
LATCH_SET = ("                (VOID)InterlockedExchange64(\n"
             "                    &Adapter->DisplayFlipDisplayedAddress,\n"
             "                    Adapter->DisplayPendingPresent.PrimaryAddress.QuadPart);\n")
FLAG_TEST = ("            if (((ULONG)InterlockedCompareExchange(\n"
             "                     &Adapter->DisplayPendingPresentSetAddressFlags, 0, 0) &\n"
             "                 AGXW_DISPLAY_FLIP_FLAG_CONTENT_PROMISED) != 0u) {\n")


def latch_on_flag_test(disp):
    assert disp.count(LATCH_SET) == 1, ('latch site', disp.count(LATCH_SET))
    i = disp.index(LATCH_SET)
    j = disp.rindex('\n            if (', 0, i) + 1
    k = disp.index(') {\n', j) + 4
    assert k <= i, 'the latch is not directly under an if'
    return disp[:j] + FLAG_TEST + disp[k:]


# Ruling 8, the main writer's planned change: QueueFlipForBlt stores 0 as its
# flip slot's SetAddress flags. Mutant: any statement in AgxwDisplayQueueFlipForBlt
# that writes DisplayFlipSlotSetAddressFlags is removed (none today: identical).
def blt_keeps_stale_flags(disp):
    import re
    start = disp.index('\nNTSTATUS AgxwDisplayQueueFlipForBlt(')
    end = disp.index('\n}\n', start)
    body = re.sub(r'\n[^\n;]*DisplayFlipSlotSetAddressFlags\s*\[[^;]*;', '\n        ; /* mutant */', disp[start:end])
    return disp[:start] + body + disp[end:]


def swap(needle, replacement):
    """An exact-text mutant that is identical to the code where the needle is absent."""
    def edit(disp):
        n = disp.count(needle)
        assert n <= 1, ('mutant needle', needle[:60], n)
        return disp.replace(needle, replacement)
    return edit


MUTANTS = [
    # The refill takes a slot that is NOT retired: in steady state that is the one on screen.
    ('copy-into-current', [(RETIRED, "        if (retired != 0u) {\n            continue;\n        }\n"
                                     "        /* Before the first present both are retired: take the older. */\n")]),
    # The worker runs while a present is pending and refills that present's own slot.
    ('copy-into-pending', [(QUEUE_PENDING, "        AgxwDisplayHasReadyFlip(Adapter);\n"),
                           (PENDING_BREAK, "        }\n"),
                           (PENDING_SKIP, PENDING_SKIP.replace("{\n            continue;\n        }",
                                                                "{\n            target = surface;\n"
                                                                "            target_slot = slot;\n"
                                                                "            break;\n        }"))]),
    # The slot is presented without the copy (the stale bytes the DCP must catch).
    ('present-without-copy', [(FILL, "    status = STATUS_SUCCESS;\n")]),
    ('latch-on-flag-test', [(latch_on_flag_test, None)]),
    ('blt-keeps-stale-flags', [(blt_keeps_stale_flags, None)]),
    # The SetAddress marker accepted for any owner, not only the unified one.
    ('marker-any-owner', [(swap("                (AgxwIsUnifiedOwner(Adapter) &&\n"
                                "                 ((ULONG)InterlockedCompareExchange(\n",
                                "                (TRUE &&\n"
                                "                 ((ULONG)InterlockedCompareExchange(\n"), None)]),
    # The blt's store-0 applied to every owner (the reviewer's adjustment (a)).
    ('blt-clears-any-owner', [(swap("    if (AgxwIsUnifiedOwner(Adapter))\n"
                                    "        Adapter->DisplayFlipSlotSetAddressFlags[\n"
                                    "            (ULONG)(slot - &Adapter->DisplayFlipSlots[0])] = 0u;\n"
                                    "    {\n",
                                    "    if (TRUE)\n"
                                    "        Adapter->DisplayFlipSlotSetAddressFlags[\n"
                                    "            (ULONG)(slot - &Adapter->DisplayFlipSlots[0])] = 0u;\n"
                                    "    {\n"), None)]),
]
# 0.20.3.0 origin counter (design r2 A7): each dies by its witness line in its own case (the witness rule; the
# mutants above keep G11's any-case rule).
ORIGIN_MUTANTS = [
    ('mo-swapped', [("        (SetAddressFlags & AGXW_DISPLAY_FLIP_FLAG_FROM_SET_ADDRESS) != 0u,\n",
                     "        (SetAddressFlags & AGXW_DISPLAY_FLIP_FLAG_FROM_SET_ADDRESS) == 0u,\n")],
     'origin-counts', 'FAIL origin: set_address_copies == 3 (the flips from DxgkDdiSetVidPnSourceAddress)'),
    ('mo-every-refill', [("    if (!due)\n        return;\n", ""),
                         ("    (VOID)ZwSetValueKey(key, &name, 0, REG_BINARY, &record, sizeof(record));\n",
                          "    if (due)\n        (VOID)ZwSetValueKey(key, &name, 0, REG_BINARY, &record, sizeof(record));\n")],
     'origin-flush-with-v1', 'FAIL five more refills within the second: neither value written again'),
]
CASES = ['h1-modeset-01', 'h1-modeset-05', 'blt-after-01', 'blt-after-04', 'blt-after-05', 'non-unified-cookie',
         'modeset-missing-01', 'modeset-missing-05', 'null-allocation-set',
         'cookie-modechange', 'h1-sequence', 'cookie-flip', 'cookie-blt', 'fresh-each-present', 'record-counts', 'hold-both-busy', 'first-into-slot0', 'quiesce-race', 'stuck-swap',
         'no-dart-per-present', 'three-buffers', 'byte-exact', 'destroyed-allocation', 'partial-copy',
         'origin-counts', 'origin-flush-with-v1']


# 0.20.3.0 origin counter: the pinned decoder's own cases. The coordinator's ruling of 2026-11-19: 56 bytes, a header
# of four u32 (magic 'J13O', version 1, byte count 56, a reserved word written zero) and five u64 counts; the decoder
# refuses, and names, a reserved word not zero, a byte count other than 56 for version 1 and a version it does not
# know. Failure modes: a well-formed record misread (dec-accepts); each refusal missing or not naming itself
# (dec-reserved-nonzero, dec-bytes-not-56, dec-unknown-version); a blob shorter than its byte count read (dec-length).
ORIGIN_DECODER = build_kmd.R / 'integration/j813-unified-display/decode-refill-origin-v1.py'


def origin_blob(version=1, size=56, reserved=0, counts=(3, 4, 7, 0, 2), length=None):
    import struct
    b = struct.pack('<4I5Q', 0x4F33314A, version, size, reserved, *counts)
    return b if length is None else b[:length]


def decoder_cases(o):
    cases = [('dec-accepts', origin_blob(), None),
             ('dec-reserved-nonzero', origin_blob(reserved=1), 'reserved'),
             ('dec-bytes-not-56', origin_blob(size=48), 'byte count'),
             ('dec-unknown-version', origin_blob(version=2), 'version'),
             ('dec-length', origin_blob(length=48), 'length')]
    where = o / 'origin-decoder'
    where.mkdir()
    out = {}
    for name, blob, refusal in cases:
        p = where / (name + '.bin')
        p.write_bytes(blob)
        r = subprocess.run([sys.executable, '-I', str(ORIGIN_DECODER), str(p)], capture_output=True, text=True)
        if refusal is None:
            try:
                d = json.loads(r.stdout)
            except ValueError:
                d = {}
            ok = r.returncode == 0 and tuple(d.get(k) for k in ('set_address_copies', 'blt_represent_copies',
                                                                 'whole_map_copies', 'whole_map_fallbacks',
                                                                 'flushes')) == (3, 4, 7, 0, 2)
            what = 'a well-formed 56-byte record decodes to its five counts (3, 4, 7, 0, 2)'
        else:
            last = (r.stderr.strip().splitlines() or [''])[-1]
            ok = r.returncode != 0 and refusal in last
            what = 'refused, and the refusal names the %s' % refusal
        out[name] = {'result': 'PASS' if ok else 'FAIL', 'line': '%s %s: %s' % ('PASS' if ok else 'FAIL', name, what),
                     'returncode': r.returncode, 'stdout': r.stdout[-400:], 'stderr': r.stderr[-400:]}
    return out


def origin_decoded(o, case_log):
    """Case 23 (origin-counts) on the code: its two records through the pinned decoder, with its V1 cross-check."""
    import re
    text = case_log.read_text() if case_log.exists() else ''
    m = re.search(r'(?m)^RECORD-ORIGIN ([0-9a-f]+)$', text)
    v = re.search(r'(?m)^RECORD-V1 ([0-9a-f]+)$', text)
    what = 'origin-counts: its records decode with decode-refill-origin-v1.py (3 and 4; copies and flushes match V1)'
    res = {'result': 'FAIL', 'line': 'FAIL ' + what}
    if not m or not v:
        return res
    ob, vb = o / 'origin-counts-origin.bin', o / 'origin-counts-v1.bin'
    ob.write_bytes(bytes.fromhex(m.group(1)))
    vb.write_bytes(bytes.fromhex(v.group(1)))
    r = subprocess.run([sys.executable, '-I', str(ORIGIN_DECODER), str(ob), str(vb)], capture_output=True, text=True)
    try:
        d = json.loads(r.stdout)
    except ValueError:
        d = {}
    x = d.get('cross_check', {})
    ok = r.returncode == 0 and d.get('set_address_copies') == 3 and d.get('blt_represent_copies') == 4 and \
        x.get('copies_match') is True and x.get('flushes_match') is True
    res.update(decoded=d, stderr=r.stderr[-400:], result='PASS' if ok else 'FAIL', line=('PASS ' if ok else 'FAIL ') + what)
    return res


def pin(p):
    b = pathlib.Path(p).read_bytes()
    return {'sha256': hashlib.sha256(b).hexdigest(), 'bytes': len(b)}


def run_cases(exe, where):
    out = {}
    for c in CASES:
        r = subprocess.run([str(exe), c], capture_output=True, text=True,
                           env=dict(os.environ, ASAN_OPTIONS='detect_leaks=0'))
        (where / ('case-%s.log' % c)).write_text(r.stdout + r.stderr)
        lines = r.stdout.strip().splitlines()
        try:
            j = json.loads(lines[-1])
        except (ValueError, IndexError):
            j = {'case': c, 'result': 'FAIL', 'error': 'no result line, rc %d' % r.returncode}
        j['returncode'] = r.returncode
        j['lines'] = [l for l in lines if l.startswith(('PASS ', 'FAIL '))]
        if r.returncode != 0:
            j['result'] = 'FAIL'
        out[c] = j
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', type=pathlib.Path, required=True)
    ap.add_argument('--base', default='96fbc24')
    # Ruling 8's driver line is checked against the driver as it was before it
    # (the takeover head the cases were written on): the non-unified case must
    # pass there too (no behaviour change on any other owner).
    ap.add_argument('--pre-ruling8', default='c8d4a57')
    a = ap.parse_args()
    o = a.out.resolve()
    o.mkdir(parents=True, exist_ok=False)
    rels = ['drivers/AppleAgxWddm/km/AppleAgxWddmDisplay.c', 'drivers/AppleAgxWddm/km/AppleAgxWddm.h',
            'common/display/AppleDisplayGpuInterface.h', 'common/display/AppleDisplay.h',
            'common/display/AppleDisplayPresentCore.h',
            'integration/j813-unified-display/SNAPSHOT-FLIP-FAILURES.md']
    inputs = [build_kmd.R / r for r in rels] + [H / n for n in ('run-present-recopy.py', 'build_kmd.py', 'slicer.py',
                                                                'shim.h', 'model-kmd.c', 'dcp-model.c', 'dcp-model.h',
                                                                'present-e2e.c')]
    inputs += build_kmd.display_cores() + [build_kmd.R / 'common/display/tests/AppleDisplayDirectSessionCoreTests.c']
    inputs += [ORIGIN_DECODER]
    before = {str(p): pin(p) for p in inputs}
    head = subprocess.run(['git', '-C', str(build_kmd.R), 'rev-parse', 'HEAD'], capture_output=True, text=True,
                          env=dict(os.environ, GIT_OPTIONAL_LOCKS='0')).stdout.strip()
    # A receipt names its commit only when the tree is clean (build/ is ignored).
    dirty = subprocess.run(['git', '-C', str(build_kmd.R), 'status', '--porcelain'], capture_output=True, text=True,
                           env=dict(os.environ, GIT_OPTIONAL_LOCKS='0')).stdout.splitlines()
    base = subprocess.run(['git', '-C', str(build_kmd.R), 'rev-parse', a.base], capture_output=True, text=True,
                          env=dict(os.environ, GIT_OPTIONAL_LOCKS='0')).stdout.strip()
    runs = {}
    for label, rev in (('code', None), ('base', a.base), ('pre_ruling8', a.pre_ruling8)):
        where = o / label
        exe, cmds = build_kmd.build(where, rev)
        runs[label] = {'rev': rev or 'worktree', 'commands': cmds, 'cases': run_cases(exe, where)}
    mutants = []
    disp = build_kmd.source('drivers/AppleAgxWddm/km/AppleAgxWddmDisplay.c', None)
    for name, edits in MUTANTS:
        if build_kmd.apply_mutants(disp, edits) == disp:
            mutants.append({'name': name, 'identical_to_code': True, 'killed': None, 'killed_by': []})
            continue
        where = o / 'mutants' / name
        exe, _ = build_kmd.build(where, None, mutate=edits)
        res = run_cases(exe, where)
        killers = sorted(c for c, v in res.items() if v['result'] != 'PASS')
        mutants.append({'name': name, 'killed': bool(killers), 'killed_by': killers})
    for name, edits, case, witness in ORIGIN_MUTANTS:
        where = o / 'mutants' / name
        exe, _ = build_kmd.build(where, None, mutate=edits)
        res = run_cases(exe, where)
        killers = sorted(c for c, v in res.items() if v['result'] != 'PASS')
        hit = witness in res.get(case, {}).get('lines', []) and \
            witness not in runs['code']['cases'].get(case, {}).get('lines', [])
        mutants.append({'name': name, 'killed': hit, 'killed_by': killers, 'witness_case': case, 'witness': witness})
    runs['mutants'] = mutants
    decoder = decoder_cases(o)
    decoded = origin_decoded(o, o / 'code' / 'case-origin-counts.log')
    same_elsewhere = runs['pre_ruling8']['cases']['non-unified-cookie']['result'] == 'PASS'
    code_ok = all(c['result'] == 'PASS' for c in runs['code']['cases'].values()) and \
        all(m['killed'] for m in mutants if not m.get('identical_to_code')) and same_elsewhere and \
        all(c['result'] == 'PASS' for c in decoder.values()) and decoded['result'] == 'PASS'
    fails_on_base = sorted(c for c, v in runs['base']['cases'].items() if v['result'] != 'PASS')
    assert all(pin(pathlib.Path(p)) == v for p, v in before.items()), 'an input changed during the run'
    result = {
        'result': 'PASS' if code_ok else 'FAIL', 'hardware_qualified': False, 'head': head, 'base': base,
        'tree_clean': not dirty, 'tree_dirty_paths': dirty,
        'cases_passing_on_code': sorted(c for c, v in runs['code']['cases'].items() if v['result'] == 'PASS'),
        'cases_failing_on_base': fails_on_base,
        'cases_failing_before_ruling8': sorted(c for c, v in runs['pre_ruling8']['cases'].items()
                                               if v['result'] != 'PASS'),
        'non_unified_unchanged': same_elsewhere, 'runs': runs, 'inputs': before,
        'origin_decoder_cases': decoder, 'origin_decoder_sha256': pin(ORIGIN_DECODER)['sha256'],
        'origin_decoded': decoded,
        'modelled': ['Windows kernel services, work items (run by a pump), DPC requests, DXGK callbacks',
                     'Memory.c: the byte copy into a snapshot slot (fix: FillLocked/SlotPages; base: the '
                     'acquire on a cache miss), allocation views; exact, counted, lock state recorded',
                     'the DCP: AppleDisplay session core + simulated DCP (dcp-model.c), per-word byte check'],
    }
    (o / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    print(json.dumps({'result': result['result'], 'head': head, 'tree_clean': not dirty,
                      'failing_on_code': sorted(c for c, v in runs['code']['cases'].items() if v['result'] != 'PASS'),
                      'code': result['cases_passing_on_code'],
                      'fails_on_base': fails_on_base,
                      'fails_before_ruling8': result['cases_failing_before_ruling8'],
                      'non_unified_unchanged': same_elsewhere,
                      'origin_decoder': [c['line'] for c in decoder.values()] + [decoded['line']],
                      'mutants': {m['name']: ('identical to code' if m.get('identical_to_code') else m['killed_by'])
                                  for m in mutants}}))
    return 0 if code_ok else 1


if __name__ == '__main__':
    raise SystemExit(main())
