#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Rebuild vulkan_asahi.dll (Honeykrisp, Mesa) for Windows ARM64 and bind it to its inputs.

Builds, each in a local `git clone --shared` of the on-disk Mesa repository inside --out (R20):
  M0-f98855c  calibration: Mesa f98855c with the AuroraSilicon tree its reference build pinned
              (96fd289, agxw_contract.h from df52231); must reproduce 8ecacae4... (R19).
  M1-ad6e0e20 the boot-140/153 ICD 6a039e7f...: Mesa ad6e0e20 with AuroraSilicon 3261fa4 as a
              stated hypothesis (the original tree was emptied; no AS pins survive). Link-time search
              only in the window the records give, then a linker-made copy (R22).
  M2-fences   the line to ship: Mesa codex/j813-mesa-fences tip with this branch's AuroraSilicon tree
              (0240a506's contract).
gpu/honeykrisp-port/build-windows.sh runs unchanged (mesa-branch mode, pinned generated set). The build
directory sits at the reference's subpath under the Mesa tree (R21), and a compile-only wrapper in a toolchain
overlay adds -fdebug-prefix-map so the debug info, which lld's build id hashes before strip, names the reference's
roots (stable worktree paths for M2). The link time is set with SOURCE_DATE_EPOCH. Writes only under --out. Fetches nothing. Registers, stages or installs nothing.
"""
import argparse
import hashlib
import importlib.util
import json
import shlex
import subprocess
import sys
import time
from pathlib import Path

sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent
_spec = importlib.util.spec_from_file_location('umd_rebuild', HERE / 'rebuild.py')
rb = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(rb)

MESA_REPO = Path('/path/to/aurora-silicon/mesa')
PIN = Path('/path/to/aurora-silicon/hk-build/libagx-pin-694afb7')
PIN_SUMS_SHA = 'd904ab21a32efede0b7ddd65571a86e16f74af16577dc273585845e4362b342f'
AS_DIRS = ['gpu/honeykrisp-port', 'drivers/AppleAgxWddm/legacy-cores', 'drivers/AppleAgxWddm/core']
REF_M0 = (rb.PRESERVE / 'j813-primary-runtime-mesa/j813-g17-windows/build/primary-runtime/component-v1')
REF_M0_ROOT = '/path/to/worktree/AuroraSilicon'
BOOT153_ICD = ('6a039e7fd089f1e9455af1ed92208490c746c430d6b0c879814158d1d881a1de', 54115328)
# 6a039e7f was built after Mesa ad6e0e20 was committed (clean tree asserted by its builder) and before
# AuroraSilicon f5624ec, whose package_adapter.py names its hash, was committed.
M1_WINDOW_FROM = ('mesa', 'ad6e0e20584e6774cdb8dc1c32c2a8ecb451453a')
M1_WINDOW_TO = ('as', 'f5624eca48981f96dc070a53fdc354d472d1bc85')
# The roots each reference build's debug info named (from its native-build.json / builder script).
M0_ROOTS = ('/path/to/worktree/j813-g17-windows', REF_M0_ROOT,
            'build/primary-runtime/windows-native-01')
M1_ROOTS = ('/path/to/worktree/j813-g17-windows',
            '/path/to/worktree/AuroraSilicon', 'build/adapter-identity/windows-native-01')


def mesa_git(*args, cwd=MESA_REPO):
    return subprocess.check_output(['git', '-C', str(cwd), *args], text=True).strip()


def compose_as_tree(dest, commit, overrides):
    trees = rb.export(commit, AS_DIRS, dest)
    for rel, (c, p) in overrides.items():
        (dest / rel).write_bytes(subprocess.check_output(['git', '-C', str(rb.REPO), 'show', f'{c}:{p}']))
    return trees


def reference_pin_check(as_root):
    """R19: every AuroraSilicon file the M0 reference pinned must match the composed tree."""
    pins = {}
    for name in ('tools-before.json', 'compiled-source-inputs.json'):
        for k, v in json.loads((REF_M0 / name).read_text())['files'].items():
            if k.startswith(REF_M0_ROOT + '/'):
                pins[k[len(REF_M0_ROOT) + 1:]] = v['sha256']
    bad = {rel: 'missing' if not (as_root / rel).is_file() else 'different'
           for rel, h in pins.items() if not (as_root / rel).is_file() or rb.sha(as_root / rel) != h}
    return {'pinned_files': len(pins), 'mismatches': bad}


def objects(build_dir):
    """Object hashes without debug sections: the debug info holds absolute build paths (R21)."""
    strip = rb.TC / 'llvm-mingw/bin/llvm-strip'
    tmp = build_dir.parent / 'object-compare.tmp'
    result = {}
    for p in sorted(build_dir.rglob('*')):
        if p.suffix in ('.obj', '.o') and p.is_file():
            subprocess.run([str(strip), '--strip-debug', '-o', str(tmp), str(p)], check=True)
            result[str(p.relative_to(build_dir))] = rb.sha(tmp)
    tmp.unlink(missing_ok=True)
    return result


CC_WRAPPER = '''#!{python}
# Compile-only debug-path map for one Mesa rebuild (R21): lld's CodeView build id hashes the image
# before strip, debug info included, so the absolute source, AuroraSilicon and toolchain roots must read
# as the reference build's. Nothing else is added; non-compile invocations (meson probes, links) pass through.
import subprocess, sys
a = sys.argv[1:]
if "-c" in a:
    a = {maps!r} + a
raise SystemExit(subprocess.call([{real!r}] + a))
'''


def toolchain_overlay(d, maps):
    """A TOOLCHAINS root identical to the real one except the two llvm-mingw C/C++ drivers, which become
    compile-only wrappers that add -fdebug-prefix-map and then run the real driver by its usual path."""
    t2 = d / 'toolchains'
    t2.mkdir()
    for entry in rb.TC.iterdir():
        if entry.name != 'llvm-mingw':
            (t2 / entry.name).symlink_to(entry)
    real_mingw = rb.TC / 'llvm-mingw'
    (t2 / 'llvm-mingw').mkdir()
    for entry in real_mingw.iterdir():
        if entry.name != 'bin':
            (t2 / 'llvm-mingw' / entry.name).symlink_to(entry)
    (t2 / 'llvm-mingw/bin').mkdir()
    flags = [f'-fdebug-prefix-map={src}={dst}' for src, dst in maps + [(str(t2), str(rb.TC))]]
    for tool in (real_mingw / 'bin').iterdir():
        target = t2 / 'llvm-mingw/bin' / tool.name
        if tool.name in ('aarch64-w64-mingw32-clang', 'aarch64-w64-mingw32-clang++'):
            target.write_text(CC_WRAPPER.format(python=sys.executable, maps=flags, real=str(tool)))
            target.chmod(0o755)
        else:
            target.symlink_to(tool)
    return t2, flags


def compare_objects(a, b):
    same = [k for k in a if b.get(k) == a[k]]
    return {'identical': len(same), 'different': sorted(k for k in a if k in b and b[k] != a[k]),
            'only_first': sorted(set(a) - set(b)), 'only_second': sorted(set(b) - set(a))}


def build_mesa(out, label, mesa_commit, as_commit, overrides, stamp, roots):
    """roots: (Mesa source root, AuroraSilicon root, build subpath under the Mesa root) the debug info
    should name, i.e. the reference build's for a calibration and stable worktree paths otherwise."""
    d = out / label
    as_root = d / 'as/AuroraSilicon'
    trees = compose_as_tree(as_root, as_commit, overrides)
    src = d / 'mesa/j813-g17-windows'
    subprocess.run(['git', 'clone', '--quiet', '--shared', '--no-checkout', str(MESA_REPO), str(src)], check=True)
    subprocess.run(['git', '-C', str(src), 'checkout', '--quiet', '--detach', mesa_commit], check=True)
    tools = d / 'tools'
    tools.mkdir()
    (tools / 'rg').write_text('#!/bin/zsh\nexec -a rg ' + shlex.quote(str(rb.RIPGREP)) + ' "$@"\n')
    (tools / 'rg').chmod(0o755)
    orig_src, orig_as, build_subpath = roots
    toolchains, prefix_maps = toolchain_overlay(d, [(str(src), orig_src), (str(as_root), orig_as)])
    build_root = src / build_subpath
    env = rb.base_env(d / 'tmp')
    env.update(MESA_SOURCE=str(src), TOOLCHAINS=str(toolchains), BUILD_ROOT=str(build_root),
               HONEYKRISP_PINNED_GENERATED=str(PIN), HONEYKRISP_PINNED_GENERATED_SHA256=PIN_SUMS_SHA,
               SOURCE_DATE_EPOCH=str(stamp), PATH=f"{tools}:{env['PATH']}")
    argv = ['/bin/zsh', str(as_root / 'gpu/honeykrisp-port/build-windows.sh'), 'arm64', 'd3dkmt']
    as_before = rb.pin_tree(as_root)
    started = time.time()
    with (d / 'build.log').open('w') as log:
        rc = subprocess.run(argv, env=env, cwd=d, stdout=log, stderr=subprocess.STDOUT).returncode
    result = {'label': label, 'mesa_commit': mesa_commit, 'as_commit': as_commit,
              'as_overrides': {k: list(v) for k, v in overrides.items()}, 'as_trees': trees,
              'link_time': stamp, 'argv': argv, 'environment': env, 'returncode': rc,
              'debug_prefix_maps': prefix_maps, 'build_subpath': build_subpath,
              'seconds': round(time.time() - started, 1),
              'build_log': {'path': str(d / 'build.log'), **rb.pin(d / 'build.log')},
              'as_tree_unchanged': rb.pin_tree(as_root) == as_before,
              'mesa_head_after': mesa_git('rev-parse', 'HEAD', cwd=src),
              'mesa_status_after': mesa_git('status', '--porcelain', cwd=src),
              'as_files': {rel: rb.sha(as_root / rel) for rel in (
                  'drivers/AppleAgxWddm/core/agxw_contract.h', 'drivers/AppleAgxWddm/core/agxw_contract.c',
                  'gpu/honeykrisp-port/build-windows.sh', 'gpu/honeykrisp-port/cross-aarch64-windows.txt',
                  'gpu/honeykrisp-port/overlay/ntagx_drm_compat.h')}}
    dlls = sorted(build_root.rglob('bin/vulkan_asahi.dll')) if build_root.exists() else []
    result['outputs'] = {str(p.relative_to(d)): {'path': str(p), **rb.pin(p)} for p in dlls}
    result['dll'] = str(dlls[0]) if len(dlls) == 1 else None
    builds = sorted(build_root.rglob('build.ninja')) if build_root.exists() else []
    result['build_dir'] = str(builds[0].parent) if len(builds) == 1 else None
    return result


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('--out', type=Path, required=True, help='new directory for this run')
    ap.add_argument('--only', choices=('M0', 'M1', 'M2'), action='append',
                    help='run only these builds (default: all three)')
    a = ap.parse_args()
    out = a.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    only = set(a.only or ['M0', 'M1', 'M2'])
    head = rb.git('rev-parse', 'HEAD')
    before = rb.worktree_states()
    repo_before = {'head': mesa_git('rev-parse', 'HEAD'), 'status': mesa_git('status', '--porcelain')}
    record = {'schema': 'j813-mesa-rebuild-v1', 'started': time.strftime('%Y-%m-%d %H:%M:%S %Z'),
              'workflow_commit': head, 'workflow_status': rb.git('status', '--porcelain'),
              'workflow_script': rb.pin(Path(__file__)), 'hardware_accessed': False,
              'network': 'none: local git clone --shared, meson --wrap-mode=nodownload with the on-disk package cache',
              'pinned_generated': {'path': str(PIN), 'sha256sums_sha256': rb.sha(PIN / 'SHA256SUMS')},
              'builds': {}}
    builds = record['builds']

    if 'M0' in only:
        ref_dll = REF_M0 / 'vulkan_asahi.dll'
        stamp = rb.pe_stamps(ref_dll.read_bytes())[0]
        m0 = build_mesa(out, 'M0-f98855c', 'f98855ce6ce4df9f380ff438bddde4b2412800fc', '96fd289',
                        {'drivers/AppleAgxWddm/core/agxw_contract.h':
                         ('df52231', 'drivers/AppleAgxWddm/core/agxw_contract.h')}, stamp, M0_ROOTS)
        m0['reference_pins'] = reference_pin_check(out / 'M0-f98855c/as/AuroraSilicon')
        m0['reference'] = {'path': str(ref_dll), **rb.pin(ref_dll), 'link_time': stamp}
        if m0['dll']:
            ours = Path(m0['dll']).read_bytes()
            theirs = ref_dll.read_bytes()
            m0['identical_to_reference'] = ours == theirs
            m0['identical_at_reference_link_time'] = rb.with_stamp(ours, stamp) == theirs
        builds['M0-f98855c'] = m0

    if 'M1' in only:
        lo = int(mesa_git('show', '-s', '--format=%ct', M1_WINDOW_FROM[1]))
        hi = int(rb.git('show', '-s', '--format=%ct', M1_WINDOW_TO[1]))
        m1 = build_mesa(out, 'M1-ad6e0e20', 'ad6e0e20584e6774cdb8dc1c32c2a8ecb451453a', '3261fa4', {}, lo,
                        M1_ROOTS)
        m1['as_tree_is_hypothesis'] = True
        if m1['dll']:
            dll = Path(m1['dll']).read_bytes()
            ranges = [(lo, hi), (lo - 3600, lo - 1), (hi + 1, hi + 3600)]
            found, tried = rb.search_stamp(dll, BOOT153_ICD[0], ranges)
            m1['search'] = {'target': BOOT153_ICD[0], 'target_size': BOOT153_ICD[1], 'size': len(dll),
                            'ranges': ranges, 'candidates_tried': tried, 'found_link_time': found}
            if found is not None:
                m1b = build_mesa(out, 'M1b-ad6e0e20-linked', 'ad6e0e20584e6774cdb8dc1c32c2a8ecb451453a',
                                 '3261fa4', {}, found, M1_ROOTS)
                m1b['identical_to_boot153'] = bool(m1b['dll']) and rb.sha(m1b['dll']) == BOOT153_ICD[0]
                builds['M1b-ad6e0e20-linked'] = m1b
        builds['M1-ad6e0e20'] = m1

    if 'M2' in only:
        fences = mesa_git('rev-parse', 'codex/j813-mesa-fences')
        m2 = build_mesa(out, 'M2-fences', fences, head, {},
                        int(mesa_git('show', '-s', '--format=%ct', fences)),
                        ('/path/to/aurora-silicon/j813-worktrees/j813-mesa-fences', str(rb.REPO),
                         'build/rebuild/windows-native-01'))
        m2['mesa_branch'] = 'codex/j813-mesa-fences'
        if 'M0-f98855c' in builds and builds['M0-f98855c'].get('build_dir') and m2.get('build_dir'):
            m2['objects_vs_M0'] = compare_objects(objects(Path(m2['build_dir'])),
                                                  objects(Path(builds['M0-f98855c']['build_dir'])))
        builds['M2-fences'] = m2

    record['other_worktrees_unchanged'] = rb.worktree_states() == before
    record['mesa_repository_unchanged'] = {'head': mesa_git('rev-parse', 'HEAD'),
                                           'status': mesa_git('status', '--porcelain')} == repo_before
    checks = {'all_builds_exit_0': all(b['returncode'] == 0 for b in builds.values()),
              'as_trees_unchanged_by_builds': all(b['as_tree_unchanged'] for b in builds.values()),
              'clones_clean_after_build': all(b['mesa_status_after'] == '' for b in builds.values()),
              'other_worktrees_unchanged': record['other_worktrees_unchanged'],
              'mesa_repository_unchanged': record['mesa_repository_unchanged']}
    if 'M0-f98855c' in builds:
        checks['M0_reference_pins_all_match'] = not builds['M0-f98855c']['reference_pins']['mismatches']
        checks['M0_identical_to_8ecacae4'] = builds['M0-f98855c'].get('identical_to_reference', False)
    if 'M1-ad6e0e20' in builds:
        checks['M1_boot153_link_time_found'] = builds['M1-ad6e0e20'].get('search', {}).get('found_link_time') is not None
        checks['M1b_linker_output_is_6a039e7f'] = builds.get('M1b-ad6e0e20-linked', {}).get('identical_to_boot153', False)
    if 'M2-fences' in builds:
        checks['M2_built'] = builds['M2-fences']['returncode'] == 0 and builds['M2-fences']['dll'] is not None
    record['checks'] = checks
    record['result'] = 'PASS' if all(checks.values()) else 'FAIL'
    record['ended'] = time.strftime('%Y-%m-%d %H:%M:%S %Z')
    result_pin = rb.dump(out / 'result.json', record)
    manifest = {'schema': 'j813-mesa-rebuild-manifest-v1', 'result_json': {'path': str(out / 'result.json'), **result_pin},
                'binaries': {f'{k}/vulkan_asahi.dll': {'path': b['dll'], **rb.pin(b['dll']), 'mesa_commit': b['mesa_commit'],
                                                        'as_commit': b['as_commit'], 'link_time': b['link_time'],
                                                        'build_log': b['build_log']['path']}
                             for k, b in builds.items() if b.get('dll')}}
    rb.dump(out / 'manifest.json', manifest)
    print(json.dumps({'result': record['result'], 'checks': checks, 'result_json': str(out / 'result.json')}, indent=1))
    return 0 if record['result'] == 'PASS' else 1


if __name__ == '__main__':
    raise SystemExit(main())
