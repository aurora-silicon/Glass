#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Replay the production Wi-Fi credential helper (CentauriWifiHelper.c with the profile
reader CentauriWifiProfile.c) through its service entry point, with Windows, the driver
and the saved profiles substituted. No radio, driver or Windows runtime.

Failure model, and the case or the fixture assertion that shows it:
- The key of a network other than the one asked about is read: WlanGetProfile assertion,
  every case; saved-network and never-saved have such a profile next to it.
- A key outlives its answer, in the service's memory, in a profile text or in a decrypted
  buffer: checked at every new wait, at every free and at the end, every case.
- The wrong secret goes to the driver: other key derivation, password or name:
  saved-network; a 64-digit key taken for a password: hex-key; an old or unusable profile
  of the same name used instead of Windows' first good one: first-of-two.
- An answer carries another question's number, or a secret next to an error:
  get_answer, every case that asks.
- Windows leaves the key encrypted and it is sent like that: encrypted-key,
  cannot-decrypt; a failed derivation is sent as a key: no-derived-key.
- A profile Windows saves a moment later is missed: saved-late; a WLAN service that is
  not up yet ends the search: wlan-service-late.
- No answer when there is nothing to send, so the driver waits its full time:
  never-saved, no-usable-profile, damaged-profile.
- The next question is not taken in the driver's 4 s, or a refused late answer ends the
  service: other-network-next, answer-too-late.
- A question that makes no sense is looked up: bad-question-*, empty-question.
- Stopping hangs or answers after the stop: stop-while-waiting, stop-while-looking,
  shutdown.
- The open handle keeps Windows from removing, updating or restarting the driver, or the
  notice waits for itself: remove-while-waiting, remove-while-looking; afterwards the
  service does not come back: remove-while-waiting, removal-refused, surprise-removal.
- With the driver's default setting, or without a device, the service polls or misses the
  arrival: default-setting, no-device.
- A device that is there but not ready is given up for good: adapter-late, open-fails,
  no-device-notice; of several devices one is picked: two-devices.
- A handle, notice, registry key or WLAN buffer leaks: SetServiceStatus assertion at the
  end and the leak checker, every case.
- The program is run by hand and does not end: started-by-hand.

Not shown here: that Windows' own calls behave as substituted (service account, profile
access, key encryption, device notices) and that the driver accepts the answer.
centauri-native shows the driver's side of the control interface.
"""
import argparse, concurrent.futures, hashlib, json, subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DRIVER = ROOT / 'drivers/AppleCentauriWifi'
CASES = '''saved-network encrypted-key cannot-decrypt hex-key no-derived-key saved-late never-saved
no-usable-profile damaged-profile first-of-two wlan-service-late other-network-next answer-too-late
bad-question-length bad-question-version empty-question stop-while-waiting stop-while-looking shutdown
remove-while-waiting remove-while-looking removal-refused surprise-removal default-setting no-device
adapter-late open-fails no-device-notice two-devices started-by-hand'''.split()
SHIMS = ['windows.h', 'winioctl.h', 'initguid.h', 'wlanapi.h', 'cfgmgr32.h', 'objbase.h', 'wincrypt.h', 'bcrypt.h']


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--out', type=Path, required=True)
    p.add_argument('--sanitize', default='address,undefined', help='also useful: thread')
    args = p.parse_args()
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    include = out / 'include'
    include.mkdir()
    header = ROOT / 'tests/e2e/centauri-helper-host.h'
    fixture = ROOT / 'tests/e2e/centauri-helper-host.c'
    for name in SHIMS:
        (include / name).write_text(f'#include "{header}"\n')
    sources = [DRIVER / 'CentauriWifiHelper.c', DRIVER / 'CentauriWifiProfile.c', fixture]
    replay = out / 'helper-replay'
    # -fno-builtin: clang would turn a loop over 16-bit characters into the host's wcslen.
    command = ['clang', '-std=c17', '-D_GNU_SOURCE', '-fshort-wchar', '-fno-builtin', '-pthread', '-Wall', '-Wextra', '-Werror', '-g', '-O1',
               f'-fsanitize={args.sanitize}', '-fno-sanitize-recover=all', '-I', str(include),
               *map(str, sources), '-o', str(replay)]
    r = subprocess.run(command, capture_output=True, text=True)
    (out / 'compile.log').write_text(r.stdout + r.stderr)
    if r.returncode:
        raise SystemExit(r.stderr)

    def play(name):
        r = subprocess.run([str(replay), name], capture_output=True, text=True, timeout=60)
        (out / f'{name}.log').write_text(r.stdout + r.stderr)
        return name, r

    # The cases mostly wait for the service's own timeouts, so they run side by side.
    with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
        done = list(pool.map(play, CASES))
    failed = [f'{name}: {(r.stderr or r.stdout or "no output").strip()[:400]}' for name, r in done
              if r.returncode or r.stderr or not r.stdout.startswith('RESULT ')]
    if failed:
        raise SystemExit('\n'.join(failed) + f'\nlogs: {out}')
    rows = [{'case': name, **{k: int(v) if v.isdigit() else v for k, v in
                              (item.split('=', 1) for item in r.stdout.split()[1:])}} for name, r in done]
    files = sources + [DRIVER / 'CentauriWifiProfile.h', DRIVER / 'CentauriWifiIoctl.h', header, Path(__file__).resolve()]
    result = {'result': 'passed', 'hardware_accessed': False,
              'scope': 'production CentauriWifiHelper.c and CentauriWifiProfile.c through CentauriWifiHelperEntry; '
                       'Windows, the driver and the profiles substituted, no Windows runtime claim',
              'command': command, 'executable_sha256': sha(replay),
              'sources': {str(x.relative_to(ROOT)): sha(x) for x in files}, 'cases': rows}
    (out / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    print(json.dumps({'result': 'passed', 'cases': len(rows), 'receipt': str(out / 'result.json')}))


if __name__ == '__main__':
    main()
