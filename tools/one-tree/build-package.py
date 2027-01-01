#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""build-package.py: the ONE build of the J813 combined driver package (design decisions 1 and 2).

From one clean commit of this tree and the commits pinned in tools/one-tree/PINS.json it builds
  AppleAgxWddm.sys        drivers/AppleAgxWddm/build-macos.sh, under env -i, then signed with the cleared release tool
  AuroraD3D11Triton.dll   umd/build-macos.sh
  dxvk_d3d11/dxgi.dll     gpu/dxvk-port/build-d3d11-windows.sh (must equal the pinned pair)
  vulkan_asahi.dll        gpu/honeykrisp-port/build-windows.sh from the pinned Mesa commit, network denied, in a
                          fresh detached worktree of that commit made in the work folder (WORK/mesa-source);
                          its libagx/libpoly set is generated in that build by mesa_clc, vtn_bindgen2 and
                          asahi_clc built for this Mac from the same commit (tools/one-tree/
                          build-native-tools.py), recorded in OUT/generated and the manifest
  aurora-offscreen-test.exe  tools/one-tree/offscreen-test (step 3; built when its source exists)
  aurora-gears-test.exe      tools/one-tree/gears-test (spinning 3D gears; built when its source exists)
renders the INF from drivers/AppleAgxWddm/AppleAgxWddm.inx, stamps ONE version (read from
core/agxw_agreement.h) into the INF and checks it in every binary, and writes OUT/package/ with
MANIFEST.json and SHA256SUMS. The manifest holds no time or run path: two runs of one commit give the
same file. Everything else of a run (logs, unsigned and unstripped images, records) is under OUT/.

  /opt/homebrew/opt/python@3.11/bin/python3.11 -I -B tools/one-tree/build-package.py --out NEW_FOLDER

Builds happen in the fixed work folder named by PINS.json (emptied at the start): every absolute path a
compiler records is then the same in every run. Fetches nothing (git archive of local objects; Meson with
--wrap-mode=nodownload under sandbox-exec denying remote IP). Installs, stages or copies nothing anywhere
but OUT and the work folder; the one write elsewhere is git's own registration of WORK/mesa-source in the Mesa
repository (.git/worktrees), removed at the next run's start. Never touches the hardware.
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import time
import types
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = Path(subprocess.check_output(['/usr/bin/git', '-C', str(HERE), 'rev-parse', '--show-toplevel'],
                                    text=True).strip())
PINS = json.loads((HERE / 'PINS.json').read_text())
GIT_ENV = {'GIT_NO_LAZY_FETCH': '1', 'PATH': '/usr/bin:/bin', 'HOME': os.path.expanduser('~')}
EXPORT_PATHS = ['drivers/AppleAgxWddm', 'common', 'drivers/AppleRtkit', 'drivers/AppleDart',
                'umd', 'gpu/honeykrisp-port', 'gpu/dxvk-port',
                'tools/one-tree']
NO_NET = '(version 1)(allow default)(deny network-outbound (remote ip))(deny network-inbound (remote ip))'
GIT_HERMETIC_ENV = {'PATH': '/usr/bin:/bin', 'HOME': '/var/empty', 'GIT_CONFIG_NOSYSTEM': '1',
                    'GIT_CONFIG_GLOBAL': '/dev/null', 'GIT_NO_LAZY_FETCH': '1', 'GIT_TERMINAL_PROMPT': '0',
                    'GIT_OPTIONAL_LOCKS': '0'}
GIT_HERMETIC_ARGS = ('-c', 'core.hooksPath=/dev/null', '-c', 'gc.auto=0', '-c', 'maintenance.auto=false')
MESA_CONFIG_REFUSED = (r'^(filter\..*|core\.(hookspath|sparsecheckout|sparsecheckoutcone|fsmonitor|autocrlf|eol|'
                       r'safecrlf|worktree)|extensions\.worktreeconfig)$')
BAN = re.compile(r'wifi|wlan|password|passwd|psk|credential|secret|wpa', re.I)
BAN_EXCEPT = {'drivers/AppleAgxWddm/tests/AgxwPagingTests.c'}   # "wpa" inside "AgxwPaging" (ruled, 0.20.3.0 record)
SWITCHES = ('AgxwFirstDrawLift', 'AgxwFirstDrawUmd', 'AgxwFirstDrawPresent',
            'AgxwFirstDrawTest', 'AgxwFirstDrawAll')
D3D12_UMD_FILES = ('AuroraD3D12.dll', 'AuroraD3D12_arm64.dll', 'AuroraD3D12_ec.dll')


class Stop(Exception):
    pass


def sha(b):
    return hashlib.sha256(b).hexdigest()


def fsha(p):
    return sha(Path(p).read_bytes())


def git(*args, cwd=REPO):
    return subprocess.check_output(['/usr/bin/git', '-C', str(cwd), *args], text=True, env=GIT_ENV).strip()


def pe_timestamp(b):
    off = struct.unpack_from('<I', b, 0x3c)[0]
    if b[off:off + 4] != b'PE\0\0':
        raise Stop('not a PE image')
    return struct.unpack_from('<I', b, off + 8)[0]


def run(label, argv, env, cwd, logs):
    log = logs / f'{label}.log'
    t0 = time.time()
    with log.open('w') as f:
        rc = subprocess.run(argv, env=env, cwd=str(cwd), stdout=f, stderr=subprocess.STDOUT).returncode
    secs = round(time.time() - t0, 1)
    print(f'{label}: rc={rc} {secs}s log={log}', flush=True)
    if rc != 0:
        tail = log.read_text(errors='replace').splitlines()[-30:]
        raise Stop(f'{label} failed (rc {rc}); last lines:\n' + '\n'.join(tail))
    return {'argv': argv, 'cwd': str(cwd), 'seconds': secs, 'log': str(log)}


def check_names(root):
    bad = []
    for dirpath, dirnames, filenames in os.walk(root):
        for n in dirnames + filenames:
            rel = os.path.relpath(os.path.join(dirpath, n), root)
            if BAN.search(n) and rel not in BAN_EXCEPT:
                bad.append(rel)
    if bad:
        raise Stop(f'guarded names in the export: {bad[:10]}')


def version_from_header(commit):
    text = git('show', f'{commit}:drivers/AppleAgxWddm/core/agxw_agreement.h')
    v = re.search(r'#define AGXW_PACKAGE_VERSION_STRING "([0-9.]+)"', text).group(1)
    marker = re.search(r'#define AGXW_PACKAGE_VERSION_MARKER "([^"]+)"', text).group(1)
    parts = [int(re.search(rf'#define AGXW_PACKAGE_VERSION_{k} (\d+)', text).group(1))
             for k in ('MAJOR', 'MINOR', 'BUILD', 'REVISION')]
    if '.'.join(map(str, parts)) != v or v not in marker:
        raise Stop(f'agxw_agreement.h version fields disagree: {parts} {v!r} {marker!r}')
    return v, marker


