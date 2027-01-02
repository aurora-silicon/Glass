#!/bin/zsh
# SPDX-License-Identifier: MIT
set -euo pipefail

script_dir=${0:A:h}
project_dir=${AURORA_REPO_ROOT:-${script_dir:h:h:h}}
deps_root=${AURORA_ASAHI_WORKSPACE:?set AURORA_ASAHI_WORKSPACE to the toolchain workspace}
wdk=${WDK_ROOT:-$deps_root/build/deps/wdk-arm64-26100.6584/package/c}
sdk=${SDK_ROOT:-$deps_root/build/deps/windows-sdk-cpp-26100.6584/package/c}
out=${OUT_DIR:-$project_dir/build/qemu-aic2/package}
src=$project_dir/drivers/AicHal
aic=$project_dir/drivers/AppleAic
clang_compiler=${CLANG_COMPILER:-/usr/bin/clang}
linker=${LINKER:-/opt/homebrew/bin/lld-link}
shim=$project_dir/build/qemu-aic2/wdk-clang-include
enable_breakpoint_tracing=${NTASI_ENABLE_BREAKPOINT_TRACING:-0}
enable_aic_diagnostics=${NTASI_AIC_DIAGNOSTICS:-0}
# Default to the real-hardware flavour.  Defaulting this to 1 silently built a
# HAL whose HalRequestIpi stores to AIC2 MMIO +0x104 (the QEMU model's doorbell)
# instead of writing the Apple Fast-IPI system registers.  On T6020 that offset
# is dead, so every cross-processor IPI became a no-op that still returned
# STATUS_SUCCESS, hanging the Windows SMP rendezvous in KeIpiGenericCall.
enable_qemu_mmio_tracing=${NTASI_ENABLE_QEMU_MMIO_TRACING:-0}
# Swapping the Fast-IPI mechanism for the emulator doorbell is a *machine*
# property, not a tracing property.  Keep it on its own switch so turning trace
# output on can never again disable real cross-processor interrupts.  Defaults
# to the tracing flag purely so existing QEMU invocations keep working.
enable_qemu_ipi_doorbell=${NTASI_ENABLE_QEMU_IPI_DOORBELL:-$enable_qemu_mmio_tracing}
# J414s' validated baseline reports MaxClusterSize=0. Windows' clustered model
# cannot represent the full 4+3+3 processor set in one target, whereas the HAL
# resolves flat/physical targets through the measured compact-MPIDR table.
enable_flat_interrupt_targeting=${NTASI_AIC_FLAT_INTERRUPT_TARGETING:-1}

case $enable_flat_interrupt_targeting in
    0|1) ;;
    *) print -u2 'NTASI_AIC_FLAT_INTERRUPT_TARGETING must be 0 or 1'; exit 2 ;;
esac

case $enable_breakpoint_tracing in
    0|1) ;;
    *) print -u2 'NTASI_ENABLE_BREAKPOINT_TRACING must be 0 or 1'; exit 2 ;;
esac
case $enable_aic_diagnostics in
    0|1) ;;
    *) print -u2 'NTASI_AIC_DIAGNOSTICS must be 0 or 1'; exit 2 ;;
esac
case $enable_qemu_mmio_tracing in
    0|1) ;;
    *) print -u2 'NTASI_ENABLE_QEMU_MMIO_TRACING must be 0 or 1'; exit 2 ;;
esac
case $enable_qemu_ipi_doorbell in
    0|1) ;;
    *) print -u2 'NTASI_ENABLE_QEMU_IPI_DOORBELL must be 0 or 1'; exit 2 ;;
esac

wdk_km=$wdk/Include/10.0.26100.0/km
sdk_shared=$sdk/Include/10.0.26100.0/shared

for required in \
    "$clang_compiler" "$linker" "$wdk_km/nthalext.h" \
    "$wdk/Lib/10.0.26100.0/km/ARM64/halextlib.lib"; do
    [[ -e $required ]] || { print -u2 "missing dependency: $required"; exit 2; }
