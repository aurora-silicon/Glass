#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run the production Bluetooth driver on this host. No radio or Windows driver runtime.

hci.c calls the packet rules. looks.c runs the whole driver, AppleCentauriBluetooth.c, in
virtual time against a model of the radio's rings, of the stack and of Windows' two kinds of
timer; driver-host.h stands in for the WDK. The model cannot show how the real firmware acts
when its event ring is full, or how long a look takes.

Failure model, one group of checks in hci.c per line:
- A stack command that is malformed, or one of the firmware's own forms, is sent: valid, size, private.
- Create Connection is not extended, writes past its 18 bytes, or overlaps another one, or its
  status is returned under the firmware's opcode so the stack waits for ever: create*.
- An extended link is reported with a type the stack rejects, or is not tracked, so data or voice
  for it is refused; a failed or closed link stays tracked: link*, disconnect*, request*, le-link.
- Voice setup on an extended link uses the standard form, keeps reserved packet bits, or touches
  an ordinary link: sync*, accept*.
- A scan uses the firmware's duplicate filter or accept list and reports nothing: duplicates, accept-list.
- The stack is told of buffers longer than a ring slot, or of commands the firmware refuses:
  buffers*, le-buffers, enhanced-sync.
- A malformed frame is delivered, or a good one with trailing firmware records dropped: event, acl*,
  sco-length, sco-records.
- Voice data goes to or comes from a link that is not the current voice link (failed, ACL, closed,
  reset, another handle), or a voice packet with status flags or a wrong length is sent: sco-*.
- The voice queue loses or splits packets, overruns its slots, or blocks receive when full: queue-*.
- A scan report is taken for traffic or the other way round, the wrong wait follows, or a link is
  counted twice, or stays counted after it closed: scan-report*, delay-*, links-up*.

Failure model of looks.c:
- Nothing happens and the rings are looked at hundreds of times a second, also because of an
  endless scan, the firmware's log on ring 12, broken frames, a link that is gone, or a display that
  is off: *-rate, idle-again, light-again.
- The firmware's log or broken frames are not taken off the ring or not counted: debug-whole,
  broken-counted.
- The looking ends for good, with the display off, or after a standby or a new start: *-goes-on,
  standby-back, warm-back.
- It is so rare that reports are lost or wait long, or the ring stays full: scan-*, crowd-*, flood-*.
- A command's answer, a mouse's first movement or a voice packet waits for the slow look:
  reply-wait, linked-*, moving-*, voice-*.
- It goes on in a standby, after a stop or after a fault, or recovery is asked for twice:
  standby-quiet, stop, timer-after-stop, fault-once.
- A radio that keeps failing gets round the bus's restart limit by asking after a wake-up, one that
  never worked uses it up, or a healthy one is counted for a hibernation: wake-fault,
  wake-never-worked, wake-healthy.
- What was copied out of the rings is left in the driver's memory, or the counters are wrong:
  wiped, counters, links, reset-links.
"""
import argparse, subprocess, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
DRIVER = ROOT / 'drivers/AppleCentauriBluetooth'


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--out', type=Path, required=True)
    p.add_argument('--cc', default='cc')
    p.add_argument('--sanitize', action='store_true')
    a = p.parse_args()
    out = a.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    warn = ['-O1', '-g', '-Wall', '-Wextra', '-Werror']
    if a.sanitize:
        warn += ['-fsanitize=undefined,bounds', '-fsanitize-trap=all']
    here = Path(__file__).parent
    include = out / 'include'
    include.mkdir()
    for header in ('ntddk', 'wdf', 'bthxddi', 'bcrypt'):
        (include / f'{header}.h').write_text('#include "driver-host.h"\n')
    builds = {
        'hci': ['-std=c11', '-Wconversion', '-Wno-sign-conversion'],
        'looks': ['-std=gnu11', '-fshort-wchar', '-fms-extensions', '-Wno-multichar', '-I', str(include), '-I', str(here)],
    }
    failed = 0
    for name, flags in builds.items():
        exe = out / f'{name}.exe'
        subprocess.run([a.cc, *warn, *flags, '-I', str(DRIVER), str(here / f'{name}.c'),
                        str(DRIVER / 'CentauriBluetoothHci.c'), '-o', str(exe)], check=True)
        failed |= subprocess.run([str(exe)]).returncode != 0
    return int(failed)


if __name__ == '__main__':
    sys.exit(main())
