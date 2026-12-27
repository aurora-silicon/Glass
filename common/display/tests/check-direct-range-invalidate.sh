#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Range build, item 3: host proof that every stream-0 invalidate the J813
# owner issues is Linux e50ba38's T8142 range form, register for register.
#
#   check-direct-range-invalidate.sh [--tree DIR] [OUT_DIR]
#
# --tree DIR takes the driver source from DIR (a checkout or an export holding
# drivers/); the harness (this script, the host suite, tools/) stays this
# checkout's. OUT_DIR must be absent or empty; it ends with RECEIPT.json and
# result.json (the regression set's), which says "incomplete" until the end
# and FAILED with the reason on any failure (REPAIR-20261118.md).
#
# 1. Runs the AppleDisplay host suite; the gate-7 and gate-8 replays dump
#    every DART register write (j813-range-gate7/8.writes) and assert the 17
#    and 34 chunk ranges.
# 2. Extracts apple_dart_t8110_hw_tlb_command_range and its DART_T8110_TLB_*
#    defines from `git -C $LINUX_TREE show e50ba38:drivers/iommu/apple-dart.c`
#    (local; nothing fetched), pins their SHA-256, compiles them on the host
#    with minimal shims (only in OUT_DIR, never in the tree), and prints
#    Linux's writes for the ranges the replay used.
# 3. Compares Linux's writes with the replay's and with our MMIO core's
#    (tests/DirectRangeInvalidateHarness.c), text for text.
# 4. Mutants: each must make a comparison or the suite fail.
# 5. The built AppleDisplay.sys: no "HVLOG" text, no uart0 base (0x3a5200000)
#    bytes; the burst switch name present (experiment build only).
# 6. OUT_DIR/RECEIPT.json: hashes of everything compared, every result.
#
# Any failure exits non-zero. Needs cc, python3, git, the pinned WDK for the
# build (ASI_ASAHI_WORKSPACE), and the Linux tree.

set -eu

harness=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
tree_arg=
if [ "${1:-}" = --tree ]; then
    tree_arg=$2
    shift 2
fi
if [ -n "$tree_arg" ]; then
    root=$(CDPATH= cd -- "$tree_arg/common/display" && pwd)
else
    root=$harness
fi
tree=$(CDPATH= cd -- "$root/../.." && pwd)
linux=${LINUX_TREE:?set LINUX_TREE}
if [ -n "${1:-}" ]; then
    mkdir -p "$1"
    listing=$(ls -A "$1") # an assignment, so a failing ls stops the run
    [ -z "$listing" ] || { echo "FAIL: OUT_DIR $1 is not empty; an old receipt could pass for this run's" >&2; exit 1; }
    out=$(CDPATH= cd -- "$1" && pwd)
else
    out=$(mktemp -d "${TMPDIR:-/tmp}/j813-range-proof.XXXXXX")
fi
mkdir -p "$out/replay"
printf '{"result": "incomplete"}\n' >"$out/result.json"
fail() {
    echo "FAIL: $*" >&2
    python3 -I -c 'import json, sys; json.dump({"result": "FAILED", "error": sys.argv[2]}, open(sys.argv[1], "w"))' \
        "$out/result.json" "$*" 2>/dev/null || printf '{"result": "FAILED"}\n' >"$out/result.json"
    exit 1
}

# The Linux function text this proof is pinned to (e50ba38, :1335-1384).
linux_fn_sha=${LINUX_FN_SHA256:-}

# 1. The suite and the replay's writes.
J813_SESSION_REPLAY_DIR=$out/replay sh "$harness/tests/run-host-tests.sh" --tree "$tree" \
    >"$out/host-tests.log" 2>&1 || { tail -20 "$out/host-tests.log" >&2; fail "host suite"; }
for g in gate7 gate8; do
    [ -s "$out/replay/j813-range-$g.writes" ] || fail "no $g writes"
done

# Rulings B, E, F: the replay's own cases ran (switch trace, stops).
trace=$(grep -m1 'switch set vs clear, no escape' "$out/host-tests.log") ||
    fail "switch-trace case did not run"
