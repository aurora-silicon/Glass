#!/bin/sh
# SPDX-License-Identifier: MIT

set -eu

repo_root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
failed=0
count=0

run_suite() {
    driver=$1
    runner=$2
    test_script=$3
    count=$((count + 1))

    printf '%-20s ' "$driver"
    if "$runner" "$test_script"; then
        printf 'PASS\n'
    else
        printf 'FAIL\n'
        failed=$((failed + 1))
    fi
}

for test_script in \
    "$repo_root"/apps/*/tests/run-host-tests.sh \
    "$repo_root"/common/*/tests/run-host-tests.sh \
    "$repo_root"/drivers/Apple*/tests/run-host-tests.sh \
    "$repo_root"/drivers/AuroraUasp/tests/run-host-tests.sh
do
    [ -f "$test_script" ] || continue
    case "$test_script" in
        "$repo_root"/apps/*)
            driver=${test_script#"$repo_root"/}
            driver=${driver%/tests/run-host-tests.sh}
            ;;
        "$repo_root"/common/*)
            driver=common/${test_script#"$repo_root"/common/}
            driver=${driver%/tests/run-host-tests.sh}
            ;;
        *)
            driver=${test_script#"$repo_root"/drivers/}
            driver=${driver%%/*}
            ;;
    esac
    run_suite "$driver" sh "$test_script"
done

if [ -f "$repo_root/drivers/AppleWifiCommon/tests/run-host.sh" ]; then
    run_suite AppleWifiCommon bash "$repo_root/drivers/AppleWifiCommon/tests/run-host.sh"
fi

printf 'platform host tests: %s run, %s failed\n' "$count" "$failed"
test "$failed" -eq 0
