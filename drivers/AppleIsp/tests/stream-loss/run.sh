#!/bin/sh
# SPDX-License-Identifier: MIT
#
# run.sh OUT: the driver's own frame loop, pin states and restart against a
# model of the camera firmware that dies in the middle of a stream.
# AppleIspStream.c and AppleIspDirect.c are compiled as they are.  From the files
# that need the real WDK the functions under test are cut out.
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$here/../.." && pwd)
out=$1

# Copy one function: from the line that names it to the closing brace.
cut_fn() {
    awk -v name="$2" '
        !on && $0 ~ "^(static )?(VOID|NTSTATUS|BOOLEAN) " name "\\(" { buf = ""; on = 1 }
        on == 1 { buf = buf $0 "\n"
                  if ($0 ~ /;$/ && buf !~ /\{/) { on = 0; next }
                  if ($0 ~ /^\{/) on = 2
                  next }
        on == 2 { buf = buf $0 "\n"; if ($0 ~ /^\}/) { printf "%s\n", buf; found = 1; exit } }
        END { exit !found }' "$root/$1" || { echo "$2 not found in $1" >&2; exit 1; }
}

{
    for f in AppleIspAdvancePhase AppleIspRecordFailure AppleIspDelayMs; do
        cut_fn AppleIspHw.c $f
    done
    for f in AppleIspAneMlvnrUsable AppleIspAneStreamStarted AppleIspAneStreamFailed \
        AppleIspAneFirmwareFailed AppleIspAneGetSurface; do
        cut_fn AppleIspAne.c $f
    done
    grep '^#define T8142_' "$root/AppleIspT8142.c"
    awk '/^static const ULONG g_T8142SubDomains\[\]/, /^};/' "$root/AppleIspT8142.c"
    for f in AppleIspT8142WdtKick AppleIspT8142Teardown; do
        cut_fn AppleIspT8142.c $f
    done
    for f in AppleIspStreamHalt AppleIspPinPrepare AppleIspDirectPinRun \
        AppleIspPinSetDeviceState AppleIspTeardownRuntime AppleIspStartRuntime; do
        cut_fn AppleIsp.c $f
    done
} > "$out/stream_loss.inc"
# When a configuration starts the firmware anew: the condition itself.
awk '/^    if \(Device->Direct.NeedColdRestart \|\|/ { on = 1 }
     on && /^    }/ { print "    }"; found = 1; exit }
     on { print }
     END { exit !found }' "$root/AppleIspT8142.c" > "$out/cold_restart.inc"

build() {
    name=$1; shift
    # shellcheck disable=SC2086
    "$@" -std=gnu11 -D_GNU_SOURCE -O1 -g -Wall -Wextra -Wno-unknown-pragmas -Wno-multichar \
        -Wno-unused-parameter -Wno-unused-function -I"$out" -I"$here/shim" -I"$root" \
        -I"$root/../../common/adt" -I"$root/../../common/ane" \
        "$here/StreamLossTests.c" "$root/AppleIspStream.c" "$root/AppleIspDirect.c" \
        "$root/AppleIspCore.c" "$root/AppleIspCmdCore.c" "$root/AppleIspIpcCore.c" \
        "$root/AppleIspIovaCore.c" "$root/AppleIspStreamCore.c" \
        "$root/../AppleDart/AppleDartCore.c" -lpthread -o "$out/$name"
}

# Every part has its own seeds; they run side by side.
parts=
run() {
    log=$out/$1-$2.log
    "$out/$1" "$2" "$3" > "$log" 2>&1 &
    parts="$parts $!:$log"
}
build StreamLoss "${CC:-cc}" &
built=$!
if command -v clang > /dev/null 2>&1; then
    build StreamLoss-sanitize clang -fsanitize=address,undefined \
        -fno-sanitize-recover=undefined
    run StreamLoss-sanitize 1 15
    run StreamLoss-sanitize 16 30
fi
wait "$built"
run StreamLoss 31 50
run StreamLoss 51 70
bad=0
for part in $parts; do
    wait "${part%%:*}" || bad=1
    cat "${part#*:}"
done
exit "$bad"
