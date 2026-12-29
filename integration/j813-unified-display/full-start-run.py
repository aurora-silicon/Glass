#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Stage E: the FULL unified start with no GPU producer (FULL-NO-PRODUCER-FAILURES.md).
Actual bodies: AgxwG17BackendStart, AgxwG17ConsumeUnifiedArm, the no-producer
gate AgxwUnifiedNoProducerRefuse, the admission core and the lifecycle; OS,
registry arms, firmware and display effects modeled. Source checks cover the
call sites the model does not run. Mutants must fail. Create-only artifact
folder; result.json pins every input. Offline; no hardware claim.
"""
import argparse, os, hashlib, json, pathlib, re, subprocess

R = pathlib.Path(__file__).resolve().parents[2]
H = pathlib.Path(__file__).resolve().parent


def pin(p):
    b = p.read_bytes()
    return {'sha256': hashlib.sha256(b).hexdigest(), 'bytes': len(b)}


def fn(t, n):
    m = re.search(r'(?m)^(?:static |FORCEINLINE )?[^\n]*\b' + n + r'\(', t)
    assert m, n
    return t[m.start():t.index('\n}\n', m.start()) + 3]


def body(t, n):
    m = re.search(r'(?m)^[^\n;]*\b' + n + r'\([^;]*?\)\s*\{', t)
    assert m, n
    return t[m.start():t.index('\n}\n', m.start()) + 3]


def main():
    a = argparse.ArgumentParser()
    a.add_argument('--out', type=pathlib.Path, required=True)
    o = a.parse_args().out.resolve()
    o.mkdir(parents=True, exist_ok=False)
    (o / 'cases').mkdir()
    c = R / 'drivers/AppleAgxWddm/core'
    k = R / 'drivers/AppleAgxWddm/km'
    d = R / 'common/display'
    inputs = [H / 'full-start-e2e.c', H / 'full-start-run.py', H / 'decode-admission-v2.py', H / 'FULL-NO-PRODUCER-FAILURES.md',
              k / 'AppleAgxWddm.c', k / 'AppleAgxWddm.h', k / 'AppleAgxWddmUnifiedGpu.c', k / 'AppleAgxWddmUnified.c',
              k / 'AppleAgxWddmUnifiedRender.c', k / 'AppleAgxWddmDisplay.c', k / 'AppleAgxWddmSubmit.c',
              c / 'agxw_unified_admission.h', c / 'agxw_unified_noprod.h', c / 'agxw_lifecycle.c', k / '../build-macos.sh',
              c / 'agxw_lifecycle.h', c / 'agxw_agx3_boot.h', d / 'AppleDisplayDirectPlatform.c',
              d / 'AppleDisplayDirectSessionCore.h']
    cores = sorted(p for p in c.glob('agxw_unified_*.c') if p.name != 'agxw_unified_resources.c')
    inputs += cores
    before = {str(p): pin(p) for p in inputs}
    main_c, g17 = (k / 'AppleAgxWddm.c').read_text(), (k / 'AppleAgxWddmUnifiedGpu.c').read_text()
    j813, render = (k / 'AppleAgxWddmUnified.c').read_text(), (k / 'AppleAgxWddmUnifiedRender.c').read_text()
    disp, hdr = (k / 'AppleAgxWddmDisplay.c').read_text(), (k / 'AppleAgxWddm.h').read_text()
    platform, session_h = (d / 'AppleDisplayDirectPlatform.c').read_text(), (d / 'AppleDisplayDirectSessionCore.h').read_text()
    (o / 'full-start-kmd.inc').write_text('\n'.join([fn(g17, 'AgxwG17ConsumeUnifiedArm'),
                                                     fn(main_c, 'AgxwUnifiedStartFailedAfterArm'),
                                                     fn(main_c, 'AgxwG17BackendStart'),
                                                     fn(j813, 'AgxwUnifiedNoProducerRefuse')]) + '\n')

    # The call sites and facts the model does not run (FP4, FP5, FP8, FP15-FP17, FP21).
    submit = body(render, 'AgxwG17RenderSubmitLocked')
    gate_at = submit.index('AgxwUnifiedNoProducerRefuse(')
    later = [n for n in ('AgxwG17rOpenJob(', 'AgxwG17rRebindJob(', 'agxw_g17_job_check_compute(',
                         'AgxwPrimaryWritesAcquireLocked(', 'AgxwG17rPublish(') if n in submit]
    admission_c = (c / 'agxw_unified_admission.c').read_text()
    table = admission_c[admission_c.index('dcp_session_arms[] = {'):admission_c.index('};', admission_c.index('dcp_session_arms[] = {'))]
    accepted_kmd = sorted(int(v, 16) for v in re.findall(r'UINT32_C\((0x[0-9a-fA-F]+)\)', table))
    names = re.findall(r'ASI_J813_GATE_ARM_[A-Z]', platform[platform.index('SessionArms[] = {'):
                                                          platform.index('};', platform.index('SessionArms[] = {'))])
    accepted_dcp = sorted(int(re.search(r'#define ' + n + r' UINT32_C\((0x[0-9a-fA-F]+)\)', session_h).group(1), 16)
                          for n in names)
    job_calls = {}
    for name, text in (('AppleAgxWddmUnifiedRender.c', render), ('AppleAgxWddm.c', main_c)):
        for m in re.finditer(r'agxw_g17_job_(open|submit|run_[a-z]+|submit_compute)\(', text):
            fns = [x.group(1) for x in re.finditer(r'(?m)^(?:static\s+)?[A-Z][A-Z_]*\s+(Agxw\w+)\(', text[:m.start()])]
            job_calls.setdefault(name, set()).add(fns[-1] if fns else '?')
    allowed = {'AgxwG17rOpenJob', 'AgxwG17rRebindJob', 'AgxwG17rPublish', 'AgxwG17RenderSubmitLocked'}
    preflight = body(j813, 'AgxwUnifiedPreflight')
    start_flip = body(disp, 'AgxwStartDisplayFlip')
    backend = fn(main_c, 'AgxwG17BackendStart')
    # Q2: every assignment to J813NoGpuProducer in km/*.c, by file (one expected: the preflight).
    writers = {p.name: len(re.findall(r'J813NoGpuProducer\s*=[^=]', p.read_text())) for p in sorted(k.glob('*.c'))}
    writers = {n: v for n, v in writers.items() if v}
    checks = {
        'the gate runs before any job open, rebind, compute check, write set or publish':
            all(gate_at < submit.index(n) for n in later) and len(later) >= 3,
        'the gate is the first thing AgxwG17RenderSubmitLocked does after its argument checks':
            re.search(r'return STATUS_INVALID_DEVICE_STATE;\s*(?:/\*.*?\*/\s*)*(?:status\s*=\s*)?AgxwUnifiedNoProducerRefuse\(',
                      submit[:gate_at + 40], re.S) is not None and
            submit.index('return STATUS_INVALID_DEVICE_STATE;') < gate_at and
            submit.count('return', 0, gate_at) == submit[:gate_at].count('return STATUS_INVALID_DEVICE_STATE;'),
        'every km job call sits in a function reached only from the submit path':
            all(fnames <= allowed for fnames in job_calls.values()),
        'J813NoGpuProducer has one writer, the preflight, setting it TRUE':
            writers == {'AppleAgxWddmUnified.c': 1} and
            'J813NoGpuProducer = TRUE;' in preflight,
        'the native build compiles the admission core and the gate it links against':
            all(f'core/agxw_unified_{n}.c' in (k / '../build-macos.sh').read_text() for n in ('admission', 'noprod')),
        'the preflight records V1 (unchanged layout) and V2':
            'AgxwUnifiedAdmissionV1' in preflight and 'AgxwUnifiedAdmissionV2' in preflight and
            'ULONG magic, version, bytes, blocked;' in preflight,
        'the preflight still returns STATUS_NOT_SUPPORTED when the admission refuses':
            'STATUS_NOT_SUPPORTED' in preflight,
        'the KMD accepts exactly the display core session arms': accepted_kmd == accepted_dcp and len(accepted_dcp) == 7,
        'the display core still consumes its session and probe arms itself':
            'J813ConsumeArm(PhysicalDeviceObject, L"DcpSessionArm"' in platform and
            'J813ConsumeArm(PhysicalDeviceObject, L"DcpProbeArm"' in platform,
        'J813 flip start refuses a nominal interval that is not the mode refresh':
            'agxw_unified_cadence_matches(' in start_flip,
        'GetScanLine still refuses for J813 (no fabricated raster)': 'STATUS_NOT_SUPPORTED' in body(disp, 'AgxwGetScanLine')
            if re.search(r'\bAgxwGetScanLine\(', disp) else True,
        'no prewarm in the unified start': 'AgxwG17SessionStartPrewarm(adapter);' in backend and
            re.search(r'if \(!Unified\)\s*\n?\s*AgxwG17SessionStartPrewarm\(adapter\);', backend) is not None,
        'the 40 ms flip wait is unchanged': re.search(r'#define ASI_DIRECT_FLIP_WAIT_US\s+UINT64_C\(40000\)', session_h) is not None,
        'the adapter crash snapshot grew by appended fields only, size assertion moved':
            '_Static_assert(sizeof(AGXW_ADAPTER) == 0x5b818u,' in hdr,
    }
    (o / 'source-checks.json').write_text(json.dumps({k2: bool(v) for k2, v in checks.items()}, indent=1) + '\n')
    assert all(checks.values()), {k2: v for k2, v in checks.items() if not v}

    cc = pathlib.Path('/opt/homebrew/opt/llvm/bin/clang').resolve()
    before[str(cc)] = pin(cc)
    cmd = [str(cc), '-std=c17', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
           '-Wno-unused-but-set-global', '-Wno-unused-variable', '-fsanitize=address,undefined',
           '-g', '-I' + str(c), '-I' + str(o), '-I' + str(R / 'drivers/AppleAgxWddm/core'),
           '-I' + str(d), '-o', str(o / 'workflow'), str(H / 'full-start-e2e.c'), str(c / 'agxw_lifecycle.c'),
           *[str(p) for p in cores]]
    for name, argv in [('build', cmd), ('workflow', [str(o / 'workflow'), str(o / 'cases')])]:
        p = subprocess.run(argv, capture_output=True, text=True)
        (o / (name + '.log')).write_text(p.stdout + p.stderr)
        assert p.returncode == 0, (name, p.stderr[-2000:])
    result = json.loads((o / 'workflow.log').read_text().splitlines()[-1])
    assert result['result'] == 'PASS'
    # COUNTER-RATE-FAILURES.md: the default run models the J813's 1 GHz counter; this one 24 MHz.
    (o / 'cases-24mhz').mkdir()
    p = subprocess.run([str(o / 'workflow'), str(o / 'cases-24mhz')], capture_output=True, text=True,
                       env=dict(os.environ, J813_MODEL_TICKS_PER_US='24'))
    (o / 'workflow-24mhz.log').write_text(p.stdout + p.stderr)
    assert p.returncode == 0 and json.loads(p.stdout.splitlines()[-1])['result'] == 'PASS', p.stderr[-1500:]
    result['counter_rates_ticks_per_us'] = [1000, 24]
    # The V2 record through its new decoder (decode-admission-v2.py).
    p = subprocess.run(['python3', str(H / 'decode-admission-v2.py'), str(o / 'cases/admission-v2.bin')],
                       capture_output=True, text=True)
    assert p.returncode == 0, p.stderr
    (o / 'admission-v2.json').write_text(p.stdout)
    v2 = json.loads(p.stdout)
    assert (v2['mode'], v2['blocked_before'], v2['blocked_after'], v2['refusal']) == ('full-no-producer', 7, 0, 'admitted')
    assert v2['unified_arm_seen'] == '0x4a313355' and v2['resource_count'] == 16
    assert v2['gpu_gate_version'] == '0x4e503031 (NP01)', v2['gpu_gate_version']

    mutants = []
    for name, file, old, new, witness in [
        ('gate-off', 'full-start-kmd.inc', 'GATE', 'GATE', 'render submit refused'),
        ('dcp-arms-kept', 'full-start-kmd.inc', 'AgxwUnifiedStartFailedAfterArm(adapter, Unified);',
         '(void)0;', 'leaves none of the three arms set'),
        ('prewarm-on', 'full-start-kmd.inc', 'if (!Unified)\n        AgxwG17SessionStartPrewarm(adapter);',
         'AgxwG17SessionStartPrewarm(adapter);', 'no prewarm')]:
        m = o / name
        m.mkdir()
        (m / 'cases').mkdir()
        (m / 'full-start-kmd.inc').write_bytes((o / 'full-start-kmd.inc').read_bytes())
        text = (m / file).read_text()
        if name == 'gate-off':
            # The gate's deciding condition (fail-safe form, 57de19d): the owner test.
            needle = 'if (!AgxwIsUnifiedOwner(Adapter))\n        return STATUS_SUCCESS;'
            assert text.count(needle) == 1, name
            text = text.replace(needle, 'if (1)\n        return STATUS_SUCCESS;')
        else:
            assert text.count(old) >= 1, name
            text = text.replace(old, new)
        (m / file).write_text(text)
        argv = [v.replace('-I' + str(o), '-I' + str(m)).replace(str(o / 'workflow'), str(m / 'workflow')) for v in cmd]
        p = subprocess.run(argv, capture_output=True, text=True)
        (m / 'build.log').write_text(p.stdout + p.stderr)
        assert p.returncode == 0, (name, p.stderr[-1500:])
        p = subprocess.run([str(m / 'workflow'), str(m / 'cases')], capture_output=True, text=True)
        (m / 'workflow.log').write_text(p.stdout + p.stderr)
        assert p.returncode != 0 and witness in p.stderr, name
        mutants.append({'name': name, 'exit': p.returncode, 'witness': witness})
    # A core mutant: the primary decision admitted outside the mode must be caught.
    m = o / 'core-admit-unarmed'
    m.mkdir()
    (m / 'cases').mkdir()
    core = (c / 'agxw_unified_admission.c').read_text()
    old = 'if (in->unified_arm == 0u)'
    assert core.count(old) == 1
    (m / 'agxw_unified_admission.c').write_text(core.replace(old, 'if (0)'))
    argv = [v.replace(str(o / 'workflow'), str(m / 'workflow')).replace(str(c / 'agxw_unified_admission.c'),
            str(m / 'agxw_unified_admission.c')) for v in cmd]
    assert str(m / 'agxw_unified_admission.c') in argv
    p = subprocess.run(argv, capture_output=True, text=True)
    assert p.returncode == 0, p.stderr[-1500:]
    p = subprocess.run([str(m / 'workflow'), str(m / 'cases')], capture_output=True, text=True)
    (m / 'workflow.log').write_text(p.stdout + p.stderr)
    assert p.returncode != 0 and 'unarmed' in p.stderr
    mutants.append({'name': 'core-admit-unarmed', 'exit': p.returncode, 'witness': 'unarmed'})

    assert all(pin(pathlib.Path(p)) == v for p, v in before.items()), 'an input changed during the run'
    result.update(mutants=mutants, source_checks=checks, no_gpu_producer_writers=writers, command=cmd, inputs=before,
                  cases=len(list((o / 'cases').glob('*.json'))), hardware_qualified=False,
                  limits=['OS, registry, firmware and display effects modeled; the start, arm consumption, gate and '
                          'admission core are the actual bodies.',
                          'That no job reaches the firmware after the start rests on the gate case plus the '
                          'source checks of every km job call site; no firmware model runs here.'])
    (o / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    print(json.dumps({k2: result[k2] for k2 in ('result', 'checks', 'cases')} | {'mutants': len(mutants)}))


if __name__ == '__main__':
    main()
