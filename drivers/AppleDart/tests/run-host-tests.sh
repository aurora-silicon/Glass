#!/bin/sh
# SPDX-License-Identifier: MIT

set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/apple-dart-tests.XXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

build_and_run() {
    compiler=$1
    name=$2
    source=$3
    test_source=$4
    shift 4

    "$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        "$@" "$root/$source" "$root/tests/$test_source" \
        -o "$out/$name"
    "$out/$name"
}

compiler=${CC:-cc}
build_and_run "$compiler" dart AppleDartCore.c AppleDartCoreTests.c
build_and_run "$compiler" dart-x1n1 AppleDartX1n1Core.c AppleDartX1n1CoreTests.c
build_and_run "$compiler" sart AppleSartCore.c AppleSartCoreTests.c
"$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
    "$root/AppleSartCore.c" "$root/AppleSartRuntimeCore.c" \
    "$root/tests/AppleSartRuntimeCoreTests.c" -o "$out/sart-runtime"
"$out/sart-runtime"
"$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
    "$root/AppleDartCore.c" "$root/AppleDartRuntimeCore.c" \
    "$root/tests/AppleDartRuntimeCoreTests.c" -o "$out/dart-runtime"
"$out/dart-runtime"
"$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
    "$root/AppleDartCore.c" "$root/AppleDartMultiCore.c" \
    "$root/tests/AppleDartMultiCoreTests.c" -o "$out/dart-multi"
"$out/dart-multi"
"$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
    "$root/AppleDartWirelessCore.c" \
    "$root/tests/AppleDartWirelessCoreTests.c" -o "$out/dart-wireless"
"$out/dart-wireless"
"$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
    "$root/AppleDartT8110DomainCore.c" \
    "$root/tests/AppleDartT8110DomainCoreTests.c" \
    -o "$out/dart-t8110-domain"
"$out/dart-t8110-domain"
"$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
    "$root/AppleDartWirelessHandoffCore.c" \
    "$root/tests/AppleDartWirelessHandoffCoreTests.c" \
    -o "$out/dart-wireless-handoff"
"$out/dart-wireless-handoff"
"$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
    "$root/AppleDartCore.c" "$root/AppleDartHandoffCore.c" \
    "$root/tests/AppleDartHandoffAdoptTests.c" \
    -o "$out/dart-handoff-adopt"
"$out/dart-handoff-adopt"
"$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
    "$root/AppleDartAcpiDiscoveryCore.c" \
    "$root/tests/AppleDartAcpiDiscoveryCoreTests.c" \
    -o "$out/dart-acpi-discovery"
"$out/dart-acpi-discovery"

"$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
    "$root/AppleDartCore.c" "$root/AppleDartWirelessCore.c" \
    "$root/AppleDartClientTableCore.c" \
    "$root/../AppleBcmCommon/AppleDartClientAbi.c" \
    "$root/tests/AppleDartClientAbiTests.c" \
    -o "$out/dart-client-abi"
"$out/dart-client-abi"

# Header-only: the REG_BINARY start-telemetry ABI. No driver source is linked
# because the record has no behaviour -- what is under test is its layout and
# whether it can express the failure modes it exists to separate.
"$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
    "$root/tests/AppleDartTelemetryTests.c" \
    -o "$out/dart-telemetry"
"$out/dart-telemetry"

"$compiler" -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
    "$root/tests/AppleDartAdtDiscoveryTests.c" \
    -o "$out/dart-adt-discovery"
"$out/dart-adt-discovery"

if command -v clang >/dev/null 2>&1; then
    build_and_run clang dart-x1n1-sanitize AppleDartX1n1Core.c AppleDartX1n1CoreTests.c \
        -fsanitize=address,undefined
    build_and_run clang dart-sanitize AppleDartCore.c AppleDartCoreTests.c \
        -fsanitize=address,undefined
    build_and_run clang sart-sanitize AppleSartCore.c AppleSartCoreTests.c \
        -fsanitize=address,undefined
    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined \
        "$root/AppleSartCore.c" "$root/AppleSartRuntimeCore.c" \
        "$root/tests/AppleSartRuntimeCoreTests.c" \
        -o "$out/sart-runtime-sanitize"
    "$out/sart-runtime-sanitize"
    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined \
        "$root/AppleDartCore.c" "$root/AppleDartRuntimeCore.c" \
        "$root/tests/AppleDartRuntimeCoreTests.c" \
        -o "$out/dart-runtime-sanitize"
    "$out/dart-runtime-sanitize"
    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined \
        "$root/AppleDartCore.c" "$root/AppleDartMultiCore.c" \
        "$root/tests/AppleDartMultiCoreTests.c" \
        -o "$out/dart-multi-sanitize"
    "$out/dart-multi-sanitize"
    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined \
        "$root/AppleDartWirelessCore.c" \
        "$root/tests/AppleDartWirelessCoreTests.c" \
        -o "$out/dart-wireless-sanitize"
    "$out/dart-wireless-sanitize"
    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined \
        "$root/AppleDartT8110DomainCore.c" \
        "$root/tests/AppleDartT8110DomainCoreTests.c" \
        -o "$out/dart-t8110-domain-sanitize"
    "$out/dart-t8110-domain-sanitize"
    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined \
        "$root/AppleDartWirelessHandoffCore.c" \
        "$root/tests/AppleDartWirelessHandoffCoreTests.c" \
        -o "$out/dart-wireless-handoff-sanitize"
    "$out/dart-wireless-handoff-sanitize"
    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined \
        "$root/AppleDartCore.c" "$root/AppleDartHandoffCore.c" \
        "$root/tests/AppleDartHandoffAdoptTests.c" \
        -o "$out/dart-handoff-adopt-sanitize"
    "$out/dart-handoff-adopt-sanitize"
    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined \
        "$root/AppleDartAcpiDiscoveryCore.c" \
        "$root/tests/AppleDartAcpiDiscoveryCoreTests.c" \
        -o "$out/dart-acpi-discovery-sanitize"
    "$out/dart-acpi-discovery-sanitize"
    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined \
        "$root/AppleDartCore.c" "$root/AppleDartWirelessCore.c" \
        "$root/AppleDartClientTableCore.c" \
        "$root/../AppleBcmCommon/AppleDartClientAbi.c" \
        "$root/tests/AppleDartClientAbiTests.c" \
        -o "$out/dart-client-abi-sanitize"
    "$out/dart-client-abi-sanitize"
    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined \
        "$root/tests/AppleDartTelemetryTests.c" \
        -o "$out/dart-telemetry-sanitize"
    "$out/dart-telemetry-sanitize"
    clang -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror \
        -fsanitize=address,undefined \
        "$root/tests/AppleDartAdtDiscoveryTests.c" \
        -o "$out/dart-adt-discovery-sanitize"
    "$out/dart-adt-discovery-sanitize"
fi