def marker_check(name, data, marker):
    n = data.count(marker.encode() + b'\0')
    if n != 1:
        raise Stop(f'{name}: the version marker {marker!r} occurs {n} times (want exactly 1)')


def parse_coff_imports(text):
    """`llvm-readobj --coff-imports` text -> sorted list of 'dll!symbol' (dll lower case); ordinal imports as
    'dll!#ordinal'. Refuses a text it cannot read completely (see kernel_import_gate)."""
    found, dll, blocks = [], None, 0
    for line in text.splitlines():
        s = line.strip()
        if s in ('Import {', 'DelayImport {'):
            blocks, dll = blocks + 1, None
        elif s.startswith('Name: '):
            dll = s[6:].strip().lower()
        elif s.startswith('Symbol:'):
            if dll is None:
                raise Stop('import table: a symbol outside a named import block')
            m = re.fullmatch(r'Symbol: (\S+) \(\d+\)', s)
            o = re.fullmatch(r'Symbol:\s+\((\d+)\)', s)
            if m:
                found.append(f'{dll}!{m.group(1)}')
            elif o:
                found.append(f'{dll}!#{o.group(1)}')
            else:
                raise Stop(f'import table: unreadable line {s!r}')
    if not blocks or not found:
        raise Stop('import table: no import read (llvm-readobj output not understood)')
    return sorted(set(found))


def parse_import_list(text):
    """KERNEL-IMPORTS.txt -> set of 'dll!symbol'."""
    out = set()
    for line in text.splitlines():
        s = line.split('  #', 1)[0].strip()
        if not s or s.startswith('#'):
            continue
        if not re.fullmatch(r'[a-z0-9_.]+![A-Za-z_][A-Za-z0-9_@?$]*', s):
            raise Stop(f'KERNEL-IMPORTS.txt: not an import line: {line!r}')
        out.add(s)
    if not out:
        raise Stop('KERNEL-IMPORTS.txt lists no import')
    return out


def kernel_import_gate(readobj_text, list_text):
    """The build refuses a kernel image that imports anything not on tools/one-tree/KERNEL-IMPORTS.txt (coordinator
    ruling 2026-11-21: an unresolvable import fails the whole image at load). Ways this gate could fail, each
    handled: the tool's output changes form (no block or no symbol read, or an unreadable Symbol line: refused,
    never an empty pass); a delay-load import (DelayImport blocks are read too); an import by ordinal (never on the
    list, so refused); DLL name case (lower-cased on both sides); a malformed list line (refused); the list edited
    without review (its sha256 goes into the manifest)."""
    imports = parse_coff_imports(readobj_text)
    allowed = parse_import_list(list_text)
    unlisted = [i for i in imports if i not in allowed]
    if unlisted:
        raise Stop('the kernel image imports names not on tools/one-tree/KERNEL-IMPORTS.txt (each must be shown to '
                   'resolve and be accepted by name first): ' + ', '.join(unlisted))
    return {'count': len(imports), 'list_sha256': sha(list_text.encode()),
            'imports_sha256': sha(('\n'.join(imports) + '\n').encode())}


def tool_pins(tools=None, rg=None):
    """{name: {path, resolved, sha256}} of every PINS.json tools entry and, as 'rg', of the rg shim's target (PINS
    rg: the Claude app's binary, named by the app's version, which acts as ripgrep when started as rg). `tools` and
    `rg` are for the desk tests only."""
    tools = PINS['tools'] if tools is None else tools
    rg = PINS['rg'] if rg is None else rg
    if 'rg' in tools:
        raise Stop("a tools entry is named 'rg', the name of the rg shim's pin")
    out = {}
    for k, p in list(tools.items()) + [('rg', rg)]:
        rp = os.path.realpath(p)
        if not os.path.isfile(rp) or (k == 'rg' and not os.access(rp, os.X_OK)):
            raise Stop(f'the tool {k} ({p}) is missing or not a file' +
                       (" or not executable: the rg shim's target goes when the Claude app updates; pin the new one "
                        '(PINS.json rg and tools_sha256 rg) in a commit' if k == 'rg' else ''))
        out[k] = {'path': p, 'resolved': rp, 'sha256': fsha(rp)}
    return out


def write_rg_shim(toolsdir, target=None):
    shim = Path(toolsdir) / 'rg'
    shim.write_text('#!/bin/zsh -f\nARGV0=rg exec ' + json.dumps(PINS['rg'] if target is None else target) + ' "$@"\n')
    shim.chmod(0o755)
    return shim


def rg_shim_check(shim):
    """The shim must act as ripgrep, since the build scripts' `if ... | rg -q ...; then stop` checks pass silently on
    an rg that fails: on a known line a match must exit 0 and a non-match 1."""
    for pattern, want in (('one-tree rg check', 0), ('not on the line', 1)):
        try:
            rc = subprocess.run([str(shim), '-q', '-F', pattern], input='j813 one-tree rg check\n', text=True,
                                capture_output=True, timeout=60, env={'PATH': '/usr/bin:/bin'}).returncode
        except (OSError, subprocess.TimeoutExpired) as e:
            raise Stop(f'the rg shim {shim} did not run: {e}')
        if rc != want:
            raise Stop(f'the rg shim {shim} does not act as ripgrep: `rg -q -F {pattern!r}` exited {rc}, not {want}')


def check_tool_pins(found, expected):
    """Every tool's file must have the sha256 PINS.json tools_sha256 expects, and every pin must name a tool, so a tool
    changed between two packages (a `brew upgrade`, 2026-11-19) stops the build before anything is built: a tool
    change is a commit of its new sha256. Ways it could fail: FAILURE-MODES.md (build-fixes)."""
    bad = []
    for k in sorted(set(found) | set(expected)):
        e = expected.get(k)
        if k not in found:
            bad.append(f'{k}: pinned in tools_sha256 but not a tool')
        elif not isinstance(e, str) or not re.fullmatch(r'[0-9a-f]{64}', e):
            bad.append(f'{k}: no sha256 pinned in tools_sha256 ({e!r})')
        elif found[k]['sha256'] != e:
            bad.append(f"{k}: {found[k]['resolved']} is {found[k]['sha256']}, pinned {e}")
    if bad:
        raise Stop('tools differ from PINS.json tools_sha256 (a tool change is a commit of its new sha256 there): '
                   + '; '.join(bad))
    return found


def checked_tool_pins():
    return check_tool_pins(tool_pins(), PINS.get('tools_sha256', {}))


def meson_check():
    """The Meson both Mesa builds run, pinned with its interpreter in tools (meson, meson_python,
    meson_python_framework): its entry script's first line must name the pinned meson_python, so the pinned
    interpreter is the one that runs it, and `meson --version` must be PINS.json meson_version."""
    T = PINS['tools']
    script = os.path.realpath(T['meson'])
    first = Path(script).read_bytes().split(b'\n', 1)[0]
    if first != b'#!' + T['meson_python'].encode():
        raise Stop(f'the Meson entry script {script} starts {first[:120]!r}, not #!{T["meson_python"]} (meson_python)')
    r = subprocess.run([T['meson'], '--version'], capture_output=True, text=True, timeout=120,
                       env={'PATH': '/usr/bin:/bin'})
    v = r.stdout.strip()
    if r.returncode or v != PINS['meson_version']:
        raise Stop(f"meson --version is {v!r} (rc {r.returncode}), PINS.json meson_version says {PINS['meson_version']!r}")
    return v


