#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Stage B group 3: the KMD stop/teardown drains measured in time.
Extracts the actual wait wrappers and drain bodies from the KMD sources,
compiles them with the WDK-free wait core against a modeled interrupt clock
and adapter, runs E/T/F/frozen cases per wait, checks the converted call sites
in the sources (3a, 3e, 3f) and the unchanged 40 ms flip wait, and kills two
mutants. Create-only artifact directory; result.json pins every input.
"""
import argparse, hashlib, json, pathlib, re, subprocess

R = pathlib.Path(__file__).resolve().parents[2]
H = pathlib.Path(__file__).resolve().parent


def pin(p):
    b = p.read_bytes()
    return {'sha256': hashlib.sha256(b).hexdigest(), 'bytes': len(b)}


def fn(t, n):
    m = re.search(r'(?m)^(?:static |FORCEINLINE )?[^\n]*\b' + n + r'\(', t)
    assert m, n
    return t[m.start():t.index('\n}\n', m.start()) + 3]


def mac(t, n):
    m = re.search(r'(?m)^#define ' + n + r'\b.*$', t)
    assert m, n
    return m.group(0)


def main():
    a = argparse.ArgumentParser()
    a.add_argument('--out', type=pathlib.Path, required=True)
    o = a.parse_args().out.resolve()
    o.mkdir(parents=True, exist_ok=False)
    (o / 'cases').mkdir()
    c = R / 'drivers/AppleAgxWddm/core'
    k = R / 'drivers/AppleAgxWddm/km'
    d = R / 'common/display'
    inputs = [H / 'waits-e2e.c', H / 'waits-run.py', c / 'agxw_kmd_wait.h', k / 'AppleAgxWddm.h',
              k / 'AppleAgxWddm.c', k / 'AppleAgxWddmUnifiedGpu.c', k / 'AppleAgxWddmCompletion.c',
              k / 'AppleAgxWddmDisplay.c', k / 'AppleAgxWddmContext.c', d / 'AppleDisplayDirectSessionCore.h']
    before = {str(p): pin(p) for p in inputs}
    hdr, main_c = (k / 'AppleAgxWddm.h').read_text(), (k / 'AppleAgxWddm.c').read_text()
    g17, comp = (k / 'AppleAgxWddmUnifiedGpu.c').read_text(), (k / 'AppleAgxWddmCompletion.c').read_text()
    disp, ctx = (k / 'AppleAgxWddmDisplay.c').read_text(), (k / 'AppleAgxWddmContext.c').read_text()
    parts = [mac(hdr, 'AGXW_SUBMIT_DRAIN_POLL_MS'), mac(comp, 'AGXW_COMPLETION_WORK_QUIESCE_DELAY_100NS'),
             mac(disp, 'AGXW_DISPLAY_FLIP_DRAIN_MS')]
    parts += [fn(hdr, n) for n in ('AgxwKmdWaitBegin', 'AgxwKmdWaitExpired', 'AgxwKmdWaitStep', 'AgxwKmdWaitDone')]
    parts += [fn(main_c, 'AgxwCloseAndDrainSubmissions'), fn(g17, 'AgxwG17SessionPrewarmQuiesce'),
              fn(comp, 'AgxwCompletionWaitHardwarePollWorker'), fn(comp, 'AgxwCompletionWaitSchedulerDpc'),
              fn(disp, 'AgxwDisplayDrainZero')]
    (o / 'waits-kmd.inc').write_text('\n\n'.join(parts) + '\n')

    # Call sites the model does not run: every converted loop uses the wait
    # core with its class; no counted limit is left; the 40 ms flip wait and
    # the display core's counted polls are unchanged (failure 15).
    stop = fn(main_c, 'AgxwStopUnified')
    sources = {
        '3a stop retirement uses the wait core': 'AGXW_KMD_WAIT_STOP_RETIRE' in stop and
            'AgxwKmdWaitStep(Adapter, &wait' in stop and 'AGXW_SUBMIT_DRAIN_POLLS' not in stop,
        '3b submission drain has no counted limit': 'AGXW_SUBMIT_DRAIN_POLLS' not in
            fn(main_c, 'AgxwCloseAndDrainSubmissions'),
        '3c prewarm quiesce has no counted limit': 'AGXW_G17_PREWARM_QUIESCE_MS' not in g17,
        '3d no counted completion limit': 'AGXW_COMPLETION_WORK_QUIESCE_POLL_LIMIT' not in comp,
        '3e five flip drains through AgxwDisplayDrainZero': disp.count('AgxwDisplayDrainZero(Adapter') == 5 and
            'AGXW_DISPLAY_FLIP_DRAIN_ATTEMPTS' not in disp,
        '3f context destroy measured': 'AGXW_KMD_WAIT_CONTEXT_DESTROY' in fn(ctx, 'AgxwDestroyContext') and
            'AGXW_CONTEXT_DESTROY_RETRY_LIMIT' not in ctx,
        '40 ms flip wait unchanged': re.search(r'#define ASI_DIRECT_FLIP_WAIT_US\s+UINT64_C\(40000\)',
                                                (d / 'AppleDisplayDirectSessionCore.h').read_text()) is not None,
    }
    assert all(sources.values()), sources

    cc = pathlib.Path('/opt/homebrew/opt/llvm/bin/clang').resolve()
    before[str(cc)] = pin(cc)
    cmd = [str(cc), '-std=c17', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-fsanitize=address,undefined',
           '-g', '-I' + str(c), '-I' + str(o), '-o', str(o / 'workflow'), str(H / 'waits-e2e.c')]
    for name, argv in [('build', cmd), ('workflow', [str(o / 'workflow'), str(o / 'cases')])]:
        p = subprocess.run(argv, capture_output=True, text=True)
        (o / (name + '.log')).write_text(p.stdout + p.stderr)
        assert p.returncode == 0, (name, p.stderr[-2000:])
    result = json.loads((o / 'workflow.log').read_text().splitlines()[-1])
    assert result['result'] == 'PASS'

    mutants = []
    for name, old, new, witness in [
        ('counted-not-timed', 'int why = agxw_kmd_wait_expired(Wait, KeQueryInterruptTime());',
         'int why = ++Wait->steps > 200u ? 1 : 0;', '(T x1/50)'),
        ('expiry-not-recorded', 'agxw_kmd_wait_expire(AgxwKmdWaitRecord(Adapter), Wait,',
         'agxw_kmd_wait_expire(Adapter != NULL ? NULL : NULL, Wait,', '(F x1/1)')]:
        m = o / name
        m.mkdir()
        (m / 'cases').mkdir()
        text = (o / 'waits-kmd.inc').read_text()
        assert text.count(old) == 1, name
        (m / 'waits-kmd.inc').write_text(text.replace(old, new, 1))
        argv = [v.replace('-I' + str(o), '-I' + str(m)).replace(str(o / 'workflow'), str(m / 'workflow'))
                for v in cmd]
        p = subprocess.run(argv, capture_output=True, text=True)
        (m / 'build.log').write_text(p.stdout + p.stderr)
        assert p.returncode == 0, (name, p.stderr[-1500:])
        p = subprocess.run([str(m / 'workflow'), str(m / 'cases')], capture_output=True, text=True)
        (m / 'workflow.log').write_text(p.stdout + p.stderr)
        assert p.returncode != 0 and witness in p.stderr, name
        mutants.append({'name': name, 'exit': p.returncode, 'witness': witness})

    assert all(pin(pathlib.Path(p)) == v for p, v in before.items()), 'an input changed during the run'
    result.update(mutants=mutants, sources=sources, command=cmd, inputs=before,
                  cases=sum(1 for _ in (o / 'cases' / 'cases.jsonl').open()),
                  hardware_qualified=False,
                  limits=['Interrupt clock, sleep and adapter modeled; actual wait wrappers and drain bodies compiled.',
                          '3a is run by transaction-e2e; 3e call sites and 3f are source checks here.'],
                  artifacts={'cases': str(o / 'cases' / 'cases.jsonl')})
    (o / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    print(json.dumps({k2: result[k2] for k2 in ('result', 'checks', 'cases')} | {'mutants': len(mutants)}))


if __name__ == '__main__':
    main()