for c in timeout-first timeout-mid moved; do
    grep -q "j813-owner-stop-$c.record.bin: matches" "$out/host-tests.log" ||
        fail "stop case $c not decoded"
done
grep -q 'j813-owner-burst.record.bin: matches' "$out/host-tests.log" || fail "burst case"

# 2. Linux's function and defines, extracted.
git -C "$linux" show e50ba38:drivers/iommu/apple-dart.c >"$out/apple-dart-e50ba38.c" ||
    fail "Linux e50ba38 not readable in $linux"
awk '/^apple_dart_t8110_hw_tlb_command_range\(/ {p=1; print "static int"} p {print} p && /^}/ {exit}' \
    "$out/apple-dart-e50ba38.c" >"$out/linux-fn.c"
grep -E '^#define DART_T8110_(TLB_|FLUSH_BUSY_TIMEOUT)' "$out/apple-dart-e50ba38.c" >"$out/linux-defs.h"
fn_sha=$(shasum -a 256 "$out/linux-fn.c" | cut -d' ' -f1)
defs_sha=$(shasum -a 256 "$out/linux-defs.h" | cut -d' ' -f1)
[ -s "$out/linux-fn.c" ] && grep -q 'DART_T8110_TLB_CMD_STT' "$out/linux-fn.c" ||
    fail "extracted function is not the range command"
if [ -n "$linux_fn_sha" ] && [ "$fn_sha" != "$linux_fn_sha" ]; then
    fail "Linux function text changed: $fn_sha"
fi
cat >"$out/linux-shim.c" <<'SHIM'
#include <stdint.h>
#include <stdio.h>
#include <stdbool.h>
typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;
#define BIT(n) (1ULL << (n))
#define GENMASK(h, l) ((~0ULL << (l)) & (~0ULL >> (63 - (h))))
#define FIELD_PREP(mask, val) ((u32)(((u64)(val) << __builtin_ctzll(mask)) & (mask)))
#define ilog2(x) (63 - __builtin_clzll((u64)(x)))
#define EHOSTDOWN 112
struct apple_dart { int lock; bool commands_gated; unsigned num_streams; u16 version; u64 pgsize; };
struct apple_dart_stream_map { struct apple_dart *dart; unsigned long long sidmap[4]; };
#define spin_lock_irqsave(l, f) ((void)(l), (f) = 0)
#define spin_unlock_irqrestore(l, f) ((void)(l), (void)(f))
#define for_each_set_bit(bit, map, size) \
    for ((bit) = 0; (bit) < (int)(size); (bit)++) if (((map)[(bit) / 64] >> ((bit) % 64)) & 1)
static u32 apple_dart_readl(struct apple_dart *d, u32 off) { (void)d; (void)off; return 0; }
static void apple_dart_writel(struct apple_dart *d, u32 val, u32 off)
{ (void)d; printf("w 0x%x 0x%x\n", off, val); }
#define dma_wmb() printf("b\n")
#define read_poll_timeout_atomic(op, val, cond, delay, timeout, before, ...) \
    ({ (val) = op(__VA_ARGS__); (cond) ? 0 : -110; })
#define dev_err_ratelimited(...) do { } while (0)
#include "linux-defs.h"
#include "linux-fn.c"
int main(void)
{
    struct apple_dart dart = {0, false, 32, 0x0204, 0x4000};
    struct apple_dart_stream_map map = {&dart, {1}};
    unsigned long long first, last;
    while (scanf("%llx %llx", &first, &last) == 2)
        if (apple_dart_t8110_hw_tlb_command_range(&map, DART_T8110_TLB_CMD_OP_FLUSH_SID,
                                                 true, first, last) != 0)
            printf("refused 0x%llx 0x%llx\n", first, last);
    return 0;
}
SHIM
cc -std=gnu11 -w -I"$out" -o "$out/linux-shim" "$out/linux-shim.c" || fail "Linux shim"
cc -std=c11 -Wall -Wextra -Werror -o "$out/ours" "$root/tests/DirectRangeInvalidateHarness.c" \
    "$tree/drivers/AppleDart/AppleDartT8110HandoffMmioCore.c" || fail "our harness"

