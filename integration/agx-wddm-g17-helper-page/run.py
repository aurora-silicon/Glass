#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""A draw without the shader helper page (FAILURE-MODES.md).

Cuts the driver's own functions out of km/, compiles them unchanged against
model.h and cases.c (clang, ASan/UBSan) and runs one case per failure mode.
Then it plants one error per mode in the driver's code: each must be caught by
that mode's own case, or the case proves nothing. Writes OUT/result.json.
"""
import argparse
import concurrent.futures as cf
import hashlib
import json
import re
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
KM = ROOT / 'drivers/AppleAgxWddm/km'
CORE = ROOT / 'drivers/AppleAgxWddm/core'
INCLUDES = [HERE, CORE, ROOT / 'drivers/AppleAgxGpu/cores/agx-uat-core',
            ROOT / 'drivers/AppleAgxGpu/cores/kmd-uapi-core']
CORES = ('agxw_vm.c', 'agxw_profile.c', 'agxw_contract.c', 'agxw_paging.c', 'agx_uat.c')
RENDER = 'AppleAgxWddmUnifiedRender.c'
FUNCTIONS = [
    (RENDER, 'AgxwG17rSyncFastPollLocked'), (RENDER, 'AgxwG17rWalkLocked'), (RENDER, 'AgxwG17rHelperPageReadyLocked'),
    (RENDER, 'AgxwG17rHelperHoldEndLocked'), (RENDER, 'AgxwG17rDropOutstanding'),
    (RENDER, 'AgxwG17rContainableLocked'), (RENDER, 'AgxwG17rContainLocked'),
    (RENDER, 'AgxwG17rLastInflightOfFence'), (RENDER, 'AgxwG17rWritesOfFenceLocked'),
    (RENDER, 'AgxwG17rContainWritesLocked'),
    (RENDER, 'AgxwG17rAbandonFenceLocked'), (RENDER, 'AgxwG17rNoteRanLocked'), (RENDER, 'AgxwG17rFenceRanLocked'),
    (RENDER, 'AgxwG17rHelperHoldLocked'), (RENDER, 'AgxwG17rRefillPipelineLocked'),
    (RENDER, 'AgxwG17rFirstRenderRefusedLocked'),
    (RENDER, 'AgxwG17rDrainPendingLocked'), (RENDER, 'AgxwG17rWaitIdleLocked'),
    (RENDER, 'AgxwG17RenderProcessInflightLocked'),
    (RENDER, 'AgxwG17RenderProcessHeldLocked'), (RENDER, 'AgxwG17RenderPageTableChangedLocked'),
    (RENDER, 'AgxwG17RenderNoteDroppedLocked'),
    ('AppleAgxWddmPagingTwins.c', 'AgxwUatEntryFrame'), ('AppleAgxWddmPagingTwins.c', 'AgxwTwinLevelLocked'),
    ('AppleAgxWddmPagingTwins.c', 'AgxwTwinIsRootLocked'), ('AppleAgxWddmPagingTwins.c', 'AgxwTableChildAdmitLocked'),
    ('AppleAgxWddmPaging.c', 'AgxwTableEntryKeepsLocked'),
    ('AppleAgxWddmPaging.c', 'AgxwUpdatePageTableTakesNothingLocked'),
    ('AppleAgxWddmPagingTwins.c', 'AgxwPagingWalkedBusyLocked'),
    ('AppleAgxWddmPagingTwins.c', 'AgxwPagingWalkedIdleWaitLocked')]
# What the submit asks before it opens a job or publishes: one statement of
# AgxwG17RenderSubmitLocked, which is too large to compile here.
SUBMIT = ('helperMissing = !AgxwG17rHelperPageReadyLocked(', ';')
# One planted error per mode: (mode, what the driver says, what it says instead).
PLANTED = [
    ('H1 drain', 'if (hold == AGXW_G17R_HELPER_WAIT)\n            break;', ''),
    ('H1 refill', 'if (St->HelperHoldMs != 0u && !AgxwG17rHelperPageReadyLocked(St, ownerVm, pSlot, p->Fence))\n'
                  '            break;', ''),
    ('H1 submit', 'helperMissing = !AgxwG17rHelperPageReadyLocked(st, vm, VmId, SubmissionFenceId) &&',
     'helperMissing = FALSE &&'),
    ('H2', 'other->WindowBaseUsed)\n            return FALSE;\n    }\n    return TRUE;',
     'other->WindowBaseUsed)\n            return FALSE;\n    }\n    return FALSE;'),
    ('H3', 'other->Process == Vm->Process &&\n            other->WindowBaseUsed)', 'FALSE)'),
    ('H4 gives', 'Update != NULL && AgxwG17RenderProcessHeldLocked(Adapter, Process)', 'FALSE'),
    ('H3 no process', 'if (Vm->Process == NULL)', 'if (FALSE)'),
    ('H4 takes', 'entry, current) : valid)', 'entry, current) : FALSE)'),
    ('H4 clears', 'if (valid && (flags & 0x2u) != 0u)', 'if (FALSE)'),
    ('H4 target level', 'AgxwTwinLevelLocked(shadow, &recorded_level) &&\n            recorded_level != Update->PageTableLevel)', 'FALSE)'),
    ('H4 another table', 'AgxwUatEntryFrame(Current) ==\n               AgxwUatEntryFrame((uint64_t)child->'
                         'HardwarePhysicalAddress.QuadPart);', 'TRUE;'),
    ('H4 refused', 'return reason == AGXW_TABLE_ADMIT &&', 'return'),
    ('H4 unknown', 'if (child == NULL)\n        return !valid;', 'if (child == NULL)\n        return TRUE;'),
    ('H4 aperture', 'if (pte.segment != 0u) /* an aperture page: taken as it is or refused */\n        return !valid;',
     'if (pte.segment != 0u)\n        return TRUE;'),
    ('H4 level', 'return reason != AGXW_TABLE_REFUSE_LEVEL;', 'return TRUE;'),
    ('H4 new table', 'hw != NULL ? (uint64_t)hw[index] : 0u', 'hw != NULL ? (uint64_t)hw[index] : (uint64_t)1'),
    ('H4 new table not scanned', 'if (shadow == NULL && (flags & 0x2u) == 0u)', 'if (shadow == NULL)\n        return (flags & 0x2u) != 0u ? TRUE : FALSE;\n    if (FALSE)'),
    ('H5 poll', 'if (St->HelperHoldSlot != 0u && St->PendingCount != 0u)\n        need = 2;', ''),
    ('H5 clock', 'if (St->HelperHoldSlot != p->Slot || St->HelperHoldFence != p->Fence)', 'if (TRUE)'),
    ('H5 not containable', 'st->HelperHoldMs != 0u &&\n                    AgxwG17rContainableLocked(st, st->SharedJob);',
     'st->HelperHoldMs != 0u;'),
    ('H6', 'step < AGXW_G17R_HELPER_HOLD_STEP_100NS\n                                  ? step : '
           'AGXW_G17R_HELPER_HOLD_STEP_100NS', 'step'),
    ('H7 runs', 'return !AgxwG17rIsV27Recoverable(St->Boot) &&', 'return FALSE &&'),
    ('H7 chip', 'return !AgxwG17rIsV27Recoverable(St->Boot) &&', 'return'),
    ('H7 proven', 'agxw_g17_job_retirement_proven(St->SharedJob) &&\n', ''),
    ('H7 target', 'NT_SUCCESS(AgxwPrimaryWritesValidateLocked(St->Adapter, *set, TRUE)))\n                   ?', 'TRUE)\n                   ?'),
    ('H9', 'AgxwG17rHelperHoldEndLocked(St);\n    (VOID)InterlockedExchange(&St->FastPollNeeded, 0);',
     '(VOID)InterlockedExchange(&St->FastPollNeeded, 0);'),
    ('H10', '    Vm->JobBroken = TRUE;\n    if (Vm->ContainedNoted)', '    if (Vm->ContainedNoted)'),
    ('H11 hole', 'if (AgxwG17RenderProcessHeldLocked(Adapter, Process))\n            continue;', ''),
    ('H11 drop', 'if (AgxwG17RenderProcessHeldLocked(Adapter, Process))\n        {', 'if (FALSE)\n        {'),
    ('H12 submit', 'st->PendingQueue != NULL && st->HelperHoldMs', 'st->SharedJob != NULL && st->HelperHoldMs'),
    ('H12 no queue', 'st->PendingQueue != NULL && st->HelperHoldMs', 'st->HelperHoldMs'),
    ('H12 no job', 'if (St->SharedJob == NULL)\n            {', 'if (FALSE)\n            {'),
    ('H12 replay', 'replayFirst = NT_SUCCESS(status) && !pCompute;', ''),
    ('H12 broken', 'status = nextVm->JobBroken || nextVm->Stale ||', 'status = nextVm->Stale ||'),
    ('H12 redirected', 'nextVm->Stale || nextVm->Redirected\n', 'nextVm->Stale\n'),
    ('H12 target', 'St->Adapter, prepPrimary != NULL ? prepPrimary : primaryWrites, TRUE);\n                if (', 'St->Adapter, NULL, TRUE);\n                if ('),
    ('H12 lost twice', 'if (InterlockedCompareExchange(&St->Lost, 0, 0) == 0)\n        {', 'if (TRUE)\n        {'),
    ('H12 dropped', 'if (!vm->Assigned || vm->Process != Process ||\n            (!vm->Inflight && vm->PendingCount == 0u))',
     'if (!vm->Assigned || vm->Process != Process || vm->Job == NULL ||\n            (!vm->Inflight && vm->PendingCount == 0u))'),
    ('H13', 'vm->Job == NULL && St->PendingCount == 0u)', 'vm->Job == NULL)')]


def function(text, name):
    """The definition of name, with its return type, as written."""
    for m in re.finditer(r'^[^\n]*\b' + name + r'\(', text, re.M):
        brace, semi = text.find('{', m.end()), text.find(';', m.end())
        if m.group(0).startswith((' ', '\t', '*', '/')) or brace < 0 or (0 <= semi < brace):
            continue
        return text[m.start():text.index('\n}\n', brace) + 3]
    raise SystemExit(f'{name}: not found')


def block(text, start, end):
    i = text.index(start)
    return text[i:text.index(end, i) + len(end)]


def sources(functions=FUNCTIONS):
    texts = {f: (KM / f).read_text() for f in {f for f, _ in functions}}
    r = texts[RENDER]
    types = '\n'.join([''.join(re.findall(r'^#define AGXW_G17R_HELPER_HOLD_\w+ .*\n', r, re.M)),
                       block(r, 'enum {\n    AGXW_G17R_CONTAIN_HANDOFF', '};') if 'enum {\n    AGXW_G17R_CONTAIN_HANDOFF' in r
                       else re.search(r'^(?:typedef )?enum[^{;]*\{\s*AGXW_G17R_CONTAIN_HANDOFF.*?\}[^;]*;', r, re.M | re.S).group(0),
                       ''.join(re.findall(r'^#define AGXW_TABLE_(?:ADMIT|REFUSE_\w+) .*\n',
                                          (KM / 'AppleAgxWddmPagingInternal.h').read_text(), re.M)),
                       block(r, 'typedef enum _AGXW_G17R_HELPER_HOLD {', '} AGXW_G17R_HELPER_HOLD;'),
                       block(r, 'typedef struct _AGXW_G17R_PENDING_SUBMIT {', '} AGXW_G17R_PENDING_SUBMIT;')])
    bodies = [function(texts[f], n) for f, n in functions]
    bodies.append('static BOOLEAN submit_holds(AGXW_G17R_STATE *st, AGXW_G17R_VM *vm, uint32_t VmId, UINT SubmissionFenceId)\n'
                  '{\n    BOOLEAN helperMissing;\n    ' + block(r, *SUBMIT) + '\n    return helperMissing;\n}\n')
    # Alias kept for H1/H5 callers so the submit statement appears once in gen-functions.c.
    bodies.append('static BOOLEAN model_helper_missing(AGXW_G17R_STATE *st, AGXW_G17R_VM *vm, ULONG VmId,\n'
                  '                                    UINT SubmissionFenceId)\n{\n'
                  '    return submit_holds(st, vm, (uint32_t)VmId, SubmissionFenceId);\n}\n')
    protos = [re.sub(r'\s*\{.*', ';', b, count=1, flags=re.S) for b in bodies]
    return types, '\n'.join(protos) + '\n\n' + '\n'.join(bodies)


def build_and_run(out, types, code, here, cores):
    out.mkdir(parents=True, exist_ok=True)
    (out / 'gen-types.h').write_text(types + '\n')
    (out / 'gen-functions.c').write_text(code)
    cmd = ['clang', '-std=gnu11', '-O1', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=undefined',
           '-Wall', '-Werror', '-Wno-unused-function', '-Wno-unused-variable', '-Wno-unused-but-set-variable',
           '-Wno-pointer-bool-conversion', f'-I{out}', f'-I{here}', *(f'-I{i}' for i in INCLUDES), str(here / 'cases.c'),
           *(str(CORE / c) for c in cores), '-o', str(out / 'cases')]
    b = subprocess.run(cmd, capture_output=True, text=True)
    if b.returncode:
        return None, b.stderr
    r = subprocess.run([str(out / 'cases')], capture_output=True, text=True, timeout=30)
    return r.returncode, r.stdout + r.stderr


def suite(here, functions, planted, types, code, cores=CORES):
    """Run here/cases.c on the driver's code, then once for each planted error."""
    ap = argparse.ArgumentParser(formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--out', type=Path, required=True)
    out = ap.parse_args().out.resolve()
    rc, text = build_and_run(out / 'driver', types, code, here, cores)
    print(text, end='')
    if rc != 0:  # a planted error proves nothing on cases that already fail
        return 1

    def plant(item):
        name, old, new = item
        if code.count(old) != 1:
            return name, f'the driver says this {code.count(old)} times, not once'
        prc, ptext = build_and_run(out / re.sub(r'\W+', '-', name), types, code.replace(old, new), here, cores)
        if prc is None:
            return name, 'does not build:\n' + ptext
        own = f'FAIL {name.split()[0]} ' in ptext
        return name, 'caught' if prc and own else 'NOT CAUGHT by its own case'
    with cf.ThreadPoolExecutor(4) as pool:
        verdicts = dict(pool.map(plant, planted))
    for name, verdict in verdicts.items():
        print(f'planted {name}: {verdict}')
    ok = all(v == 'caught' for v in verdicts.values())
    used = {*(KM / f for f, _ in functions), *(CORE / c for c in cores), HERE / 'model.h', HERE / 'cases.c', HERE / 'run.py',
            *here.glob('*.[ch]'), here / 'run.py'}
    (out / 'result.json').write_text(json.dumps({
        'verdict': 'PASS' if ok else 'FAIL', 'cases': text.strip().splitlines()[-1], 'planted': verdicts,
        'sha256': {str(p.relative_to(ROOT)): hashlib.sha256(p.read_bytes()).hexdigest() for p in sorted(used)}},
        indent=1) + '\n')
    print('PASS' if ok else 'FAIL')
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(suite(HERE, FUNCTIONS, PLANTED, *sources()))
