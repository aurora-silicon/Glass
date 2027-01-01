#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""The first command of a session is refused (FAILURE-MODES.md).

The helper-page suite (../agx-wddm-g17-helper-page) with the driver's own
submit and job open in place of its models of them. Its run.py cuts out,
builds, runs and plants; here are only this suite's functions and errors.
core.c then asks the real job core which job may go to another program.
"""
import concurrent.futures as cf
import importlib.util
import json
import re
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('helper_page', HERE.parent / 'agx-wddm-g17-helper-page/run.py')
hp = importlib.util.module_from_spec(spec)
spec.loader.exec_module(hp)

FUNCTIONS = hp.FUNCTIONS + [(hp.RENDER, n) for n in (
    'AgxwG17rParkSharedJobLocked', 'AgxwG17rMarkIdleBrokenLocked', 'AgxwG17rOpenJob', 'AgxwG17RenderSubmitLocked')]
EARLY = '''    if (openFirst) {
        const AGXW_G17R_PARSED_CMD *e0 = &st->ParsedCmds[0];
        status = AgxwG17rOpenJob(st, vm, VmId, Context->ContextId, &e0->Header, e0->Payload, e0->Header.size,
                                 e0->Compute ? NULL : &e0->RenderResourcePlan, SubmissionFenceId);
        if (!NT_SUCCESS(status))
            return status;
        openFirst = FALSE;
        first = TRUE;
    }
'''
OPEN = '                                          : (vm->Job == NULL);\n'
# One planted error per mode: (mode, what the driver says, what it says instead).
PLANTED = [
    ('F1', OPEN, OPEN + EARLY),
    ('F2 early', OPEN, OPEN + EARLY),
    ('F2 target', 'status = AgxwPrimaryWritesValidateLocked(Adapter, primaryWrites, TRUE);\n        if (NT_SUCCESS(status))\n'
                  '            status = AgxwG17rOpenJob(', 'status = AgxwG17rOpenJob('),
    ('F3', 'if (job->published || job->faulted || St->Boot->faulted)', 'if (TRUE)'),
    ('F4', 'AgxwG17rFirstRenderRefusedLocked(St, STATUS_INVALID_PARAMETER);', ''),
    ('F5', '!job->graphics_ready || job->succeeded)', 'FALSE)'),
    ('F6 submit', 'SubmissionFenceId, FALSE);\n                    AgxwG17rFirst', 'SubmissionFenceId, FALSE);\n                    if (FALSE) AgxwG17rFirst'),
    ('F6 moved', 'AgxwPrimaryWritesCancelLocked(Adapter, &primaryWrites);\n                    AgxwG17rFirst',
     'AgxwPrimaryWritesCancelLocked(Adapter, &primaryWrites);\n                    if (FALSE) AgxwG17rFirst'),
    ('F6 drain', 'if (!lost)\n            AgxwG17rFirst', 'if (FALSE)\n            AgxwG17rFirst'),
    ('F7', 'if (InterlockedCompareExchange(&st->Lost, 0, 0) != 0)\n                AgxwPrimaryWritesQuarantineLocked(',
     'if (FALSE)\n                AgxwPrimaryWritesQuarantineLocked('),
    ('F8', 'lastRan->FinalInSubmit = TRUE;', ''),
    ('F9 replay', '            return status;\n        }\n        first = TRUE;', '            return status;\n        }'),
    ('F9 hand-off', '!busyQueue && !openFirst &&', '!busyQueue &&'),
    ('F9 held', '(!busyQueue && st->SharedJob == NULL)', '(st->SharedJob == NULL)'),
    ('F10', 'AgxwPrimaryWritesCancelLocked(Adapter, &primaryWrites);\n            return status;\n        }\n        first = TRUE;',
     'primaryWrites = NULL;\n            return status;\n        }\n        first = TRUE;'),
    ('F11 submit', 'SubmissionFenceId, FALSE);\n                    AgxwG17rFirst', 'SubmissionFenceId, FALSE);\n                    if (first) AgxwG17rFirst'),
    ('F11 drain', 'if (!lost)\n            AgxwG17rFirst', 'if (!lost && replayFirst)\n            AgxwG17rFirst'),
    ('F11 running', 'job == NULL || St->InflightSlot != 0u ||', 'job == NULL ||'),
    ('F11 unsettled', '!job->graphics_ready || job->succeeded)', 'agxw_g17_job_handoff_ready(job))'),
    ('F11 chips', 'AgxwG17rIsV27Recoverable(St->Boot) || !job->graphics_ready', '!job->graphics_ready'),
    ('F11 chips unsettled', 'AgxwG17rIsV27Recoverable(St->Boot) || !job->graphics_ready || job->succeeded)',
     '!job->graphics_ready || job->succeeded || agxw_g17_job_handoff_ready(job))')]

CORE_PLANTED = [  # (mode, each edit as (what the core says, what it says instead))
    ('F5', ('(j->graphics_ready && !j->succeeded) || j->faulted ||',
            '(j->graphics_ready && !j->succeeded) || (!j->graphics_ready && j->compute_generation == 0u) || j->faulted ||')),
    ('F5 stays', ('        return j->compute_generation == 0u;\n    if (!j->compute_installed', '        return 0;\n    if (!j->compute_installed')),
    # Two checks refuse a render job that never ran: either one alone still does.
    ('F6', ('(j->graphics_ready && !j->succeeded) || j->faulted ||', 'j->faulted ||'),
     ('    if (!j->graphics_ready)\n        return previous == 0u &&', '    if (previous == 0u)\n        return'))]


def core(out):
    """core.c on the driver's job core, then once for each planted error."""
    uat = hp.CORE if (hp.CORE / 'agx_uat.c').exists() else hp.ROOT / 'drivers/AppleAgxGpu/cores/agx-uat-core'
    legacy = hp.ROOT / 'drivers/AppleAgxWddm/legacy-cores'
    if not legacy.exists():
        legacy = hp.ROOT / 'drivers/AppleAgxGpu/cores'
    names = out / 'include'  # the first-compute model still asks for the cores by their g17 names
    names.mkdir(parents=True, exist_ok=True)
    for h in hp.CORE.glob('agxw_agx3_*.h'):
        (names / h.name.replace('agx3', 'g17')).write_text(f'#include "{h.name}"\n')
    job = hp.CORE / 'agxw_agx3_job.c'
    common = [hp.CORE / f'agxw_{n}.c' for n in ('boot_common', 'rtkit_common', 'job_common')
              if (hp.CORE / f'agxw_{n}.c').exists()]
    files = [HERE / 'core.c', uat / 'agx_uat.c', *common,
             *(f for g in ('agxw_agx3_*.c', 'agxw_g1*.c') for f in hp.CORE.glob(g)),
             *(hp.CORE / f'agxw_{n}.c' for n in ('kernel_uat', 'profile', 'contract', 'vm'))]
    flags = ['-std=gnu11', '-D_GNU_SOURCE', '-O1', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=undefined',
             '-Wall', '-Wno-unused-function', f'-I{hp.CORE}', f'-I{names}', f'-I{legacy / "agx-cmdstream-core"}',
             *(f'-I{hp.ROOT}/drivers/AppleAgxGpu/cores/{d}' for d in ('agx-uat-core', 'kmd-uapi-core', 'agx-cmdstream-core'))]

    def compile_one(src, obj):
        subprocess.run(['clang', *flags, '-c', str(src), '-o', str(obj)], check=True)
        return obj

    def run(name, objects):
        there = out / name
        there.mkdir(exist_ok=True)
        subprocess.run(['clang', '-fsanitize=address,undefined', *map(str, objects), '-o', str(there / 'core')], check=True)
        r = subprocess.run([str(there / 'core'), str(there)], capture_output=True, text=True, timeout=60,
                           env={'ASAN_OPTIONS': 'detect_leaks=0'})
        return r.returncode, r.stdout + r.stderr

    text = job.read_text()
    with cf.ThreadPoolExecutor(4) as pool:
        objects = dict(zip(files, pool.map(compile_one, files, [out / (f.stem + '.o') for f in files])))
        rc, log = run('driver', objects.values())
        own = [line for line in log.splitlines() if not line.startswith(('VIOLATION', 'PASS'))]
        print('core:', '\n'.join(own))
        if rc != 0:
            return own[-1], {'driver': 'FAIL'}

        def plant(item):
            name, *edits = item
            changed = text
            for old, new in edits:
                if text.count(old) != 1:
                    return name, f'the core says this {text.count(old)} times, not once'
                changed = changed.replace(old, new)
            src = out / (name.replace(' ', '-') + '.c')
            src.write_text(changed)
            prc, plog = run(src.stem, [compile_one(src, src.with_suffix('.o')) if f == job else o for f, o in objects.items()])
            return name, 'caught' if prc and f'FAIL {name.split()[0]} ' in plog else 'NOT CAUGHT by its own case'
        verdicts = dict(pool.map(plant, CORE_PLANTED))
    for name, verdict in verdicts.items():
        print(f'planted in the core {name}: {verdict}')
    return own[-1], verdicts


def main():
    types, code = hp.sources(FUNCTIONS)
    render = (hp.KM / hp.RENDER).read_text()
    types += '\n' + re.search(r'^#define AGXW_G17R_MAX_COMMANDS .*\n', render, re.M).group(0)
    types += hp.block(render, 'typedef struct _AGXW_G17R_PARSED_CMD {', '} AGXW_G17R_PARSED_CMD;')
    rc = hp.suite(HERE, FUNCTIONS, PLANTED, types, code, (*hp.CORES, 'agxw_agx3_translate.c'))
    out = Path(sys.argv[sys.argv.index('--out') + 1]).resolve()
    cases, verdicts = core(out / 'core')
    ok = rc == 0 and all(v == 'caught' for v in verdicts.values())
    if rc == 0:  # the helper-page runner wrote it for the driver's part
        result = json.loads((out / 'result.json').read_text())
        result.update(verdict='PASS' if ok else 'FAIL', core={'cases': cases, 'planted': verdicts})
        (out / 'result.json').write_text(json.dumps(result, indent=1) + '\n')
    print('PASS' if ok else 'FAIL', 'with the core')
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
