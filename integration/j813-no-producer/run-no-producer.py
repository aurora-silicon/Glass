#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Stage E section C (FULL-NO-PRODUCER-FAILURES.md FP15-FP17, FP19): the
cases the main full-start workflow lacks.

1. np-gate-e2e: the actual AgxwUnifiedNoProducerRefuse + agxw_unified_np_classify:
   every bound NULL, empty and one byte short (exact-size heap buffers under
   ASan), each kind's counter and journal fields, the state clear, the gate
   version; and, against np-stub-classify.c, an out-of-range kind clamped.
2. np-present-e2e: with the state SET, the actual CDD present copy and DCP
   snapshot (the run-standard.py extraction) complete and never reach the
   gate, while the same adapter refuses a render submit.
3. Source checks over km/*.c: the gate's one call site and its position, the
   only way into the G17 job core, and present/paging/render DDIs that cannot
   reach it (a regex call graph; file:line evidence in result.json).
4. Mutants that must be killed.
The existing g17-job and g17-refusal workflows (state clear = today) run
separately, unchanged. Offline; create-only output; result.json pins inputs.
"""
import argparse, hashlib, json, pathlib, re, subprocess, sys

R = pathlib.Path(__file__).resolve().parents[2]
H = pathlib.Path(__file__).resolve().parent
D = R / 'drivers/AppleAgxWddm'
K, C = D / 'km', D / 'core'
P = R / 'integration/j813-primary-ownership'
UAT = R / 'drivers/AppleAgxGpu/cores/agx-uat-core'
CC = '/opt/homebrew/opt/llvm/bin/clang'
sys.path.insert(0, str(P))
from run import function  # noqa: E402  (the standard workflow's own extractor)


def pin(p):
    b = pathlib.Path(p).read_bytes()
    return {'sha256': hashlib.sha256(b).hexdigest(), 'bytes': len(b)}


def fn(text, name):
    m = re.search(r'(?m)^(?:static |FORCEINLINE )?[^\n]*\b' + name + r'\(', text)
    assert m, name
    return text[m.start():text.index('\n}\n', m.start()) + 3]


def line_of(text, index):
    return text.count('\n', 0, index) + 1


DEF = re.compile(r'(?m)^(?:static\s+|FORCEINLINE\s+|__forceinline\s+|inline\s+)*'
                 r'[A-Za-z_][\w \t\*]*?\b([A-Za-z_]\w*)\(([^;{}]*?)\)\s*\{')
KEYWORDS = {'if', 'for', 'while', 'switch', 'return', 'sizeof', 'defined'}


def definitions(texts):
    """name -> (file, start, end) for every column-0 function definition."""
    out = {}
    for name, text in texts.items():
        for m in DEF.finditer(text):
            f = m.group(1)
            if f in KEYWORDS:
                continue
            end = text.find('\n}\n', m.start())
            if end > 0:
                out.setdefault(f, (name, m.start(), end + 3))
    return out


def call_graph(texts, defs):
    graph = {}
    for f, (name, a, b) in defs.items():
        body = texts[name][a:b]
        head = body.index('{')
        graph[f] = {c for c in re.findall(r'\b([A-Za-z_]\w*)\s*\(', body[head:]) if c in defs and c != f}
    return graph


def callers(graph, target):
    return sorted(f for f, cs in graph.items() if target in cs)


def reaches(graph, roots, targets):
    seen, todo = set(), [r for r in roots if r in graph]
    while todo:
        f = todo.pop()
        if f in seen:
            continue
        seen.add(f)
        todo.extend(graph.get(f, ()))
    return sorted(seen & set(targets))


def source_checks(texts):
    """Static facts the models do not run. Returns (checks, evidence)."""
    defs = definitions(texts)
    graph = call_graph(texts, defs)
    render = texts['AppleAgxWddmUnifiedRender.c']
    name, a, b = defs['AgxwG17RenderSubmitLocked']
    submit = render[a:b]
    gate = submit.find('AgxwUnifiedNoProducerRefuse(')
    later = ['AgxwG17rOpenJob(', 'AgxwG17rRebindJob(', 'agxw_g17_job_check_compute(',
             'AgxwPrimaryWritesAcquireLocked(', 'vm->PendingCount++', 'AgxwG17rPublish(',
             'agxw_vm_g17_fence_push(']
    sites = [(n, line_of(t, m.start())) for n, t in texts.items()
             for m in re.finditer(r'\bAgxwJ813NoProducerRefuse\(', t)
             if not re.match(r'NTSTATUS AgxwUnifiedNoProducerRefuse\(', t[t.rfind('\n', 0, m.start()) + 1:m.end()])]
    job = {}
    for n, t in texts.items():
        for m in re.finditer(r'\bagxw_g17_job_(open|submit|submit_compute|run_[a-z_]+)\(', t):
            owner = [f for f, (fn_, s, e) in defs.items() if fn_ == n and s <= m.start() < e]
            job.setdefault(owner[0] if owner else '?', []).append('%s:%d' % (n, line_of(t, m.start())))
    pending_enqueue = [(n, line_of(t, m.start())) for n, t in texts.items()
                       for m in re.finditer(r'vm->PendingCount\+\+', t)]
    probe = {f for f, (n, _, _) in defs.items() if n == 'AppleAgxWddmUnifiedGpu.c'}
    work = ['AgxwG17RenderSubmitLocked', 'AgxwUnifiedNoProducerRefuse', 'AgxwG17rOpenJob',
            'AgxwG17rRebindJob', 'AgxwG17rPublish', 'AgxwSubmitG17Locked']
    roots = {'present': ['AgxwPresent'], 'paging': ['AgxwBuildPagingBuffer', 'AgxwSubmitCommand'],
             'render (legacy DDI)': ['AgxwRender']}
    reach = {k: reaches(graph, v, work) for k, v in roots.items()}
    # Every way into a function: the DDI table and every address-taken function
    # (work items, DPCs, timers, callback tables) are roots.
    main_c = texts['AppleAgxWddm.c']
    ddi = set(re.findall(r'init\.DxgkDdi\w+\s*=\s*(\w+);', main_c))
    taken = set()
    for tx in texts.values():
        code = re.sub(r'/\*.*?\*/|//[^\n]*', ' ', tx, flags=re.S)
        taken |= {m.group(1) for m in re.finditer(r'\b([A-Za-z_]\w*)\b(?!\s*\()', code) if m.group(1) in defs}
    roots = sorted((ddi | taken) & set(defs))
    creators = {f for f in job}
    no_gate = {f: {c for c in cs if c != 'AgxwG17RenderSubmitLocked'} for f, cs in graph.items()
               if f != 'AgxwG17RenderSubmitLocked'}
    reached = reaches(no_gate, [r for r in roots if r != 'AgxwG17RenderSubmitLocked'], creators)
    probe_guard = re.search(r'AGXW_START_MODE_G17_BOOT_PROBE\)\s*\{\s*return AgxwG17StartDevice\(', main_c) is not None
    job_sets = [(n, line_of(tx, m.start()), m.group(1)) for n, tx in texts.items()
                for m in re.finditer(r'->Job\s*=(?!=)\s*([^;]+);', tx)]
    job_creators = {rhs.strip() for _, _, rhs in job_sets} - {'NULL'}
    checks = {
        'the gate has exactly one call site, in AgxwG17RenderSubmitLocked':
            len(sites) == 1 and sites[0][0] == 'AppleAgxWddmUnifiedRender.c' and a <= render.index('AgxwUnifiedNoProducerRefuse(', a) < b,
        'the gate runs before job open, rebind, compute check, write set, pending enqueue, publish and fence push':
            gate >= 0 and all(n not in submit or gate < submit.index(n) for n in later) and
            sum(1 for n in later if n in submit) >= 6,
        'AgxwG17RenderSubmitLocked has one caller, AgxwSubmitG17Locked, whose one caller is the submit DDI':
            callers(graph, 'AgxwG17RenderSubmitLocked') == ['AgxwSubmitG17Locked'] and
            callers(graph, 'AgxwSubmitG17Locked') == ['AgxwSubmitCommandVirtualInner'],
        'every km file (.c and .h) scanned: job-core calls sit only in the open/publish helpers or the G17.c boot probe':
            all(f in ('AgxwG17rOpenJob', 'AgxwG17rPublish') or f in probe for f in job),
        'the only gate site: with AgxwG17RenderSubmitLocked removed, no DDI or address-taken root reaches a job creator except the pending service publish and the boot probe':
            set(reached) <= {'AgxwG17rPublish', 'AgxwG17StartDevice'},
        'the pending service publishes only gated work: pending entries are enqueued only in AgxwG17RenderSubmitLocked, and a VM gets a job only from the job open or a move of an existing job':
            set(callers(graph, 'AgxwG17rPublish')) <= {'AgxwG17RenderSubmitLocked', 'AgxwG17rServiceSlotLocked'} and
            len(pending_enqueue) == 1 and pending_enqueue[0][0] == 'AppleAgxWddmUnifiedRender.c' and
            job_creators <= {'job', 'r->Job'},
        'the boot probe (G17.c job runs) is entered only in AGXW_START_MODE_G17_BOOT_PROBE, which never publishes an adapter':
            probe_guard and callers(graph, 'AgxwG17StartDevice') == ['AgxwStartDevice'],
        'job open and rebind are reached only from AgxwG17RenderSubmitLocked, and the open from the drain of what it queued':
            callers(graph, 'AgxwG17rOpenJob') == ['AgxwG17RenderSubmitLocked', 'AgxwG17rDrainPendingLocked'] and
            set(callers(graph, 'AgxwG17rRebindJob')) <= {'AgxwG17RenderSubmitLocked'},
        'present, paging and the legacy render DDI cannot reach the gate or the job core':
            all(not v for v in reach.values()),
        'the call graph is live: the submit DDI does reach the gate':
            'AgxwUnifiedNoProducerRefuse' in reaches(graph, ['AgxwSubmitCommandVirtual'], work),
    }
    evidence = {
        'gate_call_sites': ['%s:%d' % s for s in sites],
        'gate_definition': '%s:%d' % (defs['AgxwUnifiedNoProducerRefuse'][0],
                                       line_of(texts[defs['AgxwUnifiedNoProducerRefuse'][0]], defs['AgxwUnifiedNoProducerRefuse'][1])),
        'render_submit_locked': '%s:%d' % (name, line_of(render, a)),
        'later_steps': {n: 'AppleAgxWddmUnifiedRender.c:%d' % line_of(render, a + submit.index(n)) for n in later if n in submit},
        'callers': {f: callers(graph, f) for f in ('AgxwG17RenderSubmitLocked', 'AgxwSubmitG17Locked',
                                                  'AgxwG17rOpenJob', 'AgxwG17rRebindJob', 'AgxwG17rPublish')},
        'job_core_calls_by_function': job,
        'pending_enqueue': ['%s:%d' % s for s in pending_enqueue],
        'reach_from_roots': reach,
        'definitions_seen': len(defs),
        'roots': len(roots), 'ddi_roots': sorted(ddi & set(defs)),
        'creators_reached_without_the_submit': reached,
        'job_pointer_sets': ['%s:%d = %s' % s for s in job_sets],
    }
    return checks, evidence


