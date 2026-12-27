#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Which shared surfaces make a program wait for the GPU when it flushes.

Cuts the driver's own functions out of umd/, compiles them unchanged against
model.h and cases.c (ASan/UBSan) and runs the cases. Then it plants one error at
a time in the driver's code: each must fail the case named for it, or the case
proves nothing. Nothing here runs Windows or a GPU.

usage: run.py --out DIR [--tree DIR]   (--tree: the checkout to test, default this one)
"""
import argparse
import concurrent.futures as cf
import json
import os
import re
import subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent
RESOURCE, VIEW = 'umd/compat/tritonResource.c', 'umd/vendor/triton/tritonView.c'

# One planted error each: (the case that must fail, file, what the driver says, what it says instead).
PLANTED = [
    ('open-read', RESOURCE, '    r->IsOpenedSurface = !linear_primary;\n',
     '    r->IsOpenedSurface = !linear_primary;\n    tritonResourceNoteOpenedDrawn(pD, r);\n'),
    ('open-read-bc', RESOURCE, '    r->IsOpenedSurface = !linear_primary;\n',
     '    r->IsOpenedSurface = !linear_primary;\n    tritonResourceNoteShared(pD, r);\n'),
    ('open-swap-chain', RESOURCE, 'r->IsOpenedSurface = !linear_primary;', 'r->IsOpenedSurface = TRUE;'),
    ('open-draw', RESOURCE, '!r->IsOpenedSurface ||\n        r->CountsSharedSurface)', '!r->IsOpenedSurface)'),
    ('open-draw', VIEW, 'TRITON_VIEW_RTV);\n    tritonResourceNoteOpenedDrawn(pD, r);', 'TRITON_VIEW_RTV);'),
    ('open-draw-wddm2', VIEW, 'TRITON_VIEW_RTV);\n        tritonResourceNoteOpenedDrawn(pD, r);', 'TRITON_VIEW_RTV);'),
    ('open-failed-view-wddm2', VIEW, '    if (v->pRTV) {\n        tritonResourceLinkView(', '    {\n        tritonResourceLinkView('),
    ('flip', RESOURCE, '!r->IsShared || r->CreatedAsPrimary || r->IsPresentable)', '!r->IsShared)'),
    ('dwm', VIEW, 'if (g_shared_wait_is_dwm || !tritonSharedFlushWaitOn())',
     'if ((FALSE && g_shared_wait_is_dwm) || !tritonSharedFlushWaitOn())'),
]


def function(text, name, optional=''):
    """The definition of name with its return type, exactly as written."""
    m = re.search(r'^(?:[A-Za-z][^\n;{}()]*\n)?[^\n;{}()]*\b' + name + r'\([^;{]*\)\s*\n\{', text, re.M)
    if m is None:
        if optional:
            return optional
        raise SystemExit(f'{name}: not found')
    return text[m.start():text.index('\n}\n', m.end()) + 3] + '\n'


def between(text, start, end):
    """From start up to, not including, end; start must be unique."""
    assert text.count(start) == 1, start
    i = text.index(start)
    return text[i:text.index(end, i)]


def program(resource, view):
    f, v = (lambda n, o='': function(resource, n, o)), (lambda n: function(view, n))
    now = resource[resource.index('\ntritonCreateResourceNow('):]
    setup = now[now.index('    memset(r, 0, sizeof(*r));'):now.index('    tritonTranslateUsage(')]
    kind = between(resource, '    primary = args->pPrimaryDesc != NULL &&', '\n    memset(&desc')
    # Every path that makes a shared surface ends with these two lines.
    assert resource.count('resource->IsPresentable = presentable;') == 2
    tail = between(resource, '    r->hRTResource = hRTResource;\n    r->Format = format;', '    TR_LOG("OpenResource: aliased')
    return ''.join([
        '#include "model.h"\n',
        f('tritonResourceNeedsExternalMemory'), f('tritonResourceNoteShared'),
        # Before it existed, a view told nobody.
        f('tritonResourceNoteOpenedDrawn', ' '), f('tritonResourceForgetShared'),
        'static void cut_create(PTRITON_DEVICE pD, const D3D11DDIARG_CREATERESOURCE *pArgs,\n'
        '                       D3D10DDI_HRTRESOURCE hRTResource, PTRITON_RESOURCE r)\n{\n', setup,
        '    const D3D11DDIARG_CREATERESOURCE *args = pArgs;\n    BOOL primary, presentable;\n', kind,
        '    r->IsShared = TRUE;\n    r->IsPresentable = presentable;\n    tritonResourceNoteShared(pD, r);\n}\n\n',
        'static void cut_open(PTRITON_DEVICE pD, PTRITON_RESOURCE r, const D3D10DDIARG_OPENRESOURCE *pArgs,\n'
        '                     D3D10DDI_HRTRESOURCE hRTResource, const D3DDDI_OPENALLOCATIONINFO2 *open_info,\n'
        '                     D3D11_TEXTURE2D_DESC desc, BOOL linear_primary, UINT format, UINT width, UINT height)\n{\n',
        '    (void)linear_primary;\n', tail, '}\n\n',
        v('tritonResourceLinkView'), v('tritonCreateRenderTargetView'), v('tritonCreateRenderTargetView_WDDM2_0'),
        between(view, 'static INIT_ONCE g_shared_wait_once', 'static BOOL CALLBACK\ntritonSharedWaitReadProcess'),
        v('tritonSharedWaitReadProcess'), v('tritonSharedWait'), v('tritonFlush'), v('tritonFlush11_1'),
        v('tritonFlush_WDDM2_0'), f('tritonReleaseResource'), '#include "cases.c"\n'])


def run(out, name, text):
    d = out / name
    d.mkdir()
    (d / 'program.c').write_text(text)
    cmd = [os.environ.get('CC', 'clang'), '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
           '-Wno-unused-function', '-g', '-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-I', str(HERE),
           str(d / 'program.c'), '-o', str(d / 'program')]
    b = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
    (d / 'build.log').write_text(b.stdout + b.stderr)
    if b.returncode:
        raise SystemExit(f'{name}: does not build, see {d / "build.log"}')
    r = subprocess.run([str(d / 'program')], capture_output=True, text=True, timeout=60)
    (d / 'run.log').write_text(r.stdout + r.stderr)
    lines = r.stdout.splitlines()
    return {'rc': r.returncode, 'pass': sum(x.startswith('PASS ') for x in lines),
            'fail': [x[5:] for x in lines if x.startswith('FAIL ')], 'finished': bool(lines) and lines[-1].startswith('RESULT ')}


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('--out', type=Path, required=True)
    ap.add_argument('--tree', type=Path, default=HERE.parents[1])
    a = ap.parse_args()
    out = a.out.resolve()
    out.mkdir(parents=True)
    texts = {f: (a.tree / f).read_text(encoding='utf-8-sig') for f in (RESOURCE, VIEW)}
    base = run(out, 'driver', program(texts[RESOURCE], texts[VIEW]))
    ok = base['finished'] and base['rc'] == 0 and not base['fail']
    print(f"driver: {base['pass']} passed, {len(base['fail'])} failed")
    for line in base['fail']:
        print('  FAIL', line)
    planted = []
    if ok:
        jobs = []
        for i, (mode, file, old, new) in enumerate(PLANTED):
            assert texts[file].count(old) == 1, (mode, texts[file].count(old))
            t = dict(texts)
            t[file] = t[file].replace(old, new)
            jobs.append((mode, f'planted-{i}', program(t[RESOURCE], t[VIEW])))
        with cf.ThreadPoolExecutor(4) as pool:
            results = list(pool.map(lambda j: run(out, j[1], j[2]), jobs))
        for (mode, name, _), r in zip(jobs, results):
            caught = r['finished'] and any(x.startswith(mode + ':') for x in r['fail'])
            planted.append({'case': mode, 'caught': caught, 'fail': r['fail']})
            ok = ok and caught
            print(f"{name} {mode}: {'caught' if caught else 'MISSED'}")
    (out / 'result.json').write_text(json.dumps({'result': 'PASS' if ok else 'FAIL', 'driver': base, 'planted': planted},
                                                indent=1) + '\n')
    print('RESULT', 'PASS' if ok else 'FAIL')
    return 0 if ok else 1


if __name__ == '__main__':
    raise SystemExit(main())