done

mkdir -p "$out" "$shim"
cp "$wdk_km/wdm.h" "$shim/wdm.h"
sed -i '' 's/\&##_variable/\&_variable/' "$shim/wdm.h"

typeset -a flags
flags=(
    --target=aarch64-pc-windows-msvc
    -fms-compatibility -fms-extensions
    -D_ARM64_ -D_WIN64
    -DNTASI_ENABLE_BREAKPOINT_TRACING=$enable_breakpoint_tracing
    -DNTASI_AIC_DIAGNOSTICS=$enable_aic_diagnostics
    -DNTASI_ENABLE_QEMU_MMIO_TRACING=$enable_qemu_mmio_tracing
    -DNTASI_ENABLE_QEMU_IPI_DOORBELL=$enable_qemu_ipi_doorbell
    -DNTASI_AIC_FLAT_INTERRUPT_TARGETING=$enable_flat_interrupt_targeting
    -I "$shim"
    -I "$wdk_km/crt" -I "$wdk_km"
    -I "$wdk/Include/10.0.26100.0/shared"
    -I "$sdk_shared" -I "$sdk/Include/10.0.26100.0/ucrt"
    -I "$aic"
    -Wno-everything -O2 -fno-stack-protector -gcodeview -c
)

for unit in HalExtAppleInterruptController aic1_layout aic2_layout aic3_layout aic_native aic2_ipi aic_target nt_kernel_resolve; do
    case $unit in
        HalExtAppleInterruptController) input=$src/$unit.c ;;
        *) input=$aic/$unit.c ;;
    esac
    "$clang_compiler" "${flags[@]}" "$input" -o "$out/$unit.obj"
done

"$linker" \
    /dll /machine:arm64 /subsystem:native /nodefaultlib \
    /align:0x1000 /nxcompat /dynamicbase /highentropyva /tsaware:no \
    /merge:memcmp_=.text /merge:memcpy_=.text /merge:memmove_=.text \
    /merge:memset_=.text /merge:strlen_=.text \
    /merge:_guard_check_icall_=.rdata /merge:_guard_dispatch_icall_=.rdata \
    /entry:HalExtensionInit /debug:full /timestamp:0 \
    /release \
    "/pdb:$out/HalExtAppleInterruptController.pdb" \
    "/map:$out/HalExtAppleInterruptController.map" \
    /pdbaltpath:HalExtAppleInterruptController.pdb \
    "/def:$src/HalExtAppleInterruptController.def" \
    "/out:$out/HalExtAppleInterruptController.dll" \
    "$out/HalExtAppleInterruptController.obj" \
    "$out/aic1_layout.obj" "$out/aic2_layout.obj" \
    "$out/aic3_layout.obj" "$out/aic_native.obj" "$out/aic2_ipi.obj" \
    "$out/aic_target.obj" "$out/nt_kernel_resolve.obj" \
    "$wdk/Lib/10.0.26100.0/km/ARM64/halextlib.lib" \
    "$wdk/Lib/10.0.26100.0/km/ARM64/libcntpr.lib" \
    "$wdk/Lib/10.0.26100.0/km/ARM64/bufferoverflowfastfailk.lib"

cp "$src/HalExtAppleInterruptController.inf" "$out/"
headers=$(xcrun llvm-objdump -p "$out/HalExtAppleInterruptController.dll")
[[ $headers == *AddResourceGroup* ]] || { print -u2 'missing AddResourceGroup export'; exit 3; }
[[ $headers == *"Import Directory"*"0000000000000000 00000000"* ]] || {
    print -u2 'unexpected PE import directory'; exit 3
}
file "$out/HalExtAppleInterruptController.dll"
shasum -a 256 "$out/HalExtAppleInterruptController.dll" \
    "$out/HalExtAppleInterruptController.pdb"
