#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Stage E section D (cadence, blocker 4): FP20, FP21, FP22 of FULL-NO-PRODUCER-FAILURES.md.

No earlier workflow executes the KMD bodies these items are about (transaction-e2e and full-start-e2e model
AgxwStartDisplayFlip as a stub; quiesce-e2e extracts only AgxwDisplayCapsMatchBackend), so this is its own
workflow. It extracts the ACTUAL bodies from km/AppleAgxWddmDisplay.c (the flip start, GetScanLine, the vsync
timer callback and worker, the D590 completion callback and drain with their helpers) plus
AgxwIsUnifiedOwner and AgxwDisplayAccountWait from km/AppleAgxWddm.h, builds the adapter struct from the
real AGXW_ADAPTER field declarations, and compiles them with the actual core/agxw_unified_cadence.c and the
display core's AppleDisplayModeCore.c (for the refresh and period the core hands the KMD). Modeled: the
dxgkrnl callbacks, the v3 DCP interface, pool, timer and work-queue effects, the admission-trace write.

  python3 cadence-run.py --out DIR     (DIR must not exist)

Also: the wrong-period case built against the flip start of the commit before the check (--old-ref, default
c43c9c4) must FAIL; three mutants must be killed; source checks for what the model does not run. Create-only
artifact folder; result.json pins every input by sha256. Offline; no hardware claim.
"""
import argparse, hashlib, json, pathlib, re, subprocess

R = pathlib.Path(__file__).resolve().parents[2]
H = pathlib.Path(__file__).resolve().parent


def pin(p):
    b = p.read_bytes()
    return {'sha256': hashlib.sha256(b).hexdigest(), 'bytes': len(b)}


def body(t, n):
    m = re.search(r'(?m)^[^\n;]*\b' + n + r'\([^;]*?\)\s*\{', t)
    assert m, n
    return t[m.start():t.index('\n}\n', m.start()) + 3]


def typedef(t, n):
    s = t.index('typedef struct _' + n + ' {')
    e = t.index('} ' + n, s)
    return t[s:t.index(';', e) + 1]


def const(texts, n):
    for t in texts:
        m = re.search(r'(?m)^#define ' + n + r'\b.*$', t)
        if m:
            return m.group(0)
    for t in texts:
        m = re.search(r'(?m)^\s+' + n + r'\s*=\s*([^,\n]+),?', t)
        if m:
            return '#define %s (%s)' % (n, m.group(1).strip())
    raise AssertionError(n)


KMD_FUNCS = ['AgxwDisplayCapsMatchBackend', 'AgxwDisplayDereferenceV3', 'AgxwDisplayFreeSurfaceStorage',
             'AgxwDisplayPublicationEnter', 'AgxwDisplayNotifyVsyncSynchronized', 'AgxwDisplayPublishActiveMpoState',
             'AgxwDisplayReadActiveMpoState', 'AgxwDisplayAccountRetirementPublished', 'AgxwDisplayNotifyMpo3PresentId',
             'AgxwDisplayReserveCompletionSlot', 'AgxwDisplayTakeNextCompletion', 'AgxwDisplayReleaseCompletionSlot',
             'AgxwDisplayRecordCompletionMismatch', 'AgxwDisplayPublishLatchedMpoState', 'AgxwDisplayPresentCompletion',
             'AgxwDisplayDrainOneCompletion', 'AgxwDisplayResyncFallbackScanout', 'AgxwDisplayVsyncCanNotify',
             'AgxwDisplayVsyncWorker', 'AgxwDisplayVsyncTimerCallback', 'AgxwStartDisplayFlip', 'AgxwGetScanLine',
             'AgxwDisplayMapSnapshotSlots']
# Fix (b) (b0a477d): the unified flip start maps the two snapshot slots; absent from the old-ref flip start.
OPTIONAL_FUNCS = {'AgxwDisplayMapSnapshotSlots'}
CONSTS = ['AGXW_FLIP_POISON_RESET', 'AGXW_FLIP_POISON_STOP', 'AGXW_FLIP_POISON_NO_SLOT', 'AGXW_FLIP_POISON_UNCORRELATED',
          'AGXW_FLIP_POISON_INCOMPAT', 'AGXW_FLIP_POISON_NOT_COMPLETED', 'AGXW_FLIP_POISON_OTHER',
          'AGXW_DISPLAY_START_DETAIL_CADENCE', 'AGXW_DISPLAY_FLIP_FLAG_CONTENT_PROMISED',
          'AGXW_DISPLAY_PUBLICATION_CLOSED', 'AGXW_DISPLAY_PUBLICATION_COUNT_MASK', 'AGXW_DISPLAY_NATIVE_PAGE_SIZE',
          'AGXW_DISPLAY_MAX_OUTSTANDING_PRESENTS', 'AGXW_DISPLAY_RESYNC_ENABLED', 'AGXW_DISPLAY_RESYNC_VSYNC_DIVISOR',
          'AGXW_DISPLAY_SCANOUT_SURFACE_COUNT', 'AGXW_DISPLAY_COMPLETION_SLOT_COUNT', 'AGXW_DISPLAY_FLIP_READY',
          'AGXW_DISPLAY_REFERENCE_STANDARD_SNAPSHOT',
          'AGXW_DISPLAY_FLIP_FLAG_FROM_SET_ADDRESS',  # ruling 8 (6cfe62c), read by the completion drain
          'AGXW_DISPLAY_SCANOUT_OFFLINE', 'AGXW_DISPLAY_SCANOUT_UNAVAILABLE', 'AGXW_DISPLAY_SCANOUT_DIRECT_V3',
          'AGXW_DISPLAY_SCANOUT_POISONED', 'AGXW_DISPLAY_MPO_NONE', 'AGXW_DISPLAY_MPO_BASE', 'AGXW_DISPLAY_MPO3',
          'AGXW_ADMISSION_DISPLAY_START', 'AGXW_POOL_TAG']


def generate(o, disp, hdr):
    """cadence-kmd.inc: the adapter struct from the real field declarations, the real constants and typedefs,
    then the actual bodies in source order."""
    texts = [disp, hdr]
    s = hdr.index('typedef struct _AGXW_ADAPTER {')
    st = re.sub(r'/\*.*?\*/', '', hdr[s:hdr.index('} AGXW_ADAPTER, *PAGXW_ADAPTER;', s)], flags=re.S)
    stmts = [x.strip() for x in st.split(';')]
    bodies = {n: body(disp, n) for n in KMD_FUNCS
              if n not in OPTIONAL_FUNCS or ('NTSTATUS ' + n + '(') in disp}
    fields = set()
    for b in bodies.values():
        fields |= set(re.findall(r'[Aa]dapter->(\w+)', b))
    owner = body(hdr, 'AgxwIsUnifiedOwner')
    fields |= set(re.findall(r'Adapter->(\w+)', owner))
    decls = []
    for f in sorted(fields):
        d = [x for x in stmts if re.search(r'\b' + f + r'\b', x)]
        assert len(d) >= 1, f
        decls.append('    ' + ' '.join(d[0].split()) + ';')
    # Ruling 8's marker is absent from the old-ref flip start's Display.c.
    parts = [const(texts, n) for n in CONSTS
             if n != 'AGXW_DISPLAY_FLIP_FLAG_FROM_SET_ADDRESS' or any('#define ' + n in x for x in texts)]
    parts += [typedef(hdr, n) for n in ('AGXW_DISPLAY_MPO_STATE', 'AGXW_DISPLAY_COMPLETION_SLOT',
                                        'AGXW_DISPLAY_SCANOUT_SURFACE', 'AGXW_DISPLAY_PENDING_PRESENT')]
    parts.append('typedef struct _AGXW_ADAPTER {\n' + '\n'.join(decls) + '\n} AGXW_ADAPTER, *PAGXW_ADAPTER;')
    v = disp.index('typedef struct _AGXW_DISPLAY_VSYNC_NOTIFY {')
    parts.append(disp[v:disp.index(';', disp.index('} AGXW_DISPLAY_VSYNC_NOTIFY', v)) + 1])
    g = disp.index('static const GUID AgxwDisplayGpuInterfaceV3Guid')
    parts.append(disp[g:disp.index(';', g) + 1])
    parts.append(owner.replace('static __forceinline', 'static inline'))
    parts.append(body(hdr, 'AgxwDisplayAccountWait').replace('static __forceinline', 'static inline'))
    parts.append('static VOID AgxwDisplayPresentCompletion(PVOID, const struct apple_display_present_completion *);\n'
                 'static VOID AgxwDisplayVsyncTimerCallback(PEX_TIMER, PVOID);\n'
                 'static VOID AgxwDisplayVsyncWorker(PVOID);\n'
                 'static BOOLEAN AgxwDisplayNotifyMpo3PresentId(PAGXW_ADAPTER, ULONG64);')
    for n in sorted(bodies, key=lambda n: disp.index(bodies[n])):
        parts.append(bodies[n])
    (o / 'cadence-kmd.inc').write_text('\n\n'.join(parts) + '\n')
    return sorted(fields)


def build(o, out_name, cc, inc_dir, sources, defines=()):
    cmd = [str(cc), '-std=c17', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-Wno-unused-parameter',
           '-fsanitize=address,undefined', '-g', *defines, '-I' + str(inc_dir),
           '-I' + str(R / 'drivers/AppleAgxWddm/core'), '-I' + str(R / 'common/display'),
           '-I' + str(R / 'drivers/AppleAgxWddm/core'),
           '-o', str(o / out_name), *map(str, sources)]
    p = subprocess.run(cmd, capture_output=True, text=True)
    (o / (out_name + '.build.log')).write_text(p.stdout + p.stderr)
    assert p.returncode == 0, (out_name, p.stderr[-3000:])
    return cmd


def main():
    a = argparse.ArgumentParser()
    a.add_argument('--out', type=pathlib.Path, required=True)
    a.add_argument('--old-ref', default='c43c9c4', help='the commit whose flip start lacks the cadence check')
    args = a.parse_args()
    o = args.out.resolve()
    o.mkdir(parents=True, exist_ok=False)
    (o / 'cases').mkdir()
    c, k, d = R / 'drivers/AppleAgxWddm/core', R / 'drivers/AppleAgxWddm/km', R / 'common/display'
    inputs = [H / 'cadence-e2e.c', H / 'cadence-run.py', H / 'FULL-NO-PRODUCER-FAILURES.md',
              k / 'AppleAgxWddmDisplay.c', k / 'AppleAgxWddm.h', c / 'agxw_unified_cadence.c', c / 'agxw_unified_admission.h',
              c / 'agxw_profile.h', c / 'agxw_startmode.h', c / 'agxw_contract.h', d / 'AppleDisplayGpuInterface.h',
              d / 'AppleDisplayModeCore.c', d / 'AppleDisplayModeCore.h', d / 'AppleDisplay.c',
              d / 'AppleDisplayDirectSessionCore.h']
    before = {str(p): pin(p) for p in inputs}
    disp, hdr = (k / 'AppleAgxWddmDisplay.c').read_text(), (k / 'AppleAgxWddm.h').read_text()
    fields = generate(o, disp, hdr)

    # Facts the model does not run (FP21's two numbers come from one RefreshHz; FP22's cookie writers).
    adisp, session_h = (d / 'AppleDisplay.c').read_text(), (d / 'AppleDisplayDirectSessionCore.h').read_text()
    writers = {}
    for p in sorted(k.glob('*.c')):
        t = p.read_text()
        for m in re.finditer(r'InterlockedExchange64\(\s*&\s*\w+->DisplayFlipDisplayedAddress\s*,', t):
            fns = [x.group(1) for x in re.finditer(r'(?m)^(?:static\s+)?[A-Z][A-Za-z_]*\s+(Agxw\w+)\(', t[:m.start()])]
            writers.setdefault(fns[-1] if fns else '?', 0)
            writers[fns[-1] if fns else '?'] += 1
    flip_worker = body(disp, 'AgxwDisplayFlipWorker')
    iboot_at = flip_worker.find('APPLE_DISPLAY_COMPLETION_IBOOT_SYNC) {')
    cookie_at = flip_worker.find('&adapter->DisplayFlipDisplayedAddress')
    start = body(disp, 'AgxwStartDisplayFlip')
    checks = {
        'the core derives the period and the refresh from one RefreshHz (AppleDisplay.c)':
            'asi_disp_fixed_refresh_period_100ns(\n            RefreshHz, &Device->ActiveVsyncPeriod100ns)' in adisp and
            'Device->ActiveRefreshMilliHz = RefreshHz * 1000u;' in adisp,
        'the J813 timing accepts 60 Hz only (asi_disp_timing_j813_fixed)':
            'if (refresh_hz != ASI_DISP_J414S_FALLBACK_REFRESH_HZ)\n        return ASI_DISP_ERR_RANGE;' in
            body((d / 'AppleDisplayModeCore.c').read_text(), 'asi_disp_timing_j813_fixed'),
        'the cadence check precedes the timer, the v3 query and publication in AgxwStartDisplayFlip':
            start.index('agxw_unified_cadence_matches(') < start.index('ExAllocateTimer(') <
            start.index('AppleDisplayLibraryQueryInterface(') < start.index('OpenPublication:'),
        'the displayed cookie has exactly these writers: init, start (zero), D590 drain, IBOOT_SYNC branch':
            writers == {'AgxwInitializeDisplayFlip': 1, 'AgxwStartDisplayFlip': 1, 'AgxwDisplayDrainOneCompletion': 1,
                        'AgxwDisplayFlipWorker': 1},
        'the flip worker writes the cookie only inside its IBOOT_SYNC branch (refused for J813 by caps admission)':
            0 <= iboot_at < cookie_at,
        'the vsync timer callback and worker never write the cookie':
            'DisplayFlipDisplayedAddress,' not in re.sub(r'InterlockedCompareExchange64\(\s*&adapter->'
                                                         r'DisplayFlipDisplayedAddress, 0, 0\)', '',
                                                         body(disp, 'AgxwDisplayVsyncWorker')) and
            'DisplayFlipDisplayedAddress' not in body(disp, 'AgxwDisplayVsyncTimerCallback'),
        'the vsync resync fallback stays compiled out': re.search(r'(?m)^#define AGXW_DISPLAY_RESYNC_ENABLED 0\b', disp)
            is not None,
        'the 40 ms flip wait is unchanged': re.search(r'#define ASI_DIRECT_FLIP_WAIT_US\s+UINT64_C\(40000\)', session_h)
            is not None,
    }
    (o / 'source-checks.json').write_text(json.dumps({'checks': checks, 'cookie_writers': writers}, indent=1) + '\n')
    assert all(checks.values()), {n: v for n, v in checks.items() if not v}

    cc = pathlib.Path('/opt/homebrew/opt/llvm/bin/clang').resolve()
    before[str(cc)] = pin(cc)
    srcs = [H / 'cadence-e2e.c', c / 'agxw_unified_cadence.c', d / 'AppleDisplayModeCore.c']
    cmd = build(o, 'workflow', cc, o, srcs)
    p = subprocess.run([str(o / 'workflow'), str(o / 'cases'), 'all'], capture_output=True, text=True)
    (o / 'workflow.log').write_text(p.stdout + p.stderr)
    assert p.returncode == 0, p.stderr[-3000:]
    result = json.loads(p.stdout.strip().splitlines()[-1])
    assert result['result'] == 'PASS'

    # The wrong-period case against the flip start of the commit before the check: it must fail there.
    old = o / 'old-code'
    (old / 'cases').mkdir(parents=True)
    old_disp = subprocess.run(['git', 'show', args.old_ref + ':drivers/AppleAgxWddm/km/AppleAgxWddmDisplay.c'],
                              cwd=R, capture_output=True, text=True, check=True).stdout
    (old / 'AppleAgxWddmDisplay.c').write_text(old_disp)
    oldsrc = old_disp.replace('#define AGXW_FLIP_POISON_OTHER          9u',
                              '#define AGXW_FLIP_POISON_OTHER          9u\n#define AGXW_DISPLAY_START_DETAIL_CADENCE 0xCAD00021u')
    generate(old, oldsrc, hdr)
    build(old, 'workflow', cc, old, srcs)
    q = subprocess.run([str(old / 'workflow'), str(old / 'cases'), 'fp21-wrong'], capture_output=True, text=True)
    (old / 'workflow.log').write_text(q.stdout + q.stderr)
    old_fails = q.returncode != 0 and 'FAIL fp21' in q.stderr
    assert old_fails, 'the wrong-period case passed against the old flip start'

    mutants = []
    for name, func, old_text, new_text, scope, witness in [
        ('cadence-check-removed', 'AgxwStartDisplayFlip', 'if (j813 && !agxw_unified_cadence_matches(',
         'if (0 && !agxw_unified_cadence_matches(', 'fp21-wrong', 'FAIL fp21'),
        ('timer-reports-pending-frame', 'AgxwDisplayVsyncWorker',
         'notify.Data.CrtcVsync.PhysicalAddress.QuadPart =\n                InterlockedCompareExchange64(\n'
         '                    &adapter->DisplayFlipDisplayedAddress, 0, 0);',
         'notify.Data.CrtcVsync.PhysicalAddress.QuadPart =\n                adapter->DisplayPendingPresent.PrimaryAddress.QuadPart;',
         'fp22-late', 'FAIL fp22'),
        ('scanline-fabricated', 'AgxwGetScanLine', 'if (AgxwIsUnifiedOwner(adapter))\n        return STATUS_NOT_SUPPORTED;',
         '', 'fp20', 'FAIL fp20')]:
        m = o / ('mutant-' + name)
        (m / 'cases').mkdir(parents=True)
        inc = (o / 'cadence-kmd.inc').read_text()
        fb = body(inc, func)
        assert fb.count(old_text) >= 1, name   # the worker's two CRTC_VSYNC branches read the cookie alike
        (m / 'cadence-kmd.inc').write_text(inc.replace(fb, fb.replace(old_text, new_text)))
        build(m, 'workflow', cc, m, srcs)
        r = subprocess.run([str(m / 'workflow'), str(m / 'cases'), scope], capture_output=True, text=True)
        (m / 'workflow.log').write_text(r.stdout + r.stderr)
        assert r.returncode != 0 and witness in r.stderr, ('mutant survived', name)
        mutants.append({'name': name, 'function': func, 'scope': scope, 'exit': r.returncode, 'witness': witness})

    assert all(pin(pathlib.Path(p)) == v for p, v in before.items()), 'an input changed during the run'
    commit = subprocess.run(['git', 'rev-parse', 'HEAD'], cwd=R, capture_output=True, text=True).stdout.strip()
    dirty = bool(subprocess.run(['git', 'status', '--porcelain', '--', 'drivers', 'integration'], cwd=R,
                                capture_output=True, text=True).stdout.strip())
    result.update(workflow='integration/j813-unified-display/cadence-run.py', source_commit=commit, source_dirty=dirty,
                  old_ref=args.old_ref, old_code_wrong_period_fails=old_fails, mutants=mutants, source_checks=checks,
                  cookie_writers=writers, adapter_fields_modeled=fields, command=cmd, inputs=before,
                  case_files=sorted(x.name for x in (o / 'cases').glob('*.json')), hardware_qualified=False,
                  limits=['dxgkrnl, the v3 DCP interface, pool, timer and work-queue effects are modeled; the flip '
                          'start, GetScanLine, the vsync timer callback and worker, and the D590 completion and drain '
                          'are the actual bodies.',
                          'Timer ticks are run back to back; the nominal interval is not a physical vsync (accepted '
                          'limit). What a real D590 delay looks like on the panel is hardware-only.'])
    (o / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    print(json.dumps({x: result[x] for x in ('result', 'checks', 'cases')} | {'mutants': len(mutants),
                                                                            'old_code_wrong_period_fails': old_fails}))


if __name__ == '__main__':
    main()
