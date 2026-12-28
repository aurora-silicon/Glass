#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Generate the Windows-modelled KMD translation unit (kmd-tu.c) for the
present-recopy workflow: the actual flip worker, per-blt flip trigger, surface
cache, flip start and present completion from km/AppleAgxWddmDisplay.c, with
the real prototypes of everything they call elsewhere (modelled in
model-kmd.c), over sliced driver headers. Usable alone for development:
    python3 build_kmd.py <out-dir>
"""
import os, pathlib, re, subprocess, sys

H = pathlib.Path(__file__).resolve().parent
R = H.parents[1]
D = R / 'drivers/AppleAgxWddm'
K = D / 'km'
sys.path.insert(0, str(H))
import slicer  # noqa: E402

ROOTS = ['AgxwInitializeDisplayFlip', 'AgxwQuiesceDisplayFlip', 'AgxwFinalizeDisplayFlip',
         'AgxwDisplayFlipWorker', 'AgxwDisplayQueueFlipForBlt', 'AgxwDisplayPresentCompletion',
         'AgxwStartDisplayFlip', 'AgxwControlDisplayVsync', 'AgxwSetVidPnSourceAddress']
HEADER_INLINES = {'AgxwDiagnosticsCountersEnabled', 'AgxwDisplayAccountWait', 'AgxwIsUnifiedOwner',
                  'AgxwDiagnosticsLevel', 'AgxwKmdWaitBegin', 'AgxwKmdWaitExpired', 'AgxwKmdWaitStep',
                  'AgxwKmdWaitDone'}
MEMORY_REAL = ['AgxwStandardSnapshotAccount']
CORE_INCLUDES = ['agx_time.h', 'agxw_unified_snapshot_copy.h', 'agxw_unified_snapshot_slot.h', 'agxw_contract.h', 'agxw_diagnostics.h', 'agxw_completion.h', 'agxw_clock.h', 'agxw_cdd_copy.h',
                 'agxw_kmd_wait.h', 'agxw_unified_admission.h', 'agxw_memory.h', 'agxw_startmode.h',
                 'agxw_resources.h', 'agxw_unified_resources.h', 'agxw_lifecycle.h', 'agxw_profile.h']
ORIGIN_INCLUDES = ['agxw_unified_refill_origin.h']
DEF = re.compile(r'(?m)^(?:static\s+|FORCEINLINE\s+|__forceinline\s+|inline\s+)*'
                 r'[A-Za-z_][\w \t\*]*?\b([A-Za-z_]\w*)\(([^;{}]*?)\)\s*\{')


def include_flags():
    """Every driver header directory except km/ (the real AppleAgxWddm.h stays out)."""
    dirs = sorted({str(p.parent) for root in (R / 'drivers', R / 'common')
                   for p in root.rglob('*.h') if p.parent != K})
    return [x for d in dirs for x in ('-I', d)]


def definitions(text):
    out = {}
    for m in DEF.finditer(text):
        if m.group(1) in ('if', 'for', 'while', 'switch'):
            continue
        end = text.find('\n}\n', m.start())
        if end > 0:
            out.setdefault(m.group(1), (m.start(), end + 3))
    return out


def closure(text, defs, roots):
    seen, todo = set(), list(roots)
    while todo:
        f = todo.pop()
        if f in seen or f not in defs:
            continue
        seen.add(f)
        a, b = defs[f]
        body = text[a:b]
        todo.extend(c for c in re.findall(r'\b([A-Za-z_]\w*)\s*\(', body[body.index('{'):]) if c in defs)
        # Functions passed by name (callbacks, work items) are reached too.
        todo.extend(c for c in re.findall(r'\b([A-Za-z_]\w*)\b(?!\s*\()', body) if c in defs)
    return seen


def source(rel, rev=None):
    """A tree file, from the worktree or (rev given) from that commit."""
    if rev is None:
        return (R / rel).read_text()
    return subprocess.run(['git', '-C', str(R), 'show', '%s:%s' % (rev, rel)], capture_output=True,
                          text=True, check=True, env=dict(os.environ, GIT_OPTIONAL_LOCKS='0')).stdout


def local_closure(chunks, ids):
    """File-local define/typedef/struct/var chunks needed by `ids`, transitively, in file order."""
    pool = [c for c in chunks if c[0] in ('define', 'typedef', 'struct', 'var')]
    chosen, todo = set(), set(ids)
    changed = True
    while changed:
        changed = False
        for i, (kind, names, txt) in enumerate(pool):
            if i not in chosen and names & todo:
                chosen.add(i)
                todo |= set(slicer.IDENT.findall(txt))
                changed = True
    return [pool[i][2] for i in sorted(chosen)]


def apply_mutants(disp, mutate):
    for needle, replacement in mutate:
        if callable(needle):  # a rewrite that locates its own target
            disp = needle(disp)
            continue
        assert disp.count(needle) == 1, ('mutant needle', needle[:60], disp.count(needle))
        disp = disp.replace(needle, replacement)
    return disp


def generate(out, rev=None, mutate=()):
    out.mkdir(parents=True, exist_ok=True)
    disp = apply_mutants(source('drivers/AppleAgxWddm/km/AppleAgxWddmDisplay.c', rev), mutate)
    hdr = source('drivers/AppleAgxWddm/km/AppleAgxWddm.h', rev)
    gpu_if = source('common/display/AppleDisplayGpuInterface.h', rev)
    adisp = source('common/display/AppleDisplay.h', rev)
    present_core = source('common/display/AppleDisplayPresentCore.h', rev)
    defs = definitions(disp)
    keep = closure(disp, defs, ROOTS)
    funcs = sorted(keep, key=lambda f: defs[f][0])
    bodies = [disp[defs[f][0]:defs[f][1]] for f in funcs]
    # Real Memory.c bodies on the path (when the revision has them).
    mem = source('drivers/AppleAgxWddm/km/AppleAgxWddmMemory.c', rev)
    mdefs = definitions(mem)
    mkeep = closure(mem, mdefs, [f for f in MEMORY_REAL if f in mdefs])
    mfuncs = sorted(mkeep, key=lambda f: mdefs[f][0])
    mbodies = [mem[mdefs[f][0]:mdefs[f][1]] for f in mfuncs]
    mids = set(slicer.IDENT.findall('\n'.join(mbodies)))
    mem_local = local_closure(slicer.chunks(mem), mids)
    protos = []
    for f, body in zip(funcs + mfuncs, bodies + mbodies):
        sig = body[:body.index('{')].strip()
        sig = re.sub(r'(?m)^_Use_decl_annotations_\s*', '', sig)
        protos.append(sig + ';')
    # File-scope statics the bodies use (tables, small helpers, macros).
    code = '\n'.join(bodies + mbodies + mem_local)
    disp_chunks = [c for c in slicer.chunks(disp[:]) if c[0] in ('define', 'typedef', 'struct', 'var')]
    local = []
    ids = set(slicer.IDENT.findall(code))
    for kind, names, txt in disp_chunks:
        if names & ids:
            local.append(txt)
    # Adapter->Display is the embedded AppleDisplay device: only its used members.
    used_display = set(re.findall(r'\bDisplay\.(\w+)', code))
    display, display_decls = slicer.reduce_struct(adisp, '_APPLE_DISPLAY_DEVICE', 'APPLE_DISPLAY_DEVICE',
                                                  used_display)
    emitted, inlines, adapter = slicer.slice_headers(
        code + '\n'.join(local) + '\n'.join(display_decls) + (H / 'model-kmd.c').read_text() +
        (H / 'present-e2e.c').read_text(), [present_core, gpu_if, adisp, hdr], HEADER_INLINES, hdr,
        skip={'AGXW_ADAPTER', 'APPLE_DISPLAY_DEVICE', 'PAPPLE_DISPLAY_DEVICE', '_APPLE_DISPLAY_DEVICE'})
    emitted.append(display)
    parts = ['#include "shim.h"\n']
    parts += ['#include "%s"\n' % h for h in CORE_INCLUDES]
    # 0.20.3.0 origin counter: its record header, once the tree has it (the display bodies of every revision are
    # built against the worktree's core headers).
    parts += ['#include "%s"\n' % h for h in ORIGIN_INCLUDES if (R / 'drivers/AppleAgxWddm/core' / h).exists()]
    parts += ['typedef struct _AGXW_ADAPTER AGXW_ADAPTER, *PAGXW_ADAPTER;\n']
    parts += emitted + [adapter] + inlines + local + mem_local
    parts += ['\n/* ---- actual bodies, AppleAgxWddmDisplay.c ---- */\n']
    parts += [p + '\n' for p in protos] + ['#include "model-kmd.c"\n'] + bodies + mbodies
    parts += ['\n#include "present-e2e.c"\n']
    (out / 'kmd-tu.c').write_text(''.join(parts))
    return funcs


if __name__ == '__main__':
    o = pathlib.Path(sys.argv[1]).resolve()
    fs = generate(o)
    print(len(fs), 'functions')
    cmd = ['/opt/homebrew/opt/llvm/bin/clang', '-std=c17', '-fsyntax-only', '-ferror-limit=0', '-fshort-wchar',
           '-Wno-everything', '-I', str(H), '-I', str(o)] + include_flags() + [str(o / 'kmd-tu.c')]
    r = subprocess.run(cmd, capture_output=True, text=True)
    errs = [l for l in r.stderr.splitlines() if ' error: ' in l]
    kinds = {}
    for l in errs:
        m = re.search(r"error: (.*)", l)
        k = re.sub(r"'[^']*'", "'X'", m.group(1))
        kinds.setdefault(k, set()).add(re.findall(r"'([^']*)'", m.group(1))[0] if "'" in m.group(1) else '')
    print(len(errs), 'errors')
    for k, v in sorted(kinds.items(), key=lambda kv: -len(kv[1])):
        print(len(v), k, sorted(v)[:40])


def display_cores():
    """The J813 session sources the AppleDisplay host tests build (run-host-tests.sh)."""
    a = R / 'common/display'
    sess = (a / 'tests/run-host-tests.sh').read_text().split('j813_session_sources="', 1)[1].split('"', 1)[0]
    sess = sess.replace('$root', str(a)).split()
    assert sess[-1].endswith('tests/AppleDisplayDirectSessionCoreTests.c')
    return [pathlib.Path(s) for s in sess[:-1]]


def build(out, rev=None, extra_kmd_flags=(), mutate=()):
    """kmd-tu.c (actual display bodies + models + cases) and the DCP model, linked."""
    generate(out, rev, mutate)
    cc = '/opt/homebrew/opt/llvm/bin/clang'
    san = ['-fsanitize=address,undefined', '-fno-sanitize-recover=all']
    kmd = [cc, '-c', '-std=c17', '-g', '-O1', '-fshort-wchar', '-Wall', '-Wno-unused-function',
           '-Wno-unused-variable', '-Wno-unused-but-set-variable', '-Wno-missing-braces', '-Wno-unused-value',
           '-Werror=implicit-function-declaration', '-Werror=incompatible-pointer-types', '-Werror=int-conversion',
           '-Werror=return-type', *san, *extra_kmd_flags, '-I', str(H), '-I', str(out)] + include_flags()
    dcp = [cc, '-c', '-std=c11', '-g', '-Wall', '-Wextra', '-Werror', *san, '-I', str(R / 'common/display'),
           '-I', str(H)]
    jobs = [(kmd, out / 'kmd-tu.c', 'kmd-tu.o'), (dcp, H / 'dcp-model.c', 'dcp-model.o')]
    jobs += [(dcp, s, s.stem + '.o') for s in display_cores()]
    jobs += [(dcp + ['-I', str(R / 'drivers/AppleAgxWddm/core')],
              R / 'drivers/AppleAgxWddm/core/agx_time.c', 'agx_time.o')]
    jobs += [(kmd, D / 'core' / 'agxw_unified_cadence.c', 'agxw_j813_cadence.o')] if \
        (D / 'core' / 'agxw_unified_cadence.c').exists() else []
    objs, cmds = [], []
    for flags, src, obj in jobs:
        cmd = flags + [str(src), '-o', str(out / obj)]
        cmds.append(cmd)
        r = subprocess.run(cmd, capture_output=True, text=True)
        (out / (obj + '.log')).write_text(r.stdout + r.stderr)
        if r.returncode != 0:
            raise RuntimeError('compile %s: %s' % (src.name, r.stderr[-3000:]))
        objs.append(str(out / obj))
    cmd = [cc, *san, '-o', str(out / 'present')] + objs
    cmds.append(cmd)
    r = subprocess.run(cmd, capture_output=True, text=True)
    (out / 'link.log').write_text(r.stdout + r.stderr)
    if r.returncode != 0:
        raise RuntimeError('link: ' + r.stderr[-3000:])
    return out / 'present', cmds