def git_hermetic(cwd, *args):
    """git for the Mesa source: no system or global config (the global one names git-lfs filters), hooks off, no
    automatic gc, no lazy fetch, under sandbox-exec denying remote IP."""
    return subprocess.run(['/usr/bin/sandbox-exec', '-p', NO_NET, '/usr/bin/git', *GIT_HERMETIC_ARGS, '-C', str(cwd),
                           *args], capture_output=True, text=True, env=GIT_HERMETIC_ENV)


def mesa_repo_check(repo, commit):
    """The pinned commit is in the Mesa repository (nothing is fetched), and the repository's own config sets nothing
    that changes what a checkout writes or what status reports (a filter, a hooks path, sparse checkout, fsmonitor,
    line-ending conversion, per-worktree config)."""
    if not re.fullmatch(r'[0-9a-f]{40}', commit or ''):
        raise Stop(f'the Mesa pin {commit!r} is not a full commit id')
    if git_hermetic(repo, 'cat-file', '-e', commit + '^{commit}').returncode:
        raise Stop(f'the Mesa commit {commit} is not in {repo} (nothing is fetched)')
    cfg = git_hermetic(repo, 'config', '--local', '--includes', '--get-regexp', MESA_CONFIG_REFUSED)
    if cfg.returncode not in (0, 1) or cfg.stdout.strip():
        raise Stop(f'the Mesa repository {repo} sets config a clean checkout cannot have: '
                   f'{(cfg.stdout or cfg.stderr).strip()[:300]}')


def mesa_tree_clean(path):
    """`git status --porcelain --untracked-files=all --ignored` prints nothing but .DS_Store entries, and every index
    entry is an ordinary one (`git ls-files -v` tag H: no skip-worktree or assume-unchanged entry hiding a change)."""
    st = git_hermetic(path, 'status', '--porcelain=v1', '-z', '--untracked-files=all', '--ignored')
    lv = git_hermetic(path, 'ls-files', '-v', '-z')
    if st.returncode or lv.returncode:
        raise Stop(f'git status or ls-files failed in the Mesa source {path}: {(st.stderr + lv.stderr).strip()[-300:]}')
    bad = [(e[:2], e[3:]) for e in st.stdout.split('\0') if e and not
           (e[:3] in ('?? ', '!! ') and e[3:].rsplit('/', 1)[-1] == '.DS_Store')]
    bad += [(e[:1] + ' (index)', e[2:]) for e in lv.stdout.split('\0') if e and not e.startswith('H ')]
    if bad:
        groups = {}
        for _, p in bad:
            k = '/'.join(p.split('/')[:2])
            groups[k] = groups.get(k, 0) + 1
        raise Stop(f'the Mesa source {path} is not clean at the pin ({len(bad)} entries; first '
                   f"{['%s %s' % b for b in bad[:6]]}; by folder {groups})")


def release_mesa_worktree(repo, path):
    """Before the work folder is emptied: a previous run's registration of `path` as a worktree of the Mesa
    repository is removed with `git worktree remove --force` (git accepts a folder already gone). No other worktree
    of the repository is touched (no prune)."""
    def registered():
        r = git_hermetic(repo, 'worktree', 'list', '--porcelain')
        if r.returncode:
            raise Stop(f'git worktree list failed in {repo}: {r.stderr.strip()[-300:]}')
        return [os.path.realpath(x[9:]) for x in r.stdout.splitlines() if x.startswith('worktree ')]
    target = os.path.realpath(path)
    if target in registered():
        r = git_hermetic(repo, 'worktree', 'remove', '--force', target)
        if r.returncode or target in registered():
            raise Stop(f'cannot remove the previous run\'s Mesa worktree {target}: {r.stderr.strip()[-300:]}')


def fresh_mesa_worktree(repo, commit, path, work):
    """Finding 3 of the review of be8408d4: the Windows Mesa build reads its source folder itself (build-windows.sh
    builds in MESA_SOURCE for a branch), so untracked and ignored files there (Meson subproject folders, __pycache__)
    were build inputs outside the commit pin. The source is now a fresh detached worktree of the pinned commit made
    in the work folder for each run: `git worktree add --detach` from the pinned repository's local objects under
    git_hermetic, then checked: HEAD the pin, detached, a worktree of that repository, clean (mesa_tree_clean).
    Meson's one subproject here (zlib) comes from the package cache, whose files Meson checks against the pinned
    zlib.wrap's sha256 (--wrap-mode=nodownload). Ways it could fail: FAILURE-MODES.md (build-fixes)."""
    path, work = Path(path), Path(work)
    if path.parent != work:
        raise Stop(f'the Mesa worktree {path} is not directly in the work folder {work}')
    if path.exists():
        raise Stop(f'{path} exists; the Mesa worktree is made fresh for each run')
    mesa_repo_check(repo, commit)
    r = git_hermetic(repo, 'worktree', 'add', '--detach', str(path), commit)
    if r.returncode:
        raise Stop(f'git worktree add --detach {path} {commit} failed: {r.stderr.strip()[-400:]}')
    head = git_hermetic(path, 'rev-parse', 'HEAD').stdout.strip()
    if head != commit:
        raise Stop(f'the Mesa worktree {path} is at {head!r}, not the pin {commit}')
    if git_hermetic(path, 'symbolic-ref', '-q', 'HEAD').returncode == 0:
        raise Stop(f'the Mesa worktree {path} is on a branch, not detached')
    common = [git_hermetic(p, 'rev-parse', '--path-format=absolute', '--git-common-dir').stdout.strip()
              for p in (path, repo)]
    if not all(common) or os.path.realpath(common[0]) != os.path.realpath(common[1]):
        raise Stop(f'the Mesa worktree {path} is not a worktree of {repo} ({common})')
    mesa_tree_clean(path)
    return {'path': str(path), 'commit': head}


def load_release_tool(version):
    """The cleared release tool (uj813p01_r9b.py) from its checked bytes, never edited, with VERSION set and the
    pre-move certificate paths relocated: (t, its pinned package module m, the signer-pin tool u = U8, relocated)."""
    rt = PINS['release_tool']
    src = Path(rt['path']).read_bytes()
    if sha(src) != rt['sha256']:
        raise Stop(f"the release tool is not {rt['sha256'][:16]}...")
    t = types.ModuleType('uj813p01_r9b_one_tree')
    t.__file__ = rt['path']
    exec(compile(src, rt['path'], 'exec', dont_inherit=True), t.__dict__)
    m = t.m
    t.VERSION = version                       # description() and sign_cmd() read this module global
    # The tools name the WDK's test certificates by their pre-move path. Relocate the loaded modules' string
    # globals (t, its pinned package module m, the signer-pin tool U8 and U8's own m); the preflight then checks
    # the same files, by the same pinned hashes, at the new place.
    u = t.load_u8_r8()
    relocated = []
    for mod in (t, m, u, u.m):
        for k, val in list(vars(mod).items()):
            if not isinstance(val, str):
                continue
            for old, new in PINS.get('relocate', {}).items():
                if val.startswith(old + '/'):
                    setattr(mod, k, new + val[len(old):])
                    relocated.append(f'{mod.__name__}.{k}')
    return types.SimpleNamespace(t=t, m=m, u=u, relocated=relocated)


