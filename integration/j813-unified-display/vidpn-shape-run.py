#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""J813 unified VidPN target shape. See VIDPN-SHAPE-FAILURES.md.

Replay the actual display library bodies, J813 board descriptor, mode/EDID/DMM
cores and WDDM cadence check with a modeled DMM and monitor.sys. No hardware
or private receipts required. The optional base comparison changes only the
AppleDisplay.c bodies, holding the board, cores and host model constant.

  python3 -I vidpn-shape-run.py --out NEW_DIR [--base-ref PRE_CLEANUP_COMMIT]
"""
import argparse, base64, hashlib, json, os, pathlib, re, subprocess

if not __debug__:
    raise RuntimeError('This replay requires Python assertions. Run without -O.')

R = pathlib.Path(__file__).resolve().parents[2]
H = pathlib.Path(__file__).resolve().parent
D = R / 'common/display'
CORE = R / 'drivers/AppleAgxWddm/core'
# Public fixture from the J813 BasicDisplay monitor on boot 74.
EDID_B64 = ('AP///////wAGEBQUAAAAAAAhAQSVHhR4Au6Ro1RMmSYPUFQAAAABAQEBAQEBAQEBAQEBAQEBcWgAUKCAGGAYIDYALsQQAAAeAAAA/ABB'
            'cHBsZSBQYW5lbAogAAAAEAAAAAAAAAAAAAAAAAAAAAAAEAAAAAAAAAAAAAAAAAAAAIY=')
_ASAHI = os.environ.get('AURORA_ASAHI_WORKSPACE') or os.environ.get('ASI_ASAHI_WORKSPACE') or ''
WDK = pathlib.Path(os.environ.get('WDK_ROOT') or f'{_ASAHI}/build/deps/wdk-arm64-26100.6584/package/c')
SDK = pathlib.Path(os.environ.get('SDK_ROOT') or f'{_ASAHI}/build/deps/windows-sdk-cpp-26100.6584/package/c')
CLANG_CL = pathlib.Path(os.environ.get('CLANG_CL') or '/opt/homebrew/opt/llvm/bin/clang-cl')

FUNCS = ['AppleDisplayGcdUlong', 'AppleDisplayFillSignalInfo',
         'AppleDisplaySourceModeMatches', 'AppleDisplaySignalInfosEqual', 'AppleDisplayDiagCensusMonitorModes',
         'AppleDisplayFillNotSpecifiedSignalInfo', 'AppleDisplayTargetModeMatches', 'AppleDisplayPackSourceModeFields',
         'AppleDisplayPackTargetModeFields', 'AppleDisplayPackSignalFields', 'AppleDisplayInitializeSourceModeCensus',
         'AppleDisplayInitializeTargetModeCensus', 'AppleDisplayRecordSourceModeCensus',
         'AppleDisplayRecordTargetModeCensus', 'AppleDisplayPublishSourceModeCensus',
         'AppleDisplayPublishTargetModeCensus', 'AppleDisplayValidatePathForSource', 'AppleDisplayValidatePath',
         'AppleDisplayPinnedModesMatch', 'AppleDisplayScaledModesEnabled', 'AppleDisplaySourceModeMatchesForScaling',
         'AppleDisplayAddSourceModePair', 'AppleDisplayAddSourceModesForScaling', 'AppleDisplayAddSingleTargetMode',
         'AppleDisplaySourceModeSetNeedsRebuild',
         'AppleDisplayTargetModeSetNeedsRebuild', 'AppleDisplaySourceModeSetWasConsumed',
         'AppleDisplayTargetModeSetWasConsumed', 'AppleDisplayScalingSupportMask', 'AppleDisplayRotationSupportMask',
         'AppleDisplayEnumVidPnCofuncModalityInner', 'AppleDisplayRecommendMonitorModesInner',
         'AppleDisplayLibraryGetVSyncFrequency']
FILL_DMM_SITES = {'AppleDisplayDiagCensusMonitorModes', 'AppleDisplayTargetModeMatches', 'AppleDisplayPinnedModesMatch',
                  'AppleDisplayAddSingleTargetMode', 'AppleDisplayTargetModeSetNeedsRebuild',
                  'AppleDisplayRecommendMonitorModesInner'}
PREDICATE_SITES = {'AppleDisplayDirectFillDmmSignalInfo', 'AppleDisplayAddSingleTargetMode',
                   'AppleDisplayRecommendMonitorModesInner'}


def pin(p):
    b = pathlib.Path(p).read_bytes()
    return {'sha256': hashlib.sha256(b).hexdigest(), 'bytes': len(b)}


def body(t, n):
    """The definition of n: a line that starts with its return type (call sites are indented)."""
    m = re.search(r'(?m)^(?:static\s+)?\w+[\s*]+' + n + r'\([^;]*?\)\s*\{', t)
    assert m, n
    return t[m.start():t.index('\n}\n', m.start()) + 3]


def enclosing(t, i):
    defs = [m for m in re.finditer(r'(?m)^(?:static\s+)?(?:NTSTATUS|VOID|BOOLEAN|ULONG)\s+(?:APIENTRY\s+)?(\w+)\(', t)
            if m.start() < i]
    return defs[-1].group(1) if defs else '?'


def generate(o, src):
    """vidpn-shape.inc: the census gates, the J813 DMM block exactly as written (from its #if through the macro,
    then the #else macro and #endif), the enumeration diagnostics typedef, then the actual bodies in source order."""
    parts = re.findall(r'(?m)^static volatile LONG AppleDisplay(?:Source|Target)ModeCensusPublished = 0;$', src)
    assert len(parts) == 2
    ids = re.findall(r'(?m)^#define APPLE_DISPLAY_VIDPN_(?:SOURCE|TARGET)_ID\s+\w+$', (D / 'AppleDisplay.h').read_text())
    assert len(ids) == 2
    direct = (D / 'AppleDisplayDirectCore.c').read_text()
    start = direct.index('const struct asi_dcp_board_config asi_dcp_board_j813 = {')
    board = direct[start:direct.index('\n};', start) + 3]
    parts = ids + parts + [board]
    a = src.index('#if APPLE_DISPLAY_DIRECT_SESSION\n#include "AppleDisplayDirectDmmCore.h"')
    e = src.index('#define AppleDisplayFillDmmSignalInfo AppleDisplayDirectFillDmmSignalInfo\n', a)
    j813 = src[a:e] + '#define AppleDisplayFillDmmSignalInfo AppleDisplayDirectFillDmmSignalInfo\n'
    tail = '#else\n#define AppleDisplayFillDmmSignalInfo AppleDisplayFillSignalInfo\n#endif\n'
    assert src.count(tail) == 1
    s = src.index('typedef struct _APPLE_DISPLAY_ENUM_DIAGNOSTICS {')
    enum_diag = src[s:src.index('} APPLE_DISPLAY_ENUM_DIAGNOSTICS;', s) + len('} APPLE_DISPLAY_ENUM_DIAGNOSTICS;')]
    bodies = {n: body(src, n) for n in FUNCS}
    order = sorted(FUNCS, key=lambda n: src.index(bodies[n]))
    out = parts[:]
    for n in order:
        if n == 'AppleDisplaySourceModeMatches':     # the J813 block sits between the fill and the first compare
            out.append(j813 + tail)
        if n == 'AppleDisplayScalingSupportMask':
            out.append(enum_diag)
        out.append(bodies[n])
    (o / 'vidpn-shape.inc').write_text('\n'.join(out) + '\n')
    return order


def build(o, name, cc, legacy=False):
    defs = ['-DAPPLE_DISPLAY_DIRECT_SESSION=1', '-DAPPLE_DISPLAY_DIRECT_BURST=0']
    if legacy:  # Only for a pre-retirement --base-ref.
        defs.append('-DAPPLE_DISPLAY_EMBEDDED_LIBRARY=1')
    cmd = [str(cc), '-std=c17', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-Wno-unused-parameter',
           '-Wno-sign-compare', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-g', *defs, '-I' + str(o), '-I' + str(D),
           '-I' + str(CORE), '-o', str(o / name), str(H / 'vidpn-shape-e2e.c'), str(D / 'AppleDisplayModeCore.c'),
           str(D / 'AppleDisplayEdidCore.c'), str(D / 'AppleDisplayDirectDmmCore.c'), str(CORE / 'agxw_unified_cadence.c')]
    p = subprocess.run(cmd, capture_output=True, text=True)
    (o / (name + '.build.log')).write_text(p.stdout + p.stderr)
    assert p.returncode == 0, (name, p.stderr[-3000:])
    return cmd


def run(o, binary, edid, which):
    cases = o / ('cases-' + binary)
    cases.mkdir()
    p = subprocess.run([str(o / binary), str(cases), str(edid), which], capture_output=True, text=True)
    (o / (binary + '-' + which + '.log')).write_text(p.stdout + p.stderr)
    last = p.stdout.strip().splitlines()[-1] if p.stdout.strip() else '{}'
    return p.returncode, json.loads(last), p.stderr, cases


def preprocess(o, name, src_file):
    """AppleDisplay.c through clang-cl /EP with the active AppleAgxWddm build's flags (drivers/AppleAgxWddm/build-macos.sh)."""
    wi, si = WDK / 'Include/10.0.26100.0', SDK / 'Include/10.0.26100.0'
    shim = o / 'wdk-shim'
    if not shim.exists():
        shim.mkdir()
        (shim / 'wdm.h').write_text((wi / 'km/wdm.h').read_text(errors='surrogateescape')
                                    .replace('&##_variable', '&_variable', 1), errors='surrogateescape')
    cmd = [str(CLANG_CL), '--target=aarch64-pc-windows-msvc', '/nologo', '/EP', '/kernel', '/D_ARM64_', '/DARM64',
           '/D_WIN64', '/D_KERNEL_MODE', '/DPOOL_NX_OPTIN=1', '/DNTDDI_VERSION=0x0A000010', '/D_WIN32_WINNT=0x0A00',
           '/DAPPLE_DISPLAY_DIRECT_SESSION=1', '/DAPPLE_DISPLAY_DIRECT_BURST=0',
           '/I', str(shim), '/I', str(wi / 'km/crt'), '/I', str(wi / 'km'), '/I', str(wi / 'shared'),
           '/I', str(si / 'shared'), '/I', str(si / 'ucrt'), '/I', str(D),
           '/I', str(R / 'common/dcp'), '/I', str(R / 'drivers/AppleDart'), '/I', str(R / 'drivers/AppleRtkit'),
           '/I', str(R / 'drivers/AppleAgxWddm/km'), '/I', str(R / 'drivers/AppleAgxWddm/core')]
    cmd += ['--', str(src_file)]
    p = subprocess.run(cmd, capture_output=True)
    (o / (name + '.log')).write_bytes(p.stderr)
    assert p.returncode == 0, (name, p.stderr[-2000:])
    (o / name).write_bytes(p.stdout)
    return p.stdout, cmd


def show_base_display_source(base_ref):
    base_ref = subprocess.run(['git', 'rev-parse', '--verify', '--end-of-options', base_ref + '^{commit}'],
                              cwd=R, check=True, capture_output=True, text=True).stdout.strip()
    for rel in ('common/display/AppleDisplay.c', 'drivers/AppleDisplay/AppleDisplay.c'):
        p = subprocess.run(['git', 'show', base_ref + ':' + rel], cwd=R, capture_output=True, text=True)
        if p.returncode == 0:
            return base_ref, p.stdout
    raise RuntimeError(f'AppleDisplay.c not found at {base_ref}')


def main():
    a = argparse.ArgumentParser()
    a.add_argument('--out', type=pathlib.Path, required=True)
    a.add_argument('--base-ref', help='also compare unified AppleDisplay.c behavior at this Git revision')
    args = a.parse_args()
    if not _ASAHI and not (os.environ.get('WDK_ROOT') and os.environ.get('SDK_ROOT')):
        a.error('set AURORA_ASAHI_WORKSPACE, or both WDK_ROOT and SDK_ROOT')
    o = args.out.resolve()
    o.mkdir(parents=True, exist_ok=False)
    inputs = [H / 'vidpn-shape-e2e.c', H / 'vidpn-shape-run.py', H / 'VIDPN-SHAPE-FAILURES.md', D / 'AppleDisplay.c',
              D / 'AppleDisplay.h', D / 'AppleDisplayDirectCore.c', D / 'AppleDisplayDirectCore.h',
              D / 'AppleDisplayModeCore.c', D / 'AppleDisplayModeCore.h',
              D / 'AppleDisplayEdidCore.c', D / 'AppleDisplayEdidCore.h', D / 'AppleDisplayDirectDmmCore.c',
              D / 'AppleDisplayDirectDmmCore.h', D / 'AppleDisplayModeSetCensus.h', D / 'AppleDisplayRuntimeTelemetry.h',
              D / 'AppleDisplayPresentCore.h', D / 'AppleDisplayLibrary.h', R / 'drivers/AppleAgxWddm/build-macos.sh',
              CORE / 'agxw_unified_cadence.c', CORE / 'agxw_unified_admission.h', CLANG_CL]
    before = {str(p): pin(p) for p in inputs}

    edid = base64.b64decode(EDID_B64, validate=True)
    assert len(edid) == 128 and sum(edid) % 256 == 0
    (o / 'edid-boot74.bin').write_bytes(edid)

    src = (D / 'AppleDisplay.c').read_text()
    start = ' '.join(body(src, 'AppleDisplayStartDevice').split())
    agxw_build = (R / 'drivers/AppleAgxWddm/build-macos.sh').read_text()
    pred = body(src, 'AppleDisplayDirectDmmDisplayOnly')
    fill_sites = sorted(enclosing(src, m.start()) for m in re.finditer(r'\bAppleDisplayFillDmmSignalInfo\(', src))
    pred_sites = sorted(enclosing(src, m.start()) for m in re.finditer(r'\bAppleDisplayDirectDmmDisplayOnly\(\)', src))
    direct = sorted(enclosing(src, m.start()) for m in re.finditer(r'\bAppleDisplayFillSignalInfo\(Device', src))
    want_direct = ['AppleDisplayDirectFillDmmSignalInfo', 'AppleDisplayLibraryGetVSyncFrequency',
                   'AppleDisplayRecommendMonitorModesInner']
    checks = {
        'AppleDisplayFillDmmSignalInfo is called exactly at the expected sites': fill_sites == sorted(FILL_DMM_SITES),
        'AppleDisplayDirectDmmDisplayOnly() is read exactly by the fill, the telemetry slot and the monitor site':
            pred_sites == sorted(PREDICATE_SITES),
        'AppleDisplayFillSignalInfo(Device, ...) is called directly only at the expected sites':
            direct == sorted(want_direct),
        'the unified AppleAgxWddm build defines APPLE_DISPLAY_DIRECT_SESSION and compiles common/display sources '
        '(without retired drivers/AppleDisplay paths or APPLE_DISPLAY_EMBEDDED_LIBRARY scaffolding)':
            '/DAPPLE_DISPLAY_DIRECT_SESSION=1' in agxw_build and '/DAPPLE_DISPLAY_DIRECT_BURST=0' in agxw_build and
            '"$project_dir/common/display/AppleDisplay.c"' in agxw_build and
            '"$project_dir/common/display/AppleDisplayModeCore.c"' in agxw_build and
            '"$project_dir/common/display/AppleDisplayEdidCore.c"' in agxw_build and
            '"$project_dir/common/display/AppleDisplayDirectDmmCore.c"' in agxw_build and
            'drivers/AppleDisplay' not in agxw_build and
            'APPLE_DISPLAY_EMBEDDED_LIBRARY' not in agxw_build,
        'the retired standalone AppleDisplay KMDOD build-macos.sh is absent':
            not (D / 'build-macos.sh').exists() and not (R / 'drivers/AppleDisplay/build-macos.sh').exists(),
        'start: select the J813 raster for a 2560x1664 owner':
            'if (OwnerBoard->panel_width == 2560u && OwnerBoard->panel_height == 1664u) { '
            'TimingRc = asi_disp_timing_j813_fixed( RefreshHz, &Device->NativeTiming);' in start,
        'start: ActiveFixed120Enabled = (RefreshHz == 120)':
            'Device->ActiveFixed120Enabled = RefreshHz == ASI_DISP_J414S_REFRESH_HZ;' in start,
        'start: build the SDR EDID from POST geometry and owner panel dimensions':
            'PanelWidthMm = OwnerBoard->panel_width_mm; PanelHeightMm = OwnerBoard->panel_height_mm;' in start and
            'OwnerBoard->panel_peak_nits > OwnerBoard->panel_max_nits' in start and
            'g_AppleDisplayHdrEdidValid = FALSE; EdidRc = asi_disp_edid_build( Device->PostDisplayInfo.Width, '
            'Device->PostDisplayInfo.Height, PanelWidthMm, PanelHeightMm, Device->Edid);' in start,
        'the 60 Hz monitor path adds nothing and writes AgxDiagMonitorAddSkipped = 1':
            'if (!Device->ActiveFixed120Enabled) {\n        AppleDisplayWriteDiagValue(Device, L"AgxDiagMonitorAddSkipped", 1u,'
            in body(src, 'AppleDisplayRecommendMonitorModesInner'),
    }
    # The flip start's cadence inputs: every writer of ActiveRefreshMilliHz / ActiveVsyncPeriod100ns in the
    # AppleDisplay and AppleAgxWddm sources (an assignment or an address handed out), with file:line.
    writers = []
    for p in sorted(list(D.glob('*.c')) + list((R / 'drivers/AppleAgxWddm/km').glob('*.c')) + list(CORE.glob('*.c'))):
        t = p.read_text(errors='replace')
        for m in re.finditer(r'(?:\b\w+(?:->|\.)(ActiveRefreshMilliHz|ActiveVsyncPeriod100ns)\s*=(?!=)|'
                             r'&\s*\w+(?:->|\.)(?:\w+\.)?(ActiveRefreshMilliHz|ActiveVsyncPeriod100ns)\b)', t):
            writers.append('%s:%d %s [%s]' % (p.relative_to(R), t.count('\n', 0, m.start()) + 1,
                                              ' '.join(t[m.start():t.index('\n', m.start())].split()),
                                              enclosing(t, m.start())))
    checks['cadence inputs: the only writers are a zero clear and AppleDisplayStartDevice (no other file, no fill)'] = (
        len(writers) == 4 and all(w.startswith('common/display/AppleDisplay.c:') for w in writers) and
        sum(1 for w in writers if '= 0;' in w) == 2 and
        sum(1 for w in writers if w.endswith('[AppleDisplayStartDevice]') and '= 0;' not in w) == 2)
    checks['cadence inputs: non-ProMotion owners use the selected refresh and period'] = (
        'OwnerBoardPre->preferred_refresh_hz >= 120u' in start and
        'else if (asi_disp_j414s_select_fixed_refresh(' in start and
        'asi_disp_fixed_refresh_period_100ns( RefreshHz, &Device->ActiveVsyncPeriod100ns)' in start and
        'Device->ActiveRefreshMilliHz = RefreshHz * 1000u;' in start and
        'Device->ActiveRefreshHz = RefreshHz;' in start and start.count('&RefreshHz)') == 1)
    checks['cadence inputs: the unified start is AppleDisplayStartDevice (library forward)'] = re.search(
        r'APPLE_DISPLAY_LIBRARY_FORWARD_STATUS\(\s*AppleDisplayLibraryStartDevice, AppleDisplayStartDevice,', src) is not None
    em_now, pp_cmd = preprocess(o, 'embedded-now.i', D / 'AppleDisplay.c')
    pp = em_now.decode(errors='replace')
    checks['unified display uses explicit targets in the WDK build'] = (
        'APPLE_DISPLAY_EMBEDDED_LIBRARY' not in src and 'return FALSE;' in pred and
        ' '.join(body(pp, 'AppleDisplayDirectDmmDisplayOnly').split()).endswith('{ return 0; }') and
        'AppleDisplayDirectFillDmmSignalInfo(Device, &Mode->VideoSignalInfo);' in
        body(pp, 'AppleDisplayAddSingleTargetMode'))
    (o / 'source-checks.json').write_text(json.dumps({'checks': checks, 'fill_dmm_sites': fill_sites,
                                                      'predicate_sites': pred_sites, 'direct_fill_sites': direct,
                                                      'cadence_input_writers': writers}, indent=1) + '\n')
    assert all(checks.values()), {n: v for n, v in checks.items() if not v}

    cc = CLANG_CL.with_name('clang').resolve()
    before[str(cc)] = pin(cc)
    generate(o, src)
    cmd_e = build(o, 'embedded', cc)
    rc_e, res_e, err_e, cases_e = run(o, 'embedded', o / 'edid-boot74.bin', 'all')
    assert rc_e == 0 and res_e.get('result') == 'PASS', err_e[-3000:]

    cases = {p.name: pin(p) for p in cases_e.iterdir()}
    assert set(cases) == {'embedded.json', 'embedded.trace', 'opposite.json', 'opposite.trace'}
    assert res_e['scenarios'] == 2 and res_e['checks'] > 0
    base_result = None
    if args.base_ref:
        base = o / 'base'
        base.mkdir()
        base_commit, base_src = show_base_display_source(args.base_ref)
        (base / 'AppleDisplay.c').write_text(base_src)
        generate(base, base_src)
        base_cmd = build(base, 'embedded', cc, legacy='APPLE_DISPLAY_EMBEDDED_LIBRARY' in base_src)
        rc, result, err, output = run(base, 'embedded', o / 'edid-boot74.bin', 'all')
        assert rc == 0 and result == res_e, err[-3000:]
        assert {p.name: pin(p) for p in output.iterdir()} == cases, 'base case traces differ'
        base_result = {'ref': args.base_ref, 'commit': base_commit, 'source': pin(base / 'AppleDisplay.c'),
                       'build_command': base_cmd, 'case_files_identical': True}

    # Each change must fail the specific check below, not merely crash or fail to compile.
    table = [('rebuild-expects-unspecified', 'AppleDisplayTargetModeMatches',
              'AppleDisplayFillDmmSignalInfo(Device, &Expected);',
              'AppleDisplayFillNotSpecifiedSignalInfo(Device, &Expected);', 'rebuild nothing'),
             ('monitor-keeps-j813-block', 'AppleDisplayRecommendMonitorModesInner',
              'if (AppleDisplayDirectDmmDisplayOnly()) {', 'if (AppleDisplayDirectOwnerActive()) {',
              'adds no driver monitor mode'),
             ('display-only-reverted', 'AppleDisplayDirectDmmDisplayOnly', 'return FALSE;',
              'return AppleDisplayDirectOwnerActive();', 'the published target is explicit'),
             ('native-only', 'AppleDisplayAddSourceModesForScaling', 'AppleDisplayScaledModesEnabled(Device)',
              'FALSE', 'native and scaled RGB sources')]
    mutants = []
    for name, func, old_text, new_text, witness in table:
        m = o / ('mutant-' + name)
        m.mkdir()
        inc = (o / 'vidpn-shape.inc').read_text()
        fb = body(inc, func)
        assert fb.count(old_text) == 1, name
        new_inc = inc.replace(fb, fb.replace(old_text, new_text))
        (m / 'vidpn-shape.inc').write_text(new_inc)
        build(m, 'embedded', cc)
        rc, verdict, err, _ = run(m, 'embedded', o / 'edid-boot74.bin', 'embedded')
        killed = (rc == 1 and verdict.get('result') == 'FAIL' and
                  any(witness in x for x in re.findall(r'(?m)^FAIL (.+)$', err)))
        assert killed, ('mutant survived', name, err[-1500:])
        mutants.append({'name': name, 'function': func, 'exit': rc, 'witness': witness, 'killed': killed,
                        'failed_checks': sorted(set(re.findall(r'(?m)^FAIL (.+)$', err)))})

    assert all(pin(pathlib.Path(p)) == v for p, v in before.items()), 'an input changed during the run'
    commit = subprocess.run(['git', 'rev-parse', 'HEAD'], cwd=R, capture_output=True, text=True).stdout.strip()
    dirty = bool(subprocess.run(['git', 'status', '--porcelain', '--', 'drivers', 'common/display', 'integration'],
                                cwd=R, capture_output=True, text=True).stdout.strip()) if commit else None
    result = {
        'result': 'PASS', 'workflow': 'integration/j813-unified-display/vidpn-shape-run.py',
        'source_commit': commit or None, 'source_dirty': dirty, 'base_comparison': base_result,
        'checks': res_e['checks'], 'embedded': res_e, 'standalone_retired': True,
        'case_files': cases, 'extracted_bodies': pin(o / 'vidpn-shape.inc'),
        'embedded_preprocessed': pin(o / 'embedded-now.i'),
        'mutants': mutants, 'source_checks': checks,
        'edid_sha256': hashlib.sha256(edid).hexdigest(), 'build_command': cmd_e, 'preprocess_command': pp_cmd,
        'inputs': before, 'hardware_qualified': False,
        'limits': ['The DMM schedule, target-add rule, and monitor.sys EDID decoding are modeled.',
                   'StartDevice is checked in source. The host replays its J813 timing and EDID inputs.'],
    }
    (o / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    print(json.dumps({'result': result['result'], 'checks': result['checks'], 'mutants_killed': len(mutants),
                      'base_compared': base_result is not None}))


if __name__ == '__main__':
    main()