def run(cmd, label, where, check=True, env=None):
    r = subprocess.run([str(c) for c in cmd], capture_output=True, text=True, env=env)
    (where / (label + '.log')).write_text(r.stdout + r.stderr)
    if check:
        assert r.returncode == 0, (label, r.returncode, (r.stdout + r.stderr)[-1500:])
    return r


def stage(where, j813, core, render_text):
    where.mkdir(parents=True, exist_ok=True)
    (where / 'gate.inc').write_text(fn(j813, 'AgxwUnifiedNoProducerRefuse'))
    (where / 'owner.inc').write_text(fn((K / 'AppleAgxWddm.h').read_text(), 'AgxwIsUnifiedOwner'))
    (where / 'agxw_unified_noprod.c').write_text(core)
    (where / 'AppleAgxWddmUnifiedRender.c.txt').write_text(render_text)


def build_gate(where, stub=False):
    srcs = [H / 'np-gate-e2e.c', H / 'np-stub-classify.c' if stub else where / 'agxw_unified_noprod.c']
    out = where / ('gate-stub' if stub else 'gate')
    cmd = [CC, '-std=c17', '-Wall', '-Wextra', '-Werror', '-g', '-fsanitize=address,undefined',
           '-fno-sanitize-recover=all', '-I' + str(where), '-I' + str(C), '-I' + str(UAT)]
    # The stub build runs only the clamp case; the rest of the file is unused there.
    cmd += (['-DNP_STUB_CLASSIFY', '-Wno-unused-function', '-Wno-unused-but-set-global',
                     '-Wno-unused-const-variable'] if stub else []) + ['-o', str(out)] + [str(s) for s in srcs]
    run(cmd, 'build-gate-stub' if stub else 'build-gate', where)
    return out, cmd