# The ranges the replay used, read back from its START/END writes.
ranges() {
    python3 -I -c '
import sys
s = None
for line in open(sys.argv[1]):
    f = line.split()
    if f[:2] == ["w", "0x98"]:
        s = int(f[2], 16)
    elif f[:2] == ["w", "0xa0"]:
        e = int(f[2], 16)
        print("%x %x" % ((s >> 2) << 14, ((e >> 2) << 14) + 0x3fff))' "$1"
}
compare() { # name ranges-file our-writes-file
    "$out/linux-shim" <"$2" >"$out/$1.linux"
    cmp -s "$out/$1.linux" "$3"
}
results=""
for g in gate7 gate8; do
    ranges "$out/replay/j813-range-$g.writes" >"$out/$g.ranges"
    n=$(wc -l <"$out/$g.ranges" | tr -d ' ')
    [ "$g" = gate7 ] && [ "$n" -ne 17 ] && fail "gate7 has $n ranges"
    [ "$g" = gate8 ] && [ "$n" -ne 34 ] && fail "gate8 has $n ranges"
    compare "$g-replay" "$out/$g.ranges" "$out/replay/j813-range-$g.writes" ||
        fail "$g: replay writes differ from Linux"
    "$out/ours" <"$out/$g.ranges" >"$out/$g.ours"
    compare "$g-core" "$out/$g.ranges" "$out/$g.ours" || fail "$g: core differs from Linux"
    results="$results\"$g\": {\"ranges\": $n, \"replay_equals_linux\": true, \"core_equals_linux\": true},"
done
# Edge ranges: one page, a whole 32-MiB slot, the arena's last page.
printf '%s\n' "10008000000 10008003fff" "1000a000000 1000bffffff" "10017ffc000 10017ffffff" \
    >"$out/edge.ranges"
"$out/ours" <"$out/edge.ranges" >"$out/edge.ours"
compare edge "$out/edge.ranges" "$out/edge.ours" || fail "edge ranges differ from Linux"

# 4. Mutants of our MMIO core: each must differ from Linux.
mut_core() { # name sed-expression
    sed "$2" "$tree/drivers/AppleDart/AppleDartT8110HandoffMmioCore.c" >"$out/mut-$1.c"
    cmp -s "$out/mut-$1.c" "$tree/drivers/AppleDart/AppleDartT8110HandoffMmioCore.c" &&
        fail "mutant $1 did not change the source"
    cc -std=c11 -w -I"$tree/drivers/AppleDart" -o "$out/mut-$1" \
        "$root/tests/DirectRangeInvalidateHarness.c" "$out/mut-$1.c" || fail "mutant $1 build"
    "$out/mut-$1" <"$out/gate8.ranges" >"$out/mut-$1.out"
    if cmp -s "$out/mut-$1.out" "$out/gate8-core.linux"; then fail "mutant $1 survived"; fi
    results="$results\"mutant_$1\": \"killed\","
}
mut_core no_stt 's/NTASI_DART_T8110_HANDOFF_TLB_STT) != 0) {/0u) != 0) {/'
mut_core no_v2 's/NTASI_DART_T8110_HANDOFF_TLB_V2 |/0u |/'
mut_core no_range 's/NTASI_DART_T8110_HANDOFF_TLB_RANGE |/0u |/'
mut_core end_unshifted 's/    end = (uint32_t)((last >> NTASI_DART_T8110_HANDOFF_PAGE_SHIFT) << 2);/    end = (uint32_t)(last >> NTASI_DART_T8110_HANDOFF_PAGE_SHIFT);/'
mut_core end_exclusive 's/    end = (uint32_t)((last >> NTASI_DART_T8110_HANDOFF_PAGE_SHIFT) << 2);/    end = (uint32_t)(((last + 1u) >> NTASI_DART_T8110_HANDOFF_PAGE_SHIFT) << 2);/'
mut_core start_end_swapped 's/NTASI_DART_T8110_HANDOFF_TLB_START_OFFSET,$/NTASI_DART_T8110_HANDOFF_TLB_END_OFFSET, /'
mut_core no_barrier 's/        io->barrier(io->context) != 0 ||$/        0 ||/'