def sign_command_shape(cmd, epoch, t, u):
    """run_signer_r8's command-shape check (the release tool's RT11 and RT91), made here because sign_kernel starts
    the signer itself: the command is the one run_signer_r8 accepts plus exactly one option, '-time <epoch>' right
    before '-in' with epoch the build's SOURCE_DATE_EPOCH. With that pair taken out, run_signer_r8's conditions, in its
    order: the pinned signer path (U8's SIGNER_R8, = m.OSSLSIGNCODE) and `sign`; exactly m.sign_command's options
    (t.SIGN_OPTIONS_R8) in its order and nothing else; the PFX and intermediate the files U8's preflight hashed
    (m's and U8's m's paths both); the empty pass; sha256. Ways it could fail: FAILURE-MODES.md (build-fixes)."""
    m, opts_r8 = t.m, tuple(t.SIGN_OPTIONS_R8)
    want = opts_r8[:opts_r8.index('-in')] + ('-time',) + opts_r8[opts_r8.index('-in'):]
    i = 2 + 2 * want.index('-time')
    if (type(epoch) is not int or epoch <= 0 or type(cmd) is not list or len(cmd) != 2 + 2 * len(want)
            or not all(type(x) is str for x in cmd) or tuple(cmd[2::2]) != want or cmd[i + 1] != str(epoch)):
        shown = ' '.join(map(str, cmd[:2] + cmd[2::2])) if type(cmd) is list else type(cmd).__name__
        raise Stop('RT11 (re-made in build-package.py): not the release tool\'s signer command with exactly one '
                   f"'-time {epoch}' before '-in' ({shown}); the signer was not started")
    base = cmd[:i] + cmd[i + 2:]
    opts = tuple(base[2::2])
    if (base[:2] != [u.SIGNER_R8['path'], 'sign'] or base[0] != m.OSSLSIGNCODE or len(base) != 2 + 2 * len(opts_r8)
            or opts != opts_r8 or base[3] != m.PFX or base[5] != '' or base[7] != m.INTER or base[9] != 'sha256'
            or base[3] != u.m.PFX or base[7] != u.m.INTER):
        raise Stop("RT11 (re-made in build-package.py): not the pinned signer with m.sign_command's options "
                   f"({' '.join(base[:2] + list(opts))}); the signer was not started")


def sign_kernel(unsigned_path, signed_path, epoch, version, record_dir, tool=None):
    """The cleared release tool (uj813p01_r9b.py, loaded from its checked bytes, never edited): its signing preflight
    before and after, its sign_cmd (description with the package version), its leaf/normalized/description checks and
    after_signing_r8. ONE deviation from its run_signer_r8, which refuses any extra option: '-time <epoch>' is added
    so the signature, and so the package, is the same in every run; run_signer_r8's command-shape check (RT11, RT91)
    is therefore re-made here (sign_command_shape) before the first preflight, with that option the one extra allowed.
    `tool` (a load_release_tool result) is for the desk tests only."""
    tool = tool or load_release_tool(version)
    t, m, u, relocated = tool.t, tool.m, tool.u, tool.relocated
    rt = PINS['release_tool']
    data = Path(unsigned_path).read_bytes()
    lay = m.pe_layout(data)
    if lay['machine'] != 0xAA64 or lay['cert_off']:
        raise Stop('the kernel image is not an unsigned ARM64 image')
    desc = t.description('kernel driver')
    cmd = t.sign_cmd(str(unsigned_path), str(signed_path), 'kernel driver')
    i = cmd.index('-in')
    cmd[i:i] = ['-time', str(epoch)]
    sign_command_shape(cmd, epoch, t, u)
    for when in ('before', 'after'):
        if when == 'after':
            r = subprocess.run(cmd, capture_output=True, text=True, timeout=120, env=dict(t.SIGNER_ENV_R8))
            (record_dir / 'sign-sys.log').write_text(r.stdout + r.stderr)
            if r.returncode != 0:
                raise Stop('osslsigncode failed (see sign-sys.log)')
        pre, fails = t.signing_preflight_r8()
        if fails:
            raise Stop(f'signing preflight {when} the signer: {fails}')
    signed = Path(signed_path).read_bytes()
    if m.leaf_thumbprints(m.pe_pkcs7(signed)) != [m.SIGNER] or not m.normalized_equal(data, signed):
        raise Stop('signer or normalized content differs')
    if desc.encode('ascii') not in signed:
        raise Stop('the signature does not carry the description')
    v = t.after_signing_r8(data, signed, desc, str(record_dir / 'after-signing-sys-r8.json'))
    return {'description': desc, 'signer_thumbprint': m.SIGNER, 'signing_time': epoch,
            'pe_digest': m.authenticode_digest(signed), 'after_signing': v['manifest']['verdict'],
            'release_tool': {'path': rt['path'], 'sha256': rt['sha256'], 'revision': t.TOOL_REVISION,
                             'used': ['signing_preflight_r8', 'sign_cmd', 'description', 'after_signing_r8',
                                      'SIGN_OPTIONS_R8', 'm.leaf_thumbprints', 'm.normalized_equal',
                                      'm.authenticode_digest'],
                             'deviation': "'-time <SOURCE_DATE_EPOCH>' added to sign_cmd's command; the signer is "
                                          'run between two of the tool\'s preflights with its SIGNER_ENV_R8; '
                                          "run_signer_r8's command-shape check (RT11, RT91) is re-made there, before "
                                          "the first preflight, with '-time <SOURCE_DATE_EPOCH>' right before '-in' "
                                          'the one extra option allowed',
                             'relocated': sorted(set(relocated))}}


GENERATED = ['src/asahi/libagx/libagx.spv', 'src/asahi/libagx/libagx.h', 'src/asahi/libagx/libagx.cpp',
             'src/asahi/lib/libagx_shaders.h', 'src/asahi/lib/libagx_shaders.c',
             'src/poly/cl/libpoly.spv', 'src/poly/cl/libpoly.h', 'src/poly/cl/libpoly.cpp']
GENERATORS = {'src/asahi/libagx/libagx.spv': 'mesa_clc', 'src/asahi/libagx/libagx.h': 'vtn_bindgen2',
              'src/asahi/lib/libagx_shaders.h': 'asahi_clc', 'src/poly/cl/libpoly.spv': 'mesa_clc',
              'src/poly/cl/libpoly.h': 'vtn_bindgen2'}