def present_build(where):
    """The run-standard.py extraction, with the two adapter fields appended."""
    where.mkdir(parents=True, exist_ok=True)
    t = (K / 'AppleAgxWddmMemory.c').read_text()
    g17 = (K / 'AppleAgxWddmUnifiedRender.c').read_text()
    block = t[t.index('#define AGXW_ALLOCATION_FALLBACK_BLOCK_MAGIC'):t.index('typedef struct _AGXW_OPEN_ALLOCATION')]
    pool = t[t.index('/* A bounded primary-only pool'):t.index('static NTSTATUS AgxwMemoryPrimaryArenaReserve(')]
    funcs = ['AgxwMemoryFallbackRecordsProvision', 'AgxwMemoryFallbackRecordsDestroy',
             'AgxwMemoryCopySourceIntoShadowLocked', 'AgxwMemoryCopyShadowBytesToSourcePageLocked',
             'AgxwStandardNativeReadyLocked', 'AgxwStandardNativeCopyLocked', 'AgxwPrimaryWriteAllocationValid',
             'AgxwPrimaryWritesQuarantineLocked', 'AgxwPrimaryWritesCancelLocked', 'AgxwPrimaryWritesValidateLocked',
             'AgxwPrimaryWritesPublishedLocked', 'AgxwPrimaryWritesCompleteLocked', 'AgxwCddRectInside',
             'AgxwCddFormatsByteCompatible', 'AgxwStandardShadow', 'AgxwStandardCpuReadyLocked',
             'AgxwStandardCddLocked', 'AgxwDisplayAllocationNeedsSnapshot', 'AgxwStandardSnapshotCopyLocked', 'AgxwStandardSnapshotAcquireLocked',
             'AgxwDereferenceDisplayPhysicalPagesLocked']
    write = t[t.index('struct _AGXW_PRIMARY_WRITE_SET {'):t.index('/* DeviceLock held. CPU source identity',
                                                                   t.index('struct _AGXW_PRIMARY_WRITE_SET {'))]
    code = ('#include "np-standard-shim.h"\n#include "agxw_cdd_copy.h"\n' + block + pool +
            function(g17, 'AgxwG17RenderCpuAccessReadyLocked') +
            '\ntypedef struct _AGXW_PRIMARY_WRITE_SET AGXW_PRIMARY_WRITE_SET;\n' + write +
            '\n#define AGXW_DISPLAY_REFERENCE_STANDARD_SNAPSHOT 3\n' + '\n'.join(function(t, n) for n in funcs))
    (where / 'actual.h').write_text(code)
    (where / 'gate.inc').write_text(fn((K / 'AppleAgxWddmUnified.c').read_text(), 'AgxwUnifiedNoProducerRefuse'))
    boot = (C / 'agxw_agx3_boot.h').read_text()
    ddi = re.search(r'AGXW_G17_DDI_SUBMIT = (\d+)', boot).group(1)
    reason = re.search(r'AGXW_G17_REASON_NO_PRODUCER = (\d+)', boot).group(1)
    shim = (P / 'standard-shim.h').read_text()
    old = 'typedef struct _ADAPTER {'
    assert shim.count(old) == 1
    (where / 'np-standard-shim.h').write_text(shim.replace(
        old, old + 'BOOLEAN J813UnifiedOwnerModel,J813NoGpuProducer;LONG J813NoProducerRefused[4];'))
    cmd = ['/usr/bin/clang', '-std=c11', '-g', '-O1', '-DNP_DDI_SUBMIT=' + ddi, '-DNP_REASON_NO_PRODUCER=' + reason,
           '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
           '-Wno-unused-parameter', '-Wno-multichar', '-fsanitize=address,undefined', '-I' + str(where),
           '-I' + str(P), '-I' + str(C), '-I' + str(UAT), str(H / 'np-present-e2e.c'),
           str(C / 'agxw_cdd_copy.c'), str(C / 'agxw_profile.c'), str(C / 'agxw_contract.c'),
           str(C / 'agxw_unified_noprod.c'), '-o', str(where / 'present')]
    run(cmd, 'build-present', where)
    return where / 'present', cmd


