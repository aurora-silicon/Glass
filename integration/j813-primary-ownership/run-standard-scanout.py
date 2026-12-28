#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Stage E, blocker 1: a CPU-written standard primary through Present, the
snapshot copy, a v3 Map/flip in the DCP model, D590 retire and snapshot reuse.

KMD side: the same actual bodies run-standard.py extracts (pool, CDD present,
snapshot acquire, display-reference release) with standard-shim.h.
DCP side: scanout-model.c includes the AppleDisplay session test harness as it
is (actual session and scanout cores, simulated DCP that checks every scanned
page and byte). Two translation units, linked. Create-only artifact folder;
result.json pins every input. Offline only; no hardware claim.
"""
import argparse, hashlib, json, re, subprocess, sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))
from run import function

H = Path(__file__).resolve().parent
R = H.parents[1]
sys.path.insert(0, str(H.parent))
import j813_boot_replay
D = R / 'drivers/AppleAgxWddm'
A = R / 'common/display'
FUNCS = ['AgxwMemoryFallbackRecordsProvision', 'AgxwMemoryFallbackRecordsDestroy',
         'AgxwMemoryCopySourceIntoShadowLocked', 'AgxwMemoryCopyShadowBytesToSourcePageLocked',
         'AgxwStandardNativeReadyLocked', 'AgxwStandardNativeCopyLocked', 'AgxwPrimaryWriteAllocationValid',
         'AgxwPrimaryWritesQuarantineLocked', 'AgxwPrimaryWritesCancelLocked', 'AgxwPrimaryWritesValidateLocked',
         'AgxwPrimaryWritesPublishedLocked', 'AgxwPrimaryWritesCompleteLocked', 'AgxwCddRectInside',
         'AgxwCddFormatsByteCompatible', 'AgxwStandardShadow', 'AgxwStandardCpuReadyLocked',
         'AgxwStandardCddLocked', 'AgxwDisplayAllocationNeedsSnapshot', 'AgxwStandardSnapshotCopyLocked', 'AgxwStandardSnapshotAcquireLocked',
         'AgxwDereferenceDisplayPhysicalPagesLocked', 'AgxwStandardSnapshotAccount']


def sha(p):
    return hashlib.sha256(Path(p).read_bytes()).hexdigest()


def check_boot_fault_dispatch(fault):
    body = j813_boot_replay.check_dispatch(fault, function, "fault")
    assert "cpu_stop_all(b);" in body, "AGX3 must stop both CPUs"


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--out', type=Path, required=True)
    o = p.parse_args().out.resolve()
    o.mkdir(parents=True, exist_ok=False)
    t = (D / 'km/AppleAgxWddmMemory.c').read_text()
    g17 = (D / 'km/AppleAgxWddmUnifiedRender.c').read_text()
    block = t[t.index('#define AGXW_ALLOCATION_FALLBACK_BLOCK_MAGIC'):t.index('typedef struct _AGXW_OPEN_ALLOCATION')]
    pool = t[t.index('/* A bounded primary-only pool'):t.index('static NTSTATUS AgxwMemoryPrimaryArenaReserve(')]
    write = t[t.index('struct _AGXW_PRIMARY_WRITE_SET {'):
              t.index('/* DeviceLock held. CPU source identity', t.index('struct _AGXW_PRIMARY_WRITE_SET {'))]
    code = ('#include "standard-shim.h"\n#include "agxw_cdd_copy.h"\n' + block + pool +
            function(g17, 'AgxwG17RenderCpuAccessReadyLocked') +
            # Ruling 10 (M4): the actual TDR handler and the poll service's timeout step.
            '\n#include "tdr-model.h"\n' + '\n'.join(function(g17, n) for n in
            ('AgxwG17rTakeTimeoutLocked', 'AgxwG17rServiceLocked', 'AgxwG17RenderTimeout')) +
            '\ntypedef struct _AGXW_PRIMARY_WRITE_SET AGXW_PRIMARY_WRITE_SET;\n' + write +
            '\n#define AGXW_DISPLAY_REFERENCE_STANDARD_SNAPSHOT 3\n' + '\n'.join(function(t, n) for n in FUNCS))
    (o / 'actual.h').write_text(code)
    # The real CDD caller takes the standard path first (as run-standard.py checks).
    cdd = function(t, 'AgxwExecuteCddPresentInternal')
    assert cdd.index('AgxwStandardCddLocked(') < cdd.index('AgxwAdoptNoteCddTouchLocked(')
    sess = (A / 'tests/run-host-tests.sh').read_text().split('j813_session_sources="', 1)[1].split('"', 1)[0]
    sess = [s for s in sess.replace('$root', str(A)).split()]
    harness = sess[-1]
    assert harness.endswith('tests/AppleDisplayDirectSessionCoreTests.c'), harness
    display_cores = sess[:-1]
    files = [D / 'km/AppleAgxWddmMemory.c', D / 'km/AppleAgxWddmUnifiedRender.c', D / 'core/agxw_memory.h',
             D / 'core/agxw_contract.h', D / 'core/agxw_contract.c', D / 'core/agxw_profile.c',
             D / 'core/agxw_cdd_copy.h', D / 'core/agxw_cdd_copy.c', H / 'run.py', H / 'run-standard-scanout.py',
             H / 'standard-shim.h', H / 'tdr-model.h', H / 'standard-scanout-e2e.c', H / 'scanout-model.c', H / 'scanout-model.h',
             Path(harness), A / 'tests/run-host-tests.sh',
             R / 'integration/j813-unified-display/STANDARD-PRIMARY-FAILURES.md',
             R / 'integration/j813-unified-display/FULL-NO-PRODUCER-FAILURES.md',
             R / 'integration/j813-unified-display/SNAPSHOT-FLIP-FAILURES.md',
             R / 'integration/j813-unified-display/decode-snapshot-copy-v1.py',
             D / 'core/agxw_unified_snapshot_copy.h', D / 'core/agxw_agx3_boot.c', j813_boot_replay.SOURCE,
             D / 'km/AppleAgxWddmDisplay.c'] + [Path(s) for s in display_cores]
    pins = {str(f): sha(f) for f in files}
    cc = '/usr/bin/clang'
    san = ['-fsanitize=address,undefined']
    # 0.20.3.0 origin counter: the e2e calls AgxwStandardSnapshotAccount with its origin arguments once M has them.
    origin = ['-DAGXW_ORIGIN_ACCOUNT=1'] if 'FromSetAddress' in function(t, 'AgxwStandardSnapshotAccount') else []
    kmd = [cc, '-c', '-std=c11', '-g', '-O1', *origin, '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
           '-Wno-unused-parameter', '-Wno-multichar', *san, '-I' + str(H), '-I' + str(o), '-I' + str(D / 'core'),
           '-I' + str(R / 'drivers/AppleAgxWddm/core')]
    dcp = [cc, '-c', '-std=c11', '-g', '-Wall', '-Wextra', '-Wpedantic', '-Wconversion', '-Werror', *san,
           '-I' + str(A), '-I' + str(H)]
    objs, cmds = [], []
    jobs = [(kmd, H / 'standard-scanout-e2e.c')] + [(kmd, D / 'core' / n) for n in
            ('agxw_cdd_copy.c', 'agxw_profile.c', 'agxw_contract.c')] + \
           [(dcp, H / 'scanout-model.c')] + [(dcp, Path(s)) for s in display_cores]
    j = dict(result='INCOMPLETE', sources=pins, hardware_qualified=False,
             model=['Windows allocations, PFNs and CPU maps modeled (standard-shim.h)',
                    'actual pool, CDD present, snapshot acquire and release (KMD)',
                    'actual J813 session and scanout cores on the AppleDisplay simulated DCP, which checks every '
                    'scanned page and byte of each external surface',
                    'the flip worker glue between them is modeled; no panel timing or hardware claim'])
    try:
        for i, (base, src) in enumerate(jobs):
            obj = o / f'{i:02d}-{Path(src).stem}.o'
            cmd = base + [str(src), '-o', str(obj)]
            cmds.append(cmd)
            r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            (o / f'build-{i:02d}.log').write_bytes(r.stdout)
            assert r.returncode == 0, f'build {src}'
            objs.append(str(obj))
        link = [cc, *san, *objs, '-o', str(o / 'e2e')]
        cmds.append(link)
        r = subprocess.run(link, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        (o / 'link.log').write_bytes(r.stdout)
        assert r.returncode == 0, 'link'
        r = subprocess.run([o / 'e2e'], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=1800)
        (o / 'trace.log').write_bytes(r.stdout)
        assert r.returncode == 0, 'workflow'
        lines = r.stdout.splitlines()
        j['checks'] = sum(x.startswith(b'PASS ') for x in lines)
        assert lines and lines[-1].startswith(b'WORKFLOW PASS'), 'no final PASS'
        # The copy record through its decoder, and the driver's call sites.
        rec = next(x for x in lines if x.startswith(b'RECORD '))[7:].decode()
        (o / 'snapshot-copy-v1.bin').write_bytes(bytes.fromhex(rec))
        r = subprocess.run(['python3', str(R / 'integration/j813-unified-display/decode-snapshot-copy-v1.py'),
                            str(o / 'snapshot-copy-v1.bin')], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        (o / 'snapshot-copy-v1.json').write_bytes(r.stdout)
        assert r.returncode == 0, 'decode copy record'
        d = json.loads(r.stdout)
        assert (d['copies'], d['held'], d['failures'], d['lock_waits'], d['copy_max_us'], d['copy_mean_us']) == \
            (2, 1, 1, 3, 5000, 4500), d
        disp = (D / 'km/AppleAgxWddmDisplay.c').read_text()
        refill = function(disp, 'AgxwDisplayRefillSnapshotSlot')
        account = function(disp, 'AgxwDisplayAccountSnapshotCopy')
        assert refill.count('AgxwDisplayAccountSnapshotCopy(') == 2, 'held and filled presents both accounted'
        assert refill.index('AgxwStandardSnapshotFillLocked(') < refill.index('ExReleasePushLockExclusive(') < \
            refill.rindex('AgxwDisplayAccountSnapshotCopy('), 'accounted after the lock is released'
        assert 'L"AgxwSnapshotCopyV1"' in account and 'REG_BINARY' in account, 'record value name'
        # Ruling 10: the paths the case shows proceeding all gate on the predicate it runs,
        # and nothing in km/ but the G17 glue reads Lost or TimeoutPending.
        mem, main_c = t, (D / 'km/AppleAgxWddm.c').read_text()
        assert 'AgxwG17RenderCpuAccessReadyLocked(Adapter)' in function(mem, 'AgxwMemoryPagingTransferLocked'), \
            'primary paging transfer gates on the readiness predicate'
        assert 'AgxwG17RenderCpuAccessReadyLocked(Adapter)' in function(main_c, 'AgxwStopUnified'), \
            'the unified stop stage 0 gates on the readiness predicate'
        assert 'AgxwG17RenderCpuAccessReadyLocked(' in function(mem, 'AgxwStandardCpuReadyLocked')
        for f in (D / 'km').glob('*.c'):
            if f.name != 'AppleAgxWddmUnifiedRender.c':
                assert not re.search(r'->(?:Lost|TimeoutPending)\b', f.read_text()), f.name
        fault = (D / 'core/agxw_agx3_boot.c').read_text()
        check_boot_fault_dispatch(fault)
        j['copy_record'] = d
        # Reviewer part 37 item 1: the origin record through its pinned decoder, once M writes it.
        if origin:
            rec = next(x for x in lines if x.startswith(b'RECORD-ORIGIN '))[14:].decode()
            (o / 'refill-origin-v1.bin').write_bytes(bytes.fromhex(rec))
            r = subprocess.run([sys.executable, '-I', str(R / 'integration/j813-unified-display/decode-refill-origin-v1.py'),
                                str(o / 'refill-origin-v1.bin')], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            (o / 'refill-origin-v1.json').write_bytes(r.stdout)
            assert r.returncode == 0, 'decode origin record'
            d2 = json.loads(r.stdout)
            assert d2['whole_map_fallbacks'] == 2 and d2['whole_map_copies'] > 0, d2
            j['origin_record'] = d2
        # Mutants of the actual KMD snapshot code: each must fail the workflow.
        mutants = []
        # snapshot-copy-skipped mutates the copy that runs: since 0.20.3.0 U1b the whole-frame piece copy (the
        # released span copy is then the fallback, never taken on the modelled maps); before U1b, the span copy.
        # U1a then reads the slot page through AgxwStandardSlotCpu: the first form present is mutated.
        # The U1b pieces change maps the frame in pieces of at most 4,089 pages: the copy of each mapped piece
        # (whole.Bytes from the piece's start, one level deeper) is the first form once the code has it.
        tail = ('\n                              at % NTASI_AGX_BO_UAT_PAGE_SIZE,\n'
                '                          whole.Bytes + at, piece);')
        forms = [('RtlCopyMemory((PUCHAR)AgxwStandardSlotCpu(pool, snapshot, at / NTASI_AGX_BO_UAT_PAGE_SIZE) +'
                  '\n                                  at % NTASI_AGX_BO_UAT_PAGE_SIZE,\n'
                  '                              whole.Bytes + (at - from), piece);', '(void)piece;'),
                 ('RtlCopyMemory((PUCHAR)AgxwStandardSlotCpu(pool, snapshot, at / NTASI_AGX_BO_UAT_PAGE_SIZE) +' + tail,
                  '(void)piece;'),
                 ('RtlCopyMemory((PUCHAR)pool->Cpu[snapshot->First + at / NTASI_AGX_BO_UAT_PAGE_SIZE] +' + tail,
                  '(void)piece;'),
                 ('RtlCopyMemory((PUCHAR)pool->Cpu[snapshot->First + index] + offset, span.Bytes + used, n);',
                  '(void)used; (void)index; (void)offset; (void)pool;')]
        text0 = (o / 'actual.h').read_text()
        # Reviewer part 37 item 1: the fallback count not persisted; judged by its witness line (first failure).
        item1 = ('mi1-fallbacks-not-persisted',
                 '            pool->OriginRecord.whole_map_fallbacks = pool->WholeMapFallbacks;\n',
                 '            pool->OriginRecord.whole_map_fallbacks = 0u;\n')
        ITEM1_MUTANTS = [item1] if item1[1] in text0 else []
        ITEM1_WITNESS = ('FAIL part 37 item 1: a forced NULL whole-frame map (present 1, both pieces) shows in the '
                         'persisted record: whole_map_fallbacks == 2')
        copy_skipped = ('snapshot-copy-skipped',) + next((f for f in forms if f[0] in text0), forms[-1])
        for name, old, new in [
                copy_skipped,
                ('tdr-unified-pending',
                 'if (AgxwIsUnifiedOwner(Adapter))\n    {',
                 'if (0)\n    {'),
                ('held-snapshot-reused',
                 'if (pool->Snapshots[slot].References == 0 && pool->Snapshots[slot].Owner == NULL &&',
                 'if (pool->Snapshots[slot].References >= 0 &&')] + ITEM1_MUTANTS:
            m = o / ('mutant-' + name)
            m.mkdir()
            text = (o / 'actual.h').read_text()
            assert text.count(old) == 1, name
            (m / 'actual.h').write_text(text.replace(old, new, 1))
            cmd = [a.replace('-I' + str(o), '-I' + str(m)) for a in jobs[0][0]] + [str(jobs[0][1]), '-o', str(m / 'e2e.o')]
            r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            (m / 'build.log').write_bytes(r.stdout)
            assert r.returncode == 0, 'mutant build ' + name
            r = subprocess.run([cc, *san, str(m / 'e2e.o'), *objs[1:], '-o', str(m / 'e2e')],
                               stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            assert r.returncode == 0, 'mutant link ' + name
            r = subprocess.run([m / 'e2e'], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=1800)
            (m / 'trace.log').write_bytes(r.stdout)
            first = next((x.decode() for x in r.stdout.splitlines() if x.startswith(b'FAIL')), None)
            killed = r.returncode != 0 and (name != item1[0] or first == ITEM1_WITNESS)
            mutants.append({'name': name, 'exit': r.returncode, 'killed': killed, 'first_failure': first})
        j['mutants'] = mutants
        assert all(x['killed'] for x in mutants), 'a mutant survived'
        assert all(sha(f) == h for f, h in pins.items()), 'source drift'
        j['result'] = 'PASS'
    except Exception as e:
        j['result'] = 'FAIL'
        j['error'] = str(e)
    j['commands'] = cmds
    j['artifacts'] = {str(f.relative_to(o)): sha(f) for f in o.rglob('*') if f.is_file() and f.suffix != '.o'}
    (o / 'result.json').write_text(json.dumps(j, indent=2) + '\n')
    print(j['result'], j.get('checks'), j.get('error'))
    return j['result'] != 'PASS'


if __name__ == '__main__':
    sys.exit(main())
