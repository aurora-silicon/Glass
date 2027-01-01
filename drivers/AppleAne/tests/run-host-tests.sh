#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Runs the engine's real idle power-off code against a fake engine, and the real
# fence code against a model of the Windows scheduler. The functions are cut out
# of AppleAne.c and AppleAneMcdm.c: those files need the WDK, they do not.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-ane-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

# Copy one function (NAME [FILE]): its name starts a line, the return type is the line above.
cut_fn() {
    awk -v name="$1" '
        !on && index($0, name "(") == 1 { buf = prev "\n"; on = 1 }
        on == 1 { buf = buf $0 "\n"
                  if ($0 ~ /;$/) { on = 0; next }
                  if ($0 ~ /^\{/) on = 2
                  next }
        on == 2 { buf = buf $0 "\n"; if ($0 ~ /^\}/) { printf "%s\n", buf; found = 1; exit } }
        { prev = $0 }
        END { exit !found }' "$root/${2:-AppleAne.c}" || { echo "$1 not found" >&2; exit 1; }
}

{
    cut_fn AneIdleStartLocked
    cut_fn AneIdleTimeout
    cut_fn AneIdlePowerOffLocked
    cut_fn AneWakeLocked
} > "$out/idle.inc"

"${CC:-cc}" -std=gnu11 -Wall -Wextra -Werror -I"$out" \
    "$root/tests/AppleAneIdleTests.c" -o "$out/Idle"
"$out/Idle"

for f in AneSyncNotifyCallback AneMcdmNotify AneMcdmNotifyPreempted AneMcdmFinishWork \
         AneMcdmAbortWork AneMcdmBeginStop AneMcdmQueueWork AneMcdmWorkerThread \
         AneDdiPreemptCommand AneDdiQueryCurrentFence AneDdiResetEngine \
         AneDdiResetFromTimeout; do
    cut_fn $f AppleAneMcdm.c
done > "$out/fence.inc"

"${CC:-cc}" -std=gnu11 -Wall -Wextra -Werror -I"$out" \
    "$root/tests/AppleAneFenceTests.c" -o "$out/Fence"
"$out/Fence"

{
    cut_fn AneLookupProfileBySoc
    cut_fn AneHwConfigureFromResourcesEx
} > "$out/profile.inc"

"${CC:-cc}" -std=gnu11 -Wall -Wextra -Werror -I"$out" \
    -I"$root" -I"$root/../../common/adt" \
    "$root/tests/AppleAneProfileTests.c" -o "$out/Profile"
"$out/Profile"