def lines(r):
    return [l for l in r.stdout.splitlines() if l.startswith(('PASS ', 'FAIL '))]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', type=pathlib.Path, required=True)
    o = ap.parse_args().out.resolve()
    o.mkdir(parents=True, exist_ok=False)
    inputs = [H / n for n in ('run-no-producer.py', 'np-gate-e2e.c', 'np-stub-classify.c', 'np-present-e2e.c')]
    inputs += [K / n for n in ('AppleAgxWddmUnified.c', 'AppleAgxWddmUnifiedRender.c', 'AppleAgxWddmSubmit.c',
                               'AppleAgxWddmMemory.c', 'AppleAgxWddm.h')]
    inputs += [C / n for n in ('agxw_unified_noprod.c', 'agxw_unified_noprod.h', 'agxw_unified_admission.h',
                               'agxw_agx3_boot.h')]
    inputs += [P / 'standard-shim.h', P / 'run.py', R / 'integration/j813-unified-display/FULL-NO-PRODUCER-FAILURES.md',
               pathlib.Path(CC).resolve()]
    before = {str(p): pin(p) for p in inputs}
    texts = {p.name: p.read_text() for p in sorted(list(K.glob('*.c')) + list(K.glob('*.h')))}
    j813, core = texts['AppleAgxWddmUnified.c'], (C / 'agxw_unified_noprod.c').read_text()
    render = texts['AppleAgxWddmUnifiedRender.c']
    commands, results = [], {}

    base = o / 'actual'
    stage(base, j813, core, render)
    gate, cmd = build_gate(base)
    commands.append(cmd)
    r = run([gate], 'gate', base, check=False)
    results['gate'] = {'returncode': r.returncode, 'checks': lines(r)}
    stub, cmd = build_gate(base, stub=True)
    commands.append(cmd)
    r = run([stub], 'gate-stub', base, check=False)
    results['clamp'] = {'returncode': r.returncode, 'checks': lines(r)}
    present, cmd = present_build(o / 'present')
    commands.append(cmd)
    r = run([present], 'present', o / 'present', check=False)
    results['present'] = {'returncode': r.returncode, 'checks': lines(r), 'stderr': r.stderr[-800:]}
    checks, evidence = source_checks(texts)
    results['source'] = checks
    ok = (all(v['returncode'] == 0 for k, v in results.items() if k != 'source') and all(checks.values()))

    # Mutants: (name, file, needle, replacement, what kills it)
    G = ('    status = AgxwUnifiedNoProducerRefuse(Adapter, Cmdbuf, CmdbufSize, Private, PrivateBytes,\n'
         '                                      SubmissionFenceId);\n'
         '    if (!NT_SUCCESS(status))\n        return status;\n')
    after_open = ('        status = AgxwG17rRebindJob(st, vm, VmId, Context);\n'
                  '        if (!NT_SUCCESS(status))\n            return status;\n    }\n')
    mutants = [
        ('kind-unclassified', 'core', 'else if (type == AGXW_UNIFIED_NP_CMD_COMPUTE)\n            kind = AGXW_UNIFIED_NP_COMPUTE;',
         '', 'gate'),
        ('gate-after-job-open', 'render', None, None, 'source'),
        ('header-bound-weakened', 'core', 'cmd_bytes >= AGXW_UNIFIED_NP_HEADER_BYTES', 'cmd_bytes >= 2u', 'gate'),
        ('private-bound-weakened', 'core', 'priv_bytes >= AGXW_UNIFIED_NP_V6_BYTES', 'priv_bytes >= 28u', 'gate'),
        ('clamp-removed', 'j813', 'if (kind >= sizeof(Adapter->J813NoProducerRefused) / sizeof(Adapter->J813NoProducerRefused[0]))',
         'if (0)', 'clamp'),
        ('owner-test-removed', 'j813', 'if (!AgxwIsUnifiedOwner(Adapter))', 'if (1)', 'gate'),
        ('flag-decides', 'j813', 'if (!AgxwIsUnifiedOwner(Adapter))', 'if (!Adapter->J813NoGpuProducer)', 'gate'),
        ('owner-and-flag', 'j813', 'if (!AgxwIsUnifiedOwner(Adapter))',
         'if (!AgxwIsUnifiedOwner(Adapter) || !Adapter->J813NoGpuProducer)', 'gate'),
    ]
    killed = []
    for name, which, needle, repl, kind in mutants:
        m = o / 'mutants' / name
        mj, mc, mr = j813, core, render
        if which == 'render':
            assert render.count(G) == 1 and render.count(after_open) == 1, name
            mr = render.replace(G, '').replace(after_open, after_open + G)
        else:
            text = {'core': core, 'j813': j813}[which]
            assert text.count(needle) == 1, (name, text.count(needle))
            if which == 'core':
                mc = core.replace(needle, repl)
            else:
                mj = j813.replace(needle, repl)
        stage(m, mj, mc, mr)
        if kind == 'source':
            mt = dict(texts)
            mt['AppleAgxWddmUnifiedRender.c'] = mr
            mchecks, _ = source_checks(mt)
            dead = [k for k, v in mchecks.items() if not v]
        else:
            b, _ = build_gate(m, stub=(kind == 'clamp'))
            rr = run([b], kind, m, check=False)
            dead = [l for l in lines(rr) if l.startswith('FAIL ')] or (['exit %d' % rr.returncode] if rr.returncode else [])
        killed.append({'name': name, 'killed': bool(dead), 'killed_by': dead[:4]})
    ok = ok and all(k['killed'] for k in killed)
    assert all(pin(pathlib.Path(p)) == v for p, v in before.items()), 'an input changed during the run'
    counts = {k: len(v['checks']) for k, v in results.items() if k != 'source'}
    result = {
        'result': 'PASS' if ok else 'FAIL', 'hardware_qualified': False, 'results': results,
        'case_checks': counts, 'checks': sum(counts.values()) + len(checks),
        'source_evidence': evidence, 'mutants': killed,
        'mutants_killed': sum(1 for k in killed if k['killed']), 'commands': commands, 'inputs': before,
        'limits': ['OS, registry, PFN/CPU maps modeled; the gate, classifier, CDD present copy and snapshot are '
                   'the actual bodies.',
                   'The call graph is a regex over km/*.c: calls through function pointers, DPCs and work items '
                   'are not edges, so "cannot reach" holds only for direct calls (the G17 service runs from the '
                   'completion poll and is named in the publish check).',
                   'Which status dxgkrnl sees, and that it retires the refused fence, is the DDI contract '
                   '(SubmitCommandVirtual page) plus AgxwSubmitCommandVirtualInner; no dxgkrnl runs here.'],
    }
    result['artifacts'] = {str(p.relative_to(o)): pin(p) for p in sorted(o.rglob('*'))
                           if p.is_file() and p.suffix in ('.log', '.inc', '.h', '.c', '.txt')}
    (o / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    print(json.dumps({'result': result['result'], 'case_checks': counts, 'source_checks': len(checks),
                      'source_failed': [k for k, v in checks.items() if not v],
                      'mutants': len(killed), 'mutants_killed': result['mutants_killed']}))
    return 0 if ok else 1


if __name__ == '__main__':
    raise SystemExit(main())