def record_generated(build, native, dest, native_record, src, mp, logs):
    """The libagx/libpoly set the Windows build generated: OUT/generated (files/, INPUTS, SHA256SUMS, as a
    pinned set for gpu/honeykrisp-port/pinned-generated-replay.py) and its manifest entry. Each output's
    command in build.ninja must run the native tool built from the pinned commit."""
    ninja = PINS['native_tools']['ninja']
    for rel, tool in GENERATORS.items():
        cmd = subprocess.run([ninja, '-C', str(build), '-t', 'commands', '-s', rel], check=True,
                             capture_output=True, text=True).stdout.strip().splitlines()[-1]
        if cmd.split()[0] != str(native / 'bin' / tool):
            raise Stop(f'{rel} was not made by {native}/bin/{tool}: {cmd[:200]}')
    for rel in GENERATED:
        (dest / 'files' / rel).parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(build / rel, dest / 'files' / rel)
    r = subprocess.run([PINS['tools']['python311'], '-I', str(src / 'gpu/honeykrisp-port/pinned-generated-replay.py'),
                        '--record-inputs', str(build), 'src/asahi/libagx/libagx.spv', 'src/poly/cl/libpoly.spv'],
                       capture_output=True, text=True, env={'PATH': '/usr/bin:/bin', 'NINJA': ninja})
    if r.returncode:
        raise Stop(f'recording the generated set\'s inputs failed: {r.stderr}')
    (dest / 'INPUTS').write_text(r.stdout)
    files = {rel: fsha(dest / 'files' / rel) for rel in GENERATED}
    sums = ''.join(f'{h}  {rel}\n' for rel, h in files.items()) + f"{fsha(dest / 'INPUTS')}  INPUTS\n"
    (dest / 'SHA256SUMS').write_text(sums)
    (dest / 'TOOLS.json').write_text(json.dumps(native_record, indent=1, sort_keys=True) + '\n')
    (logs / 'generated-inputs.txt').write_text(r.stdout)
    roots = {}
    for line in r.stdout.splitlines():
        roots[line.split('  ')[2]] = roots.get(line.split('  ')[2], 0) + 1
    nt = PINS['native_tools']
    return {'how': 'generated in the Windows build by mesa_clc, vtn_bindgen2 and asahi_clc built for this Mac '
                   'from the pinned Mesa commit (tools/one-tree/build-native-tools.py); OUT/generated holds the '
                   'set as a pinned set (SHA256SUMS, INPUTS, files/)',
            'mesa_commit': mp['commit'], 'sha256sums': sha(sums.encode()), 'files': files,
            'inputs': {'sha256': fsha(dest / 'INPUTS'), 'recorded': roots},
            'native_tools': {'versions': native_record['versions'], 'programs': native_record['programs'],
                             'libclc': nt['libclc'], 'llvmspirvlib_release': nt['llvmspirvlib_release']},
            'reference_toolchain': nt['reference']}


def parse_inf_source_disks_files(inf_text):
    """Parse ordered filenames from [SourceDisksFiles] of an INF."""
    m = re.search(r'^\[SourceDisksFiles\]\s*$(.*?)(?=^\[|\Z)', inf_text, re.M | re.S)
    if not m:
        raise Stop('AppleAgxWddm.inf has no [SourceDisksFiles] section')
    files = []
    for raw in m.group(1).splitlines():
        code = raw.split(';', 1)[0].strip()
        if not code or '=' not in code:
            continue
        files.append(code.split('=', 1)[0].strip())
    if not files:
        raise Stop('AppleAgxWddm.inf [SourceDisksFiles] is empty')
    return files


def parse_inf_copy_files(inf_text, sections=('AppleAgxWddm_Driver', 'AppleAgxWddm_UMD')):
    """Parse ordered filenames from the named INF CopyFiles sections."""
    files = []
    for section in sections:
        m = re.search(rf'^\[{re.escape(section)}\]\s*$(.*?)(?=^\[|\Z)', inf_text, re.M | re.S)
        if not m:
            raise Stop(f'AppleAgxWddm.inf is missing [{section}]')
        for raw in m.group(1).splitlines():
            code = raw.split(';', 1)[0].strip()
            if code:
                files.append(code.split(',', 1)[0].strip())
    return files


def parse_cdf_catalog_files(cdf_text):
    """Parse <HASH>name=name entries from [CatalogFiles] of a MakeCat CDF."""
    m = re.search(r'^\[CatalogFiles\]\s*$(.*?)(?=^\[|\Z)', cdf_text, re.M | re.S)
    if not m:
        raise Stop('AppleAgxWddm.cdf has no [CatalogFiles] section')
    files = []
    for raw in m.group(1).splitlines():
        code = raw.split(';', 1)[0].strip()
        if not code or '=' not in code:
            continue
        lhs, rhs = code.split('=', 1)
        if not lhs.startswith('<HASH>') or lhs[len('<HASH>'):].strip() != rhs.strip():
            raise Stop(f'AppleAgxWddm.cdf malformed [CatalogFiles] entry: {code!r}')
        files.append(rhs.strip())
    return files


def render_agx_inf(inx_text, driverver, include_d3d12):
    """Render AppleAgxWddm.inx into AppleAgxWddm.inf with optional D3D12 triad pruning."""
    inf = inx_text.replace('$ARCH$', 'arm64')
    inf, nsub = re.subn(r'^DriverVer\s*=.*$', f'DriverVer   = {driverver}', inf, count=1, flags=re.M)
    if nsub != 1 or '$ARCH$' in inf or f'DriverVer   = {driverver}\n' not in inf:
        raise Stop('the INF did not render')
    if not include_d3d12:
        d3d12_lower = {name.lower() for name in D3D12_UMD_FILES}
        pruned = []
        for line in inf.splitlines():
            code = line.split(';', 1)[0].strip()
            head = re.split(r'[=,]', code, maxsplit=1)[0].strip().lower()
            if head in d3d12_lower:
                continue
            if re.match(r'^\s*HKR\s*,\s*,\s*InstalledDisplayDrivers\b', code, re.I):
                line = re.sub(r',\s*AuroraD3D12\b', '', line, flags=re.I)
            elif re.match(r'^\s*HKR\s*,\s*,\s*UserModeDriverName\b', code, re.I):
                line = re.sub(r',\s*"?%13%\\AuroraD3D12\.dll"?', '', line, flags=re.I)
            pruned.append(line)
        inf = '\n'.join(pruned) + '\n'
    if re.search(r'\$[A-Za-z][A-Za-z0-9_]*\$', inf):
        raise Stop('AppleAgxWddm.inf contains unresolved stamp variables')
    return inf


def render_agx_cdf(cdf_template_text, inf_text):
    """Generate AppleAgxWddm.cdf matching AppleAgxWddm.inf [SourceDisksFiles]."""
    parts = re.split(r'^\[CatalogFiles\]\s*$', cdf_template_text, maxsplit=1, flags=re.M)
    if len(parts) != 2:
        raise Stop('AppleAgxWddm.cdf template is missing [CatalogFiles]')
    members = ['AppleAgxWddm.inf', *parse_inf_source_disks_files(inf_text)]
    return (
        parts[0].rstrip()
        + '\n\n[CatalogFiles]\n'
        + '\n'.join(f'<HASH>{name}={name}' for name in members)
        + '\n'
    )