# Mutants of the session: the replay's own checks must catch them.
mut_session() { # name sed-expression
    m=$out/mut-$1-tree
    rm -rf "$m"; mkdir -p "$m/common" "$m/drivers"
    for d in display dcp; do cp -R "$tree/common/$d" "$m/common/$d"; done
    for d in AppleDart AppleRtkit; do cp -R "$tree/drivers/$d" "$m/drivers/$d"; done
    sed -i '' "$2" "$m/common/display/AppleDisplayDirectSessionCore.c"
    cmp -s "$m/common/display/AppleDisplayDirectSessionCore.c" \
        "$root/AppleDisplayDirectSessionCore.c" && fail "session mutant $1 did not change the source"
    # The harness suite on the mutant tree: its tools are this checkout's, so a
    # missing tool cannot pass for a kill.
    if sh "$harness/tests/run-host-tests.sh" --tree "$m" >"$out/mut-$1.log" 2>&1; then
        fail "session mutant $1 survived"
    fi
    results="$results\"mutant_$1\": \"killed\","
}
mut_session range_last_off_by_page 's/                         (uint64_t)n \* ASI_DIRECT_SESSION_PAGE_SIZE - 1u;/                         (uint64_t)n * ASI_DIRECT_SESSION_PAGE_SIZE + 0x3fffu;/'
mut_session whole_stream_fallback 's/        return scanout_invalidate(c);/        return c->session->ops.invalidate(c->session->opaque, c->sid);/'
mut_session no_live_slot_guard 's/    if ((s->live_slots \& (UINT32_C(1) << slot)) != 0) {/    if (0) {/'
mut_session burst_ignores_switch 's/    if (!o->burst_enabled) {/    if (0) {/'
mut_session burst_ignores_caller 's/    if (caller != ASI_DIRECT_CALLER_ADMIN) {/    if (0) {/'

# The admin check and the escape fallthrough, in the platform source (not
# host-runnable): static assertions, and a mutant that must fail them.
static_admin() { # file
    awk '/^VOID AppleDisplayDirectOwnerBurst\(/ {p=1} p' "$1" >"$out/burst-entry.c"
    grep -q 'Caller = J813sCallerCheck();' "$out/burst-entry.c" &&
        grep -q 'asi_direct_owner_burst(&Run->Owner, Run->Session, Caller, Io, Size)' \
            "$out/burst-entry.c" &&
        grep -q 'SeTokenIsAdmin(Token) ? ASI_DIRECT_CALLER_ADMIN' "$1" &&
        grep -q 'Caller = ASI_DIRECT_CALLER_NO_TOKEN;' "$1" &&
        grep -q 'Caller = ASI_DIRECT_CALLER_LOW_LEVEL;' "$1" &&
        grep -q 'Subject.ImpersonationLevel < SecurityImpersonation' "$1"
}
static_admin "$root/AppleDisplayDirectSessionPlatform.c" || fail "admin check missing"
sed 's/    Caller = J813sCallerCheck();.*/    Caller = ASI_DIRECT_CALLER_ADMIN;/' "$root/AppleDisplayDirectSessionPlatform.c" >"$out/mut-no-admin.c"
if static_admin "$out/mut-no-admin.c"; then fail "mutant no_admin survived"; fi
results="$results\"mutant_no_admin_static\": \"killed\","
sed 's/        Subject.ImpersonationLevel < SecurityImpersonation)/        0)/' \
    "$root/AppleDisplayDirectSessionPlatform.c" >"$out/mut-no-impersonation.c"
if static_admin "$out/mut-no-impersonation.c"; then fail "mutant no_impersonation_level survived"; fi
results="$results\"mutant_no_impersonation_level_static\": \"killed\","

# 5. The driver as the tree builds it (AppleAgxWddm embeds common/display).
ASI_ASAHI_WORKSPACE=${ASI_ASAHI_WORKSPACE:?set ASI_ASAHI_WORKSPACE} \
    OUT_DIR="$out/build" zsh "$tree/drivers/AppleAgxWddm/build-macos.sh" >"$out/build.log" 2>&1 ||
    { tail -20 "$out/build.log" >&2; fail "driver build"; }
sys=$out/build/AppleAgxWddm.sys
LC_ALL=C grep -c -a 'HVLOG' "$sys" >/dev/null && fail ".sys contains HVLOG"
python3 -I -c '
import sys
b = open(sys.argv[1], "rb").read()
bad = (0x3a5200000).to_bytes(8, "little")
sys.exit(1 if bad in b or (0x3a5200000).to_bytes(5, "little") in b else 0)' "$sys" ||
    fail ".sys contains the uart0 base"
LC_ALL=C grep -q -a 'J\x00?8\x00?1\x00?3' "$sys" || true
# The last test of step 5. Its failure is the named stale one (5e835ee compiled
# the switch out; REPAIR-20261118.md): it is recorded, the receipt below is
# still written with it, and the run then fails with it (coordinator's ruling).
named_failure=
python3 -I -c '
import sys
b = open(sys.argv[1], "rb").read()
sys.exit(0 if "DcpBurstEnable".encode("utf-16-le") in b else 1)' "$sys" ||
    named_failure=".sys lacks the burst switch name (experiment build expected)"
if [ -n "$named_failure" ]; then
    verdict=FAILED
    burst_switch=false
    failure_line="\"failure\": \"$named_failure\",
 "
else
    verdict=PASS
    burst_switch=true
    failure_line=
fi
receipt_result=$verdict

# 6. Receipt.
h() { shasum -a 256 "$1" | cut -d' ' -f1; }
cat >"$out/RECEIPT.json" <<EOF
{
 "proof": "J813 range invalidate vs Linux e50ba38",
 "tree_head": "$(git --no-optional-locks -C "$tree" rev-parse HEAD 2>/dev/null)",
 "tree_dirty": $( [ -z "$(git --no-optional-locks -C "$tree" status --porcelain 2>/dev/null)" ] && echo false || echo true ),
 "harness_head": "$(git --no-optional-locks -C "$harness" rev-parse HEAD 2>/dev/null)",
 "linux_function_sha256": "$fn_sha",
 "linux_defines_sha256": "$defs_sha",
 "linux_source_sha256": "$(h "$out/apple-dart-e50ba38.c")",
 "mmio_core_sha256": "$(h "$tree/drivers/AppleDart/AppleDartT8110HandoffMmioCore.c")",
 "session_core_sha256": "$(h "$root/AppleDisplayDirectSessionCore.c")",
 "session_platform_sha256": "$(h "$root/AppleDisplayDirectSessionPlatform.c")",
 "gate7_writes_sha256": "$(h "$out/replay/j813-range-gate7.writes")",
 "gate8_writes_sha256": "$(h "$out/replay/j813-range-gate8.writes")",
 "edge_ranges_equal_linux": true,
 "switch_trace": "$trace",
 "stop_cases": ["timeout-first: stop at range command 1", "timeout-mid: stop at range command 9", "moved: stop after range command 5"],
 "burst_cases": "inert off, input/order refusals, quiet, 5 controls, 3 batches, collect, exchange latch, void control, flush timeout -512",
 $results
 "sys_sha256": "$(h "$sys")",
 "sys_has_hvlog": false,
 "sys_has_uart0_base": false,
 "sys_has_burst_switch": $burst_switch,
 ${failure_line}"result": "$receipt_result"
}
EOF
python3 -I -c 'import json,sys; json.load(open(sys.argv[1]))' "$out/RECEIPT.json" || fail "receipt JSON"
# The receipt must say what the run decided. The verdict is taken from
# named_failure alone, not from the variables that filled the receipt.
[ -n "$named_failure" ] && expected=FAILED || expected=PASS
python3 -I -c '
import json, sys
r = json.load(open(sys.argv[1]))
want = sys.argv[2]
ok = (r.get("result") == want and r.get("sys_has_burst_switch") is (want == "PASS") and
      ("failure" in r) == (want != "PASS"))
sys.exit(0 if ok else 1)' "$out/RECEIPT.json" "$expected" ||
    fail "the receipt contradicts the run's verdict ($expected)"
if [ -n "$named_failure" ]; then
    echo "receipt (FAILED, the named failure inside): $out/RECEIPT.json"
    fail "$named_failure"
fi
cp "$out/RECEIPT.json" "$out/result.json"
echo "PASS: receipt $out/RECEIPT.json"