def validate_package_completeness(pkg_dir, inf_text, cdf_text):
    """Fail-closed completeness gate across INF [SourceDisksFiles], CopyFiles, CDF, and pkg_dir."""
    pkg = Path(pkg_dir)
    source_files = parse_inf_source_disks_files(inf_text)
    copy_files = parse_inf_copy_files(inf_text)
    if set(copy_files) != set(source_files):
        raise Stop(
            f'INF CopyFiles {sorted(set(copy_files))} disagree with [SourceDisksFiles] {sorted(set(source_files))}'
        )
    cdf_files = parse_cdf_catalog_files(cdf_text)
    expected_cdf = {'AppleAgxWddm.inf'} | set(source_files)
    if set(cdf_files) != expected_cdf:
        raise Stop(
            f'CDF [CatalogFiles] {sorted(set(cdf_files))} disagree with INF {sorted(expected_cdf)}'
        )
    missing = [name for name in ['AppleAgxWddm.inf', *source_files] if not (pkg / name).is_file()]
    if missing:
        raise Stop(f'package is missing [SourceDisksFiles]/[CatalogFiles] members: {missing}')
    return source_files


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('--out', type=Path, required=True, help='a new folder for this run')
    ap.add_argument('--d3d12-dir', type=Path, default=None,
                    help='optional folder containing AuroraD3D12.dll, AuroraD3D12_arm64.dll, and AuroraD3D12_ec.dll')
    a = ap.parse_args()
    if os.environ.get('AGX_WDDM_D3D11_BACKEND') != 'triton':
        raise Stop('one-tree reproduces the pinned Triton stack only. Set AGX_WDDM_D3D11_BACKEND=triton '
                   'explicitly or use tools/driver package agx-wddm for native D3D11.')
    if not (sys.flags.isolated and sys.flags.dont_write_bytecode):
        raise Stop('run under python3.11 -I -B (the signing check needs it)')
    out = a.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    logs = out / 'logs'
    logs.mkdir()

    commit = git('rev-parse', 'HEAD')
    dirty = git('status', '--porcelain', '--untracked-files=no')
    if dirty:
        raise Stop(f'the tree has uncommitted changes; commit first:\n{dirty}')
    epoch = int(git('log', '-1', '--format=%ct', commit))
    version, marker = version_from_header(commit)
    driverver = time.strftime('%m/%d/%Y', time.gmtime(epoch)) + ',' + version
    print(f'one-tree build: commit {commit} version {version} SOURCE_DATE_EPOCH {epoch}', flush=True)

    mp = PINS['mesa']
    mesa_repo_check(mp['repository'], mp['commit'])     # the source itself: fresh_mesa_worktree, below
    dp = PINS['dxvk']
    if git('rev-parse', 'HEAD', cwd=dp['source']) != dp['commit'] or git('status', '--porcelain', cwd=dp['source']):
        raise Stop(f"the DXVK source is not clean at {dp['commit']}")
    tools_before = checked_tool_pins()        # before the work folder is emptied or anything is built
    meson_check()

    work = Path(PINS['work_dir'])
    if not str(work).endswith('/one-tree/work'):
        raise Stop(f'work_dir {work} is not a one-tree work folder')
    mesa_src = work / 'mesa-source'
    release_mesa_worktree(mp['repository'], mesa_src)
    if work.exists():
        # Finder writes .DS_Store into folders as they are emptied, so a single rmtree can meet "directory not
        # empty"; retry a few times, then stop.
        for attempt in range(20):
            try:
                shutil.rmtree(work)
                break
            except OSError as e:
                if attempt == 19:
                    raise Stop(f'cannot empty the work folder {work}: {e}')
                time.sleep(0.25)
    src = work / 'src'
    src.mkdir(parents=True)
    tar = subprocess.run(['/usr/bin/git', '-C', str(REPO), 'archive', '--format=tar', commit, *EXPORT_PATHS],
                         check=True, stdout=subprocess.PIPE, env=GIT_ENV).stdout
    subprocess.run(['/usr/bin/tar', '-xf', '-', '-C', str(src)], input=tar, check=True)
    check_names(src)
    fresh_mesa_worktree(mp['repository'], mp['commit'], mesa_src, work)
    trees = {p: git('rev-parse', f'{commit}:{p}') for p in EXPORT_PATHS}
    builds = {}
    T = PINS['tools']
    sysp = '/usr/bin:/bin:/usr/sbin:/sbin'

    # Kernel image: the 0.20.3.0 release build line (build-8), under env -i.
    kout = work / 'kernel-out/AppleAgxWddm'
    kenv = {'PATH': f"{Path(T['python311']).parent.parent / 'libexec/bin'}:{sysp}", 'LC_ALL': 'C', 'TZ': 'UTC',
            'TMPDIR': str(work / 'tmp-kernel'), 'PYTHONDONTWRITEBYTECODE': '1', 'PYTHONNOUSERSITE': '1',
            'SOURCE_DATE_EPOCH': str(epoch), 'AURORA_ASAHI_WORKSPACE': PINS['asahi_workspace'],
            'OUT_DIR': str(kout), 'CLANG_CL': T['clang_cl'], 'LINKER': T['lld_link'],
            'LLVM_READOBJ': T['llvm_readobj'], 'LLVM_OBJDUMP': T['llvm_objdump']}
    (work / 'tmp-kernel').mkdir()
    builds['kernel'] = run('kernel', ['/bin/zsh', '-f', './build-macos.sh'], kenv,
                           src / 'drivers/AppleAgxWddm', logs)

    # DXVK pair (umd variant): must be the pinned pair.
    toolsdir = work / 'tools'
    toolsdir.mkdir()
    rg_shim_check(write_rg_shim(toolsdir))
    base = {'PATH': f"{toolsdir}:{Path(T['umd_python']).parent}:{sysp}", 'HOME': os.path.expanduser('~'),
            'LANG': 'en_US.UTF-8'}
    denv = dict(base, TMPDIR=str(work / 'tmp-dxvk'), DXVK_SOURCE=dp['source'], TOOLCHAINS=PINS['toolchains'],
                BUILD_ROOT=str(work / 'dxvk'))
    (work / 'tmp-dxvk').mkdir()
    builds['dxvk'] = run('dxvk', ['/bin/zsh', str(src / 'gpu/dxvk-port/build-d3d11-windows.sh'), 'arm64', 'umd'],
                         denv, work, logs)
    dxvk_bin = work / 'dxvk/dxvk-d3d11-umd-windows/arm64/bin'
    for n, h in dp['expect'].items():
        if fsha(dxvk_bin / n) != h:
            raise Stop(f'{n} is {fsha(dxvk_bin / n)}, not the pinned {h}')

    # Our D3D11 DLL.
    uenv = dict(base, TMPDIR=str(work / 'tmp-umd'), AURORA_ASAHI_WORKSPACE=PINS['asahi_workspace'],
                TOOLCHAINS=PINS['toolchains'], BUILD_ROOT=str(work / 'umd'), AURORA_DXVK_UMD_DIR=str(dxvk_bin),
                AURORA_DXVK_UMD_MANIFEST=str(dxvk_bin.parent / 'BUILD-MANIFEST.txt'), AGX_GPU_DIAG='0',
                AURORA_UMD_BACKEND='none', SOURCE_DATE_EPOCH=str(epoch))
    (work / 'tmp-umd').mkdir()
    builds['umd'] = run('umd', ['/bin/zsh', str(src / 'umd/build-macos.sh')], uenv, src, logs)
    umd_out = work / 'umd/aurora-umd'

    # mesa_clc, vtn_bindgen2 and asahi_clc for this Mac, from the pinned Mesa commit.
    native = work / 'native-tools'
    builds['native_tools'] = run('native-tools', [T['python311'], '-I', '-B',
                                                  str(src / 'tools/one-tree/build-native-tools.py'),
                                                  '--commit', mp['commit'], '--dest', str(native)],
                                 {'PATH': sysp, 'HOME': os.path.expanduser('~'), 'LANG': 'en_US.UTF-8',
                                  'GIT_NO_LAZY_FETCH': '1'}, work, logs)
    native_record = json.loads((native / 'TOOLS.json').read_text())

    # The Vulkan driver from the pinned Mesa commit, against this tree's contract and agreement; the
    # Windows build generates libagx/libpoly with the native tools above.
    menv = dict(base, PATH=f"{toolsdir}:{Path(T['mesa_python']).parent}:/opt/homebrew/bin:{sysp}",
                TMPDIR=str(work / 'tmp-mesa'), TOOLCHAINS=PINS['toolchains'], MESA_SOURCE=str(mesa_src),
                BUILD_ROOT=str(work / 'mesa'), HONEYKRISP_WINSYS='d3dkmt', GIT_NO_LAZY_FETCH='1',
                MESA_CLC_NATIVE=str(native), GLSLANG_VALIDATOR=PINS['native_tools']['glslang'],
                MESON_PACKAGE_CACHE_DIR=str(Path(PINS['toolchains']) / 'meson-packagecache'),
                LLVM_READOBJ=str(Path(PINS['toolchains']) / 'llvm-mingw/bin/llvm-readobj'),
                LLVM_OBJDUMP=str(Path(PINS['toolchains']) / 'llvm-mingw/bin/llvm-objdump'),
                SOURCE_DATE_EPOCH=str(epoch),
                # The cross-installed SPIRV-Tools and DirectX-Headers .pc files name their prefix by absolute
                # path; pkgconf takes it from each file's own location instead (2026-11-21 workspace move).
                PKG_CONFIG_RELOCATE_PATHS='1')
    (work / 'tmp-mesa').mkdir()
    builds['mesa'] = run('mesa', ['/usr/bin/sandbox-exec', '-p', NO_NET, '/bin/zsh', '-f',
                                  str(src / 'gpu/honeykrisp-port/build-windows.sh'), 'arm64', 'd3dkmt'],
                         menv, work, logs)
    # What the build wrote into its source (Meson's extracted zlib, Python's __pycache__) goes to the logs; a tracked
    # file it changed stops the package.
    st = git_hermetic(mesa_src, 'status', '--porcelain=v1', '--ignored')
    (logs / 'mesa-source-after-build.txt').write_text(st.stdout + st.stderr)
    changed = [x for x in st.stdout.splitlines() if x[:2] not in ('??', '!!')]
    if st.returncode or changed:
        raise Stop(f'the Mesa build changed tracked files of its source (or status failed): {changed[:10]}')
    mesa_out = work / 'mesa/honeykrisp-d3dkmt-windows/arm64'
    generated = record_generated(work / 'mesa/honeykrisp-mesa-d3dkmt-arm64', native, out / 'generated',
                                 native_record, src, mp, logs)
    builds['libagx_desk_check'] = run('libagx-desk-check', [
        T['python311'], '-I', '-B', str(src / 'tools/one-tree/check-libagx-set.py'), '--mesa', str(mesa_src),
        '--commit', mp['commit'], '--generated', str(out / 'generated'),
        '--record', str(out / 'generated/DESK-CHECK.json')],
        {'PATH': sysp, 'HOME': os.path.expanduser('~'), 'GIT_NO_LAZY_FETCH': '1'}, work, logs)
    desk = json.loads((out / 'generated/DESK-CHECK.json').read_text())
    generated['desk_check'] = {k: desk[k] for k in ('verdict', 'entry_points', 'g18g_tessellation')}

    # Step 3's off-screen test program, when its source is in this commit.
    test_src = src / 'tools/one-tree/offscreen-test/build.sh'
    if test_src.exists():
        tenv = dict(base, TMPDIR=str(work / 'tmp-test'), TOOLCHAINS=PINS['toolchains'],
                    AURORA_ASAHI_WORKSPACE=PINS['asahi_workspace'], OUT_DIR=str(work / 'test'),
                    SOURCE_DATE_EPOCH=str(epoch))
        (work / 'tmp-test').mkdir()
        builds['offscreen_test'] = run('offscreen-test', ['/bin/zsh', '-f', str(test_src)], tenv,
                                       test_src.parent, logs)

    # Gears 3D test program, when its source is in this commit.
    gears_src = src / 'tools/one-tree/gears-test/build.sh'
    if gears_src.exists():
        genv = dict(base, TMPDIR=str(work / 'tmp-gears'), TOOLCHAINS=PINS['toolchains'],
                    OUT_DIR=str(work / 'gears-test'), SOURCE_DATE_EPOCH=str(epoch))
        (work / 'tmp-gears').mkdir()
        builds['gears_test'] = run('gears-test', ['/bin/zsh', '-f', str(gears_src)], genv,
                                   gears_src.parent, logs)

    if tool_pins() != tools_before:
        raise Stop('a tool changed during the build')

    # The package folder.
    pkg = out / 'package'
    pkg.mkdir()
    (out / 'unsigned').mkdir()
    (out / 'symbols').mkdir()
    (out / 'signing').mkdir()
    shutil.copy2(kout / 'AppleAgxWddm.sys', out / 'unsigned/AppleAgxWddm.sys')
    shutil.copy2(kout / 'AppleAgxWddm.map', out / 'symbols/AppleAgxWddm.map')
    kdata = (out / 'unsigned/AppleAgxWddm.sys').read_bytes()
    marker_check('AppleAgxWddm.sys', kdata, marker)
    if pe_timestamp(kdata) != epoch:
        raise Stop('the kernel image TimeDateStamp is not SOURCE_DATE_EPOCH')
    ro = subprocess.run([T['llvm_readobj'], '--coff-imports', str(out / 'unsigned/AppleAgxWddm.sys')],
                        capture_output=True, text=True, env={'PATH': sysp, 'LC_ALL': 'C'})
    if ro.returncode != 0:
        raise Stop(f'llvm-readobj --coff-imports failed (rc {ro.returncode}): {ro.stderr[-300:]}')
    kernel_imports = kernel_import_gate(ro.stdout, (src / 'tools/one-tree/KERNEL-IMPORTS.txt').read_text())
    print(f"kernel imports: {kernel_imports['count']}, all on KERNEL-IMPORTS.txt", flush=True)
    signing = sign_kernel(out / 'unsigned/AppleAgxWddm.sys', pkg / 'AppleAgxWddm.sys', epoch, version, out / 'signing')
    marker_check('AppleAgxWddm.sys (signed)', (pkg / 'AppleAgxWddm.sys').read_bytes(), marker)

    shutil.copy2(umd_out / 'AuroraD3D11Triton.dll', pkg / 'AuroraD3D11Triton.dll')
    shutil.copy2(umd_out / 'AuroraD3D11Triton.unstripped.dll', out / 'symbols/AuroraD3D11Triton.unstripped.dll')
    for n in dp['expect']:
        shutil.copy2(dxvk_bin / n, pkg / n)
    shutil.copy2(mesa_out / 'bin/vulkan_asahi.dll', pkg / 'vulkan_asahi.dll')
    shutil.copy2(mesa_out / 'symbols/vulkan_asahi.unstripped.dll', out / 'symbols/vulkan_asahi.unstripped.dll')
    shutil.copy2(src / 'drivers/AppleAgxWddm/asahi_d3dkmt_icd.json', pkg / 'asahi_d3dkmt_icd.json')

    include_d3d12 = False
    d3d12_src = None
    if a.d3d12_dir is not None:
        d3d12_src = a.d3d12_dir.resolve()
        missing_d3d12 = [n for n in D3D12_UMD_FILES if not (d3d12_src / n).is_file()]
        if missing_d3d12:
            raise Stop(f'--d3d12-dir {d3d12_src} is missing AuroraD3D12 triad member(s): {missing_d3d12}')
        include_d3d12 = True
    else:
        present_in_umd = [n for n in D3D12_UMD_FILES if (umd_out / n).is_file()]
        if present_in_umd:
            if len(present_in_umd) != len(D3D12_UMD_FILES):
                raise Stop(f'partial AuroraD3D12 triad in {umd_out}: {present_in_umd}')
            d3d12_src = umd_out
            include_d3d12 = True
    if include_d3d12 and d3d12_src is not None:
        for n in D3D12_UMD_FILES:
            shutil.copy2(d3d12_src / n, pkg / n)

    if 'offscreen_test' in builds:
        shutil.copy2(work / 'test/aurora-offscreen-test.exe', pkg / 'aurora-offscreen-test.exe')
    if 'gears_test' in builds:
        shutil.copy2(work / 'gears-test/aurora-gears-test.exe', pkg / 'aurora-gears-test.exe')
    marker_files = ['AuroraD3D11Triton.dll', 'vulkan_asahi.dll']
    if 'offscreen_test' in builds:
        marker_files.append('aurora-offscreen-test.exe')
    if 'gears_test' in builds:
        marker_files.append('aurora-gears-test.exe')
    for n in marker_files:
        marker_check(n, (pkg / n).read_bytes(), marker)
    stamps = {n: pe_timestamp((pkg / n).read_bytes()) for n in
              ('AppleAgxWddm.sys', 'AuroraD3D11Triton.dll', 'vulkan_asahi.dll')}

    inx = subprocess.check_output([sys.executable, '-I', '-B',
                                   str(src / 'drivers/AppleAgxWddm/render_inf.py'), 'triton'], text=True)
    inf = render_agx_inf(inx, driverver, include_d3d12=include_d3d12)
    cdf_template = (src / 'drivers/AppleAgxWddm/AppleAgxWddm.cdf').read_text()
    cdf = render_agx_cdf(cdf_template, inf)
    switches_in_inf = [s for s in SWITCHES if re.search(rf'^\s*HKR,,\s*{s},', inf, re.I | re.M)]
    (pkg / 'AppleAgxWddm.inf').write_bytes(inf.encode('ascii'))
    (pkg / 'AppleAgxWddm.cdf').write_bytes(cdf.encode('ascii'))
    validate_package_completeness(pkg, inf, cdf)

    files = []
    for p in sorted(pkg.iterdir()):
        b = p.read_bytes()
        files.append({'name': p.name, 'sha256': sha(b), 'length': len(b)})
    manifest = {
        'schema': 'j813-one-tree-package-v1',
        'version': version, 'driverver': driverver, 'hwid': 'ACPI\\AURA8171',
        'status': 'BUILT, NOT INSTALLED: the coordinator writes the receipt that names this manifest',
        'source': {'repository': 'AuroraSilicon', 'branch': git('rev-parse', '--abbrev-ref', 'HEAD'),
                   'commit': commit, 'source_date_epoch': epoch, 'trees': trees},
        'pins': {'mesa': dict({k: mp[k] for k in ('repository', 'branch', 'commit')},
                              source_tree='a fresh detached worktree of the commit (git worktree add --detach) '
                                          'made in the work folder as mesa-source, git status --untracked-files=all '
                                          '--ignored clean before the build'),
                 'dxvk': {'commit': dp['commit'], 'expect': dp['expect']}},
        'libagx_generated': generated,
        'version_marker': marker,
        'pe_timestamps': stamps,
        'kernel': {'unsigned_sha256': sha(kdata), 'unsigned_length': len(kdata), 'imports': kernel_imports,
                   **signing},
        'd3d12_umd_included': include_d3d12,
        'switches_in_inf': switches_in_inf,
        'files': files,
        'tools': {k: v['sha256'] for k, v in tools_before.items()},
    }
    (pkg / 'MANIFEST.json').write_text(json.dumps(manifest, indent=1, sort_keys=True) + '\n')
    (pkg / 'SHA256SUMS').write_text(''.join(f"{f['sha256']}  {f['name']}\n" for f in files) +
                                    f"{fsha(pkg / 'MANIFEST.json')}  MANIFEST.json\n")
    record = {'schema': 'j813-one-tree-run-v1', 'out': str(out), 'work': str(work), 'builds': builds,
              'tools': tools_before, 'ended': time.strftime('%Y-%m-%d %H:%M:%S %Z'),
              'manifest_sha256': fsha(pkg / 'MANIFEST.json')}
    (out / 'RUN-RECORD.json').write_text(json.dumps(record, indent=1, default=str) + '\n')
    print(f"PACKAGE {pkg} MANIFEST sha256 {record['manifest_sha256']}")
    for f in files:
        print(f"  {f['sha256']}  {f['length']:>9}  {f['name']}")
    return 0


if __name__ == '__main__':
    try:
        sys.exit(main())
    except Stop as e:
        print(f'STOP: {e}', file=sys.stderr)
        sys.exit(1)
