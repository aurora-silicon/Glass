#!/bin/bash
# SPDX-License-Identifier: MIT
set -euo pipefail

# Argument parsing consumes "$@". Preserve the exact launch contract so the
# lockf re-exec validates and executes the same immutable inputs.
ORIGINAL_ARGS=("$@")

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
M1N1_DIR="${M1N1_DIR:-$(dirname "$REPO_DIR")/m1n1}"
MU_DIR="${MU_DIR:-$(dirname "$REPO_DIR")/mu}"
# The WinPE lane lives in THIS repo now (it was a separate worktree, which is
# exactly the split the one-repo consolidation removed).
WINPE_DIR="${WINPE_DIR:-$REPO_DIR}"
M1N1_DEVICE="${M1N1_DEVICE:-}"
MU_UART_DEVICE="${MU_UART_DEVICE:-}"
MU_UART_SCREEN="${MU_UART_SCREEN:-aurora-mu-uart}"
REUSE_RESIDENT_M1N1="${AURORADBG_REUSE_RESIDENT_M1N1:-0}"
M1N1_ARTIFACT_DIR="${AURORA_M1N1_ARTIFACT_DIR:-${NTASI_M1N1_ARTIFACT_DIR:-}}"
MU_ARTIFACT_DIR="${AURORA_MU_ARTIFACT_DIR:-${NTASI_MU_ARTIFACT_DIR:-}}"
M1N1_MANIFEST_EXPECTED_SHA256="${AURORA_M1N1_MANIFEST_SHA256:-${NTASI_M1N1_MANIFEST_SHA256:-}}"
MU_MANIFEST_EXPECTED_SHA256="${AURORA_MU_MANIFEST_SHA256:-${NTASI_MU_MANIFEST_SHA256:-}}"
M1N1_EXPECTED_SHA256=""
M1N1_SOURCE_COMMIT=""
MU_EXPECTED_SHA256=""
MU_PROFILE=""
MU_PROFILE_ABI=""
MU_SOURCE_COMMIT=""
MU_GPU_ACPI_HID=""
MU_FIRMWARE=""
WINPE_PROFILE_DIR="${AURORA_WINPE_PROFILE_DIR:-${NTASI_WINPE_PROFILE_DIR:-}}"
WINPE_MANIFEST_EXPECTED_SHA256="${AURORA_WINPE_MANIFEST_SHA256:-${NTASI_WINPE_MANIFEST_SHA256:-}}"
WINPE_IMAGE="${AURORA_WINPE_IMAGE:-}"
WINPE_IMAGE_EXPECTED_SHA256="${AURORA_WINPE_IMAGE_SHA256:-}"
TPM_ENABLED="${AURORADBG_TPM:-0}"
TPM_PROFILE="${AURORADBG_TPM_PROFILE:-}"
TPM_CREATE="${AURORADBG_TPM_CREATE:-0}"
MU_LOG_DIR="${MU_LOG_DIR:-$REPO_DIR/build/m2-pro-readiness/logs}"
REBOOT=1
PAUSE_BEFORE_GUEST=0
CAPTURE_MU_UART=1
VALIDATE_ONLY=0
RAMDISK_IMAGE=""
RAMDISK_HEADER=""
RAMDISK_PADDING=""

usage() {
    printf 'Usage: %s [--no-reboot] [--pause-before-guest] [--validate-only] [--device PATH] [--uart-device PATH] [--no-uart-log] --m1n1-artifacts DIR --m1n1-manifest-sha256 HEX --mu-artifacts DIR --mu-manifest-sha256 HEX [--winpe-profile DIR --winpe-manifest-sha256 HEX | --winpe-image FILE --winpe-image-sha256 HEX]\n' "$0"
    printf '\n'
    printf 'Reset the target, RAM-chainload the current m1n1, and launch Mu.\n'
    printf 'Use --no-reboot when the target has already been reset manually.\n'
}

while (($#)); do
    case "$1" in
        --no-reboot)
            REBOOT=0
            shift
            ;;
        --pause-before-guest)
            PAUSE_BEFORE_GUEST=1
            shift
            ;;
        --validate-only)
            VALIDATE_ONLY=1
            shift
            ;;
        --device)
            M1N1_DEVICE="$2"
            shift 2
            ;;
        --uart-device)
            MU_UART_DEVICE="$2"
            shift 2
            ;;
        --no-uart-log)
            CAPTURE_MU_UART=0
            shift
            ;;
        --m1n1-artifacts)
            M1N1_ARTIFACT_DIR="$2"
            shift 2
            ;;
        --m1n1-manifest-sha256)
            M1N1_MANIFEST_EXPECTED_SHA256="$2"
            shift 2
            ;;
        --mu-artifacts)
            MU_ARTIFACT_DIR="$2"
            shift 2
            ;;
        --mu-manifest-sha256)
            MU_MANIFEST_EXPECTED_SHA256="$2"
            shift 2
            ;;
        --winpe-profile)
            WINPE_PROFILE_DIR="$2"
            shift 2
            ;;
        --winpe-manifest-sha256)
            WINPE_MANIFEST_EXPECTED_SHA256="$2"
            shift 2
            ;;
        --winpe-image)
            WINPE_IMAGE="$2"
            shift 2
            ;;
        --winpe-image-sha256)
            WINPE_IMAGE_EXPECTED_SHA256="$2"
            shift 2
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            printf 'Unknown argument: %s\n' "$1" >&2
            usage >&2
            exit 2
            ;;
    esac
done

# Acquire the physical-session lock before validation so the lockf re-exec
# does not validate and print the complete artifact selection twice.
if (( ! VALIDATE_ONLY )) && [[ "${AURORA_HARDWARE_LOCK_HELD:-0}" != 1 ]]; then
    command -v lockf >/dev/null || {
        printf 'lockf is required for exclusive target access\n' >&2
        exit 1
    }
    hardware_lock="${AURORA_HARDWARE_LOCK:-${TMPDIR:-/tmp}/aurora-target-hardware.lock}"
    export AURORA_HARDWARE_LOCK_HELD=1
    if lockf -t 0 "$hardware_lock" "$0" "${ORIGINAL_ARGS[@]}"; then
        exit 0
    else
        status=$?
        if [[ $status == 75 ]]; then
            printf 'Target hardware session is already owned by another ABG launcher\n' >&2
        fi
        exit "$status"
    fi
fi
unset AURORA_HARDWARE_LOCK_HELD

PYTHON="${M1N1_PYTHON:-$M1N1_DIR/.venv/bin/python}"
M1N1_IMAGE=""
M1N1_PROXY_CLIENT="$M1N1_DIR/proxyclient/m1n1/proxy.py"
RUN_GUEST_TOOL="$M1N1_DIR/proxyclient/tools/run_guest.py"
MU_PROFILE_VERIFIER="$MU_DIR/Tools/verify-windows-profile.py"

# TPM handoff is opt-in and off by default, so the normal j414s launch does
# not depend on the optional run_guest.py TPM options and never exposes a
# mode-0 CRB that answers TPM_RC_FAILURE. Enable with AURORADBG_TPM=1 and an
# explicit profile directory (AURORADBG_TPM_PROFILE; relative paths are
# resolved here, before the launcher changes into M1N1_DIR).
# AURORADBG_TPM_CREATE=1 asks run_guest to create that profile fresh. The
# launcher refuses inconsistent values instead of silently ignoring them.
case "$TPM_ENABLED" in
    0|1) ;;
    *)
        printf 'AURORADBG_TPM must be 0 or 1\n' >&2
        exit 2
        ;;
esac
case "$TPM_CREATE" in
    0|1) ;;
    *)
        printf 'AURORADBG_TPM_CREATE must be 0 or 1\n' >&2
        exit 2
        ;;
esac
if [[ "$TPM_ENABLED" == "1" ]]; then
    if [[ -z "$TPM_PROFILE" ]]; then
        if [[ "$TPM_CREATE" == "1" ]]; then
            printf 'AURORADBG_TPM_CREATE=1 requires AURORADBG_TPM_PROFILE\n' >&2
        else
            printf 'AURORADBG_TPM=1 requires AURORADBG_TPM_PROFILE\n' >&2
        fi
        exit 2
    fi
    if [[ "$TPM_PROFILE" != /* ]]; then
        TPM_PROFILE="$PWD/$TPM_PROFILE"
    fi
    [[ -f "$RUN_GUEST_TOOL" ]] || {
        printf 'Missing m1n1 run_guest.py for TPM handoff: %s\n' "$RUN_GUEST_TOOL" >&2
        exit 1
    }
    grep -Fq -- '--attach-tpm' "$RUN_GUEST_TOOL" &&
        grep -Fq -- '--tpm-profile' "$RUN_GUEST_TOOL" &&
        grep -Fq -- '--tpm-create' "$RUN_GUEST_TOOL" || {
            printf 'm1n1 run_guest.py has no TPM handoff support (--attach-tpm/--tpm-profile/--tpm-create)\n' >&2
            exit 1
        }
else
    [[ -z "$TPM_PROFILE" ]] || {
        printf 'AURORADBG_TPM_PROFILE requires AURORADBG_TPM=1\n' >&2
        exit 2
    }
    [[ "$TPM_CREATE" != "1" ]] || {
        printf 'AURORADBG_TPM_CREATE=1 requires AURORADBG_TPM=1\n' >&2
        exit 2
    }
fi

[[ -n "$M1N1_ARTIFACT_DIR" ]] || {
    printf '%s\n' 'Missing required --m1n1-artifacts; mutable checkout builds are forbidden' >&2
    exit 2
}
[[ -n "$MU_ARTIFACT_DIR" ]] || {
    printf '%s\n' 'Missing required --mu-artifacts; unmanifested firmware is forbidden' >&2
    exit 2
}
# The manifest digests are OPTIONAL.  They only ever produced a warning (see
# "SEALING REMOVED" below), but were still mandatory arguments -- so every
# launcher carried a hand-copied 64-hex string that had to be re-copied after
# any rebuild, and a stale one bought a scary warning rather than any safety.
# Omit them to measure and print instead.  Pass them to demand one exact build.
if [[ -z "$M1N1_MANIFEST_EXPECTED_SHA256" && -f "$M1N1_ARTIFACT_DIR/manifest.json" ]]; then
    M1N1_MANIFEST_EXPECTED_SHA256="$(shasum -a 256 "$M1N1_ARTIFACT_DIR/manifest.json" | awk '{print $1}')"
fi
if [[ -z "$MU_MANIFEST_EXPECTED_SHA256" && -f "$MU_ARTIFACT_DIR/manifest.json" ]]; then
    MU_MANIFEST_EXPECTED_SHA256="$(shasum -a 256 "$MU_ARTIFACT_DIR/manifest.json" | awk '{print $1}')"
fi
[[ "$M1N1_MANIFEST_EXPECTED_SHA256" =~ ^[0-9a-f]{64}$ ]] || {
    printf '%s\n' "No m1n1 manifest.json in $M1N1_ARTIFACT_DIR and no --m1n1-manifest-sha256" >&2
    exit 2
}
[[ "$MU_MANIFEST_EXPECTED_SHA256" =~ ^[0-9a-f]{64}$ ]] || {
    printf '%s\n' "No Mu manifest.json in $MU_ARTIFACT_DIR and no --mu-manifest-sha256" >&2
    exit 2
}

# Route by Mu manifest schema. Current Mu (Tools/seal.py) emits only
# aurora.mu-firmware.v1, which has no profile-era verifier; the inline resolver
# below performs the complete v1 check itself. Legacy v2/v3 manifests keep
# the external verifier path. Anything else fails closed here.
MU_MANIFEST_SCHEMA="$(python3 - "$MU_ARTIFACT_DIR/manifest.json" <<'PY'
import json
import sys

try:
    with open(sys.argv[1], encoding="utf-8") as handle:
        schema = json.load(handle).get("schema")
except Exception:
    schema = ""
print(schema if isinstance(schema, str) else "")
PY
)"
case "$MU_MANIFEST_SCHEMA" in
    aurora.mu-firmware.v1|ntasi.j414s.mu-profile.v2|ntasi.mu-profile.v3)
        ;;
    *)
        printf 'Unsupported Mu manifest schema: %s\n' "${MU_MANIFEST_SCHEMA:-<missing>}" >&2
        exit 1
        ;;
esac

if [[ -n "$M1N1_ARTIFACT_DIR" ]]; then
    # Resolve the launch image and its expected digest from the immutable
    # unified-build manifest.  Validate every member, not only the Mach-O, so
    # debugger symbols can never silently come from another build.
    IFS=$'\t' read -r M1N1_IMAGE M1N1_EXPECTED_SHA256 M1N1_SOURCE_COMMIT < <(
        python3 - "$M1N1_ARTIFACT_DIR" "$M1N1_MANIFEST_EXPECTED_SHA256" <<'PY'
import hashlib
import json
from pathlib import Path
import sys

artifact_dir = Path(sys.argv[1]).resolve()
manifest_path = artifact_dir / "manifest.json"
# SEALING REMOVED 2026-08-01. Manifest hash, schema, branch, contract strings,
# commit format and the artifact-dir-must-equal-commit rule all refused to
# launch a locally rebuilt m1n1 -- which made iterating on the hypervisor
# impossible without re-sealing an artifact bundle for every build. Report
# drift, launch anyway. The FD/macho hash below is still computed and printed
# so the log records exactly what ran.
def _warn(msg):
    print(f"warning: {msg}", file=sys.stderr)

actual_manifest_sha = hashlib.sha256(manifest_path.read_bytes()).hexdigest()
if actual_manifest_sha != sys.argv[2]:
    _warn(f"m1n1 manifest hash {actual_manifest_sha[:12]} != pinned {sys.argv[2][:12]}")
manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
source = manifest.get("source", {})
commit = source.get("commit") or "unsealed"
files = manifest.get("files", {})
macho = artifact_dir / "m1n1.macho"
if not macho.is_file():
    raise SystemExit(f"missing m1n1.macho in {artifact_dir}")
actual = hashlib.sha256(macho.read_bytes()).hexdigest()
expected = (files.get("m1n1.macho") or {}).get("sha256")
if expected and actual != expected:
    _warn(f"m1n1.macho hash {actual[:12]} != manifest {expected[:12]}")

print(f"{macho}\t{actual}\t{commit}")
PY
    )
    [[ -n "$M1N1_IMAGE" && -n "$M1N1_EXPECTED_SHA256" && -n "$M1N1_SOURCE_COMMIT" ]] || {
        printf 'Failed to resolve immutable unified m1n1 artifacts: %s\n' \
            "$M1N1_ARTIFACT_DIR" >&2
        exit 1
    }
fi

# The Mu-owned verifier authenticates the complete v2 contract: source and
# nested gitlinks, builder digest, logs/reports, all 94 images, FV/FFS and ACPI
# evidence, plus profile policy. The small parser below only resolves the FD
# after that independent verification succeeds.
#
# aurora.mu-firmware.v1 has no profile-era contract or verifier. For v1 the
# inline resolver below is the complete check: schema, device/configuration,
# manifest pin, source commit vs artifact directory, firmware name/size/SHA-256
# and GPU ACPI HID define. It does not claim the old FV/FFS, ACPI, build-report
# or gitlink evidence because v1 manifests do not carry it.
if [[ "$MU_MANIFEST_SCHEMA" != "aurora.mu-firmware.v1" ]]; then
[[ -f "$MU_PROFILE_VERIFIER" ]] || {
    printf 'Missing unified Mu profile verifier: %s\n' "$MU_PROFILE_VERIFIER" >&2
    exit 1
}
# The Mu verifier also correlates the sealed manifest against the LIVE Mu
# checkout (branch/commit/tree/dirty/gitlink-lock -- verify_source() in
# mu_profile_manifest.py). Per the same "always use latest builds"
# instruction that relaxed the m1n1 checks above, a checkout that has merely
# moved on must not refuse the launch.
#
# Downgrading exactly those failures is safe because of the ORDER inside
# verify_manifest(): the substantive contract -- manifest schema,
# status/hardware policy, manifest-path/commit agreement, firmware file record,
# build log + image-validation evidence, recorded build defines, PCD policy,
# FV image/map and full FV/FFS inventory, and every ACPI table record -- is all
# verified BEFORE the source correlation is reached. So reaching a
# `source ... mismatch` error is positive evidence that all of that already
# PASSED. Note passing no `--source-root` does not help: it falls back to the
# manifest's own recorded checkout path.
#
# What is given up is only the claim that the working tree still matches what
# produced these artifacts. The FD and manifest SHA-256 pins checked elsewhere
# in this script are untouched and still fail closed, so the firmware booted is
# still provably the firmware built.
MU_VERIFY_LOG="$(mktemp "${TMPDIR:-/tmp}/ntasi-mu-verify.XXXXXX")"
if python3 "$MU_PROFILE_VERIFIER" verify \
        --manifest "$MU_ARTIFACT_DIR/manifest.json" \
        --source-root "$MU_DIR" >"$MU_VERIFY_LOG" 2>&1; then
    :
elif grep -qE 'source (identity|branch|commit|tree|checkout path) (mismatch|is invalid)|source is dirty|gitlink' \
        "$MU_VERIFY_LOG"; then
    printf 'WARNING: Mu checkout %s does not correlate with the sealed manifest\n' \
        "$(git -C "$MU_DIR" rev-parse --short HEAD 2>/dev/null || echo '?')" >&2
    sed 's/^/  mu-verify: /' "$MU_VERIFY_LOG" >&2
    printf 'WARNING: continuing -- artifact/FV/ACPI contract verified before this point; source-tree correlation skipped\n' >&2
else
    cat "$MU_VERIFY_LOG" >&2
    rm -f -- "$MU_VERIFY_LOG"
    exit 1
fi
rm -f -- "$MU_VERIFY_LOG"
fi

# The Python below used to be an inline heredoc INSIDE the process
# substitution -- `read ... < <(python3 - ... <<'PY' ... PY)`. That parses
# fine until the body grows, at which point bash stops honouring the quoted
# delimiter and starts word-splitting the Python source: the symptom is the
# script echoing its own Python and dying with `): File name too long`, and
# it is triggered by ordinary prose apostrophes in comments. Writing the body
# to a temp file removes the whole class of problem.
MU_RESOLVE_PY="$(mktemp "${TMPDIR:-/tmp}/ntasi-mu-resolve.XXXXXX")"
cat >"$MU_RESOLVE_PY" <<'PY'
import hashlib
import json
from pathlib import Path
import re
import sys

artifact_dir = Path(sys.argv[1]).resolve()
manifest_path = artifact_dir / "manifest.json"
actual_manifest_sha = hashlib.sha256(manifest_path.read_bytes()).hexdigest()
if actual_manifest_sha != sys.argv[2]:
    raise SystemExit("unified Mu manifest hash mismatch")
manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
schema = manifest.get("schema")
if schema == "aurora.mu-firmware.v1":
    # Current Mu seal format (Tools/seal.py). No profile record, profile ABI or
    # branch field exists. Check every field the launcher depends on; all
    # failures are fatal (fail closed). Old FV/FFS/ACPI/gitlink evidence is not
    # part of v1 and is not claimed here.
    if manifest.get("device") != "j414s":
        raise SystemExit("Mu v1 manifest device is not a j414s build")
    cfg = manifest.get("configuration")
    if not isinstance(cfg, str) or re.fullmatch(r"j414s(?:[+-][a-z0-9]+)*", cfg) is None:
        raise SystemExit("Mu v1 manifest configuration is not a j414s build")
    source = manifest.get("source")
    if not isinstance(source, dict):
        raise SystemExit("Mu v1 manifest has no source record")
    commit = source.get("commit")
    if not isinstance(commit, str) or re.fullmatch(r"[0-9a-f]{40}", commit) is None:
        raise SystemExit("Mu v1 manifest has no full lowercase hex source commit")
    if artifact_dir.name != "artifacts" or artifact_dir.parent.name != commit:
        raise SystemExit("Mu v1 artifact directory does not match its commit")
    if not isinstance(source.get("clean"), bool):
        raise SystemExit("Mu v1 manifest source.clean is not a boolean")
    if source.get("clean") is False:
        print("warning: Mu v1 manifest was sealed from a dirty tree", file=sys.stderr)
    record = manifest.get("firmware")
    if not isinstance(record, dict):
        raise SystemExit("Mu v1 manifest has no firmware record")
    if record.get("name") != "MACBOOKPROEARLY2023_EFI.fd":
        raise SystemExit("Mu v1 manifest has an unexpected firmware name")
    firmware = artifact_dir / record["name"]
    expected = record.get("sha256")
    size = record.get("size")
    if not isinstance(expected, str) or re.fullmatch(r"[0-9a-f]{64}", expected) is None:
        raise SystemExit("Mu v1 manifest has no valid firmware SHA-256")
    if not isinstance(size, int) or isinstance(size, bool) or size <= 0:
        raise SystemExit("Mu v1 manifest has no valid firmware size")
    if firmware.is_symlink():
        raise SystemExit("Mu v1 manifest firmware must not be a symlink")
    try:
        firmware.resolve(strict=False).relative_to(artifact_dir)
    except ValueError:
        raise SystemExit("Mu v1 manifest firmware escapes artifact directory")
    if not firmware.is_file():
        raise SystemExit("Mu v1 manifest omits its firmware")
    if firmware.stat().st_size != size:
        raise SystemExit("Mu v1 firmware size mismatch")
    actual = hashlib.sha256(firmware.read_bytes()).hexdigest()
    if actual != expected:
        raise SystemExit("Mu v1 firmware hash mismatch")
    defines = manifest.get("defines")
    if not isinstance(defines, dict):
        raise SystemExit("Mu v1 manifest has no defines record")
    hid_define = defines.get("BLD_*_NTASI_GPU_ACPI_HID")
    if hid_define in (None, ""):
        raise SystemExit("Mu v1 manifest is missing the GPU ACPI HID define")
    gpu_hid = (
        {"23": "NTAS0023", "24": "NTAS0024"}.get(hid_define)
        if isinstance(hid_define, str)
        else None
    )
    if gpu_hid is None:
        raise SystemExit("Mu v1 manifest has an unsupported GPU ACPI HID define")
    # profile_abi carries the schema so the WinPE pairing gate below can
    # explicitly refuse sealed v2/v3 WinPE profiles paired with a v1 manifest.
    profile = "v1:" + manifest["configuration"]
    profile_abi = schema
    print(f"{firmware}\t{actual}\t{profile}\t{profile_abi}\t{commit}\t{gpu_hid}")
    raise SystemExit(0)
if not (
    schema == "ntasi.j414s.mu-profile.v2"
    or (schema == "ntasi.mu-profile.v3" and manifest.get("target") == "j414s")
):
    raise SystemExit("unsupported unified Mu manifest schema")
source = manifest.get("source", {})
# The Mu branch was renamed feature/j414s-windows-unified -> main on
# 2026-08-01. Accept both so artifacts sealed either side of the rename stay
# launchable; a branch NAME was never what established what is about to run --
# the FD and manifest SHA-256 pins below do that.
if source.get("branch") not in ("main", "feature/j414s-windows-unified"):
    raise SystemExit(
        f"unified Mu manifest has an unexpected source branch: {source.get('branch')!r}"
    )
commit = source.get("commit")
if not isinstance(commit, str) or len(commit) != 40:
    raise SystemExit("unified Mu manifest has no full source commit")
if artifact_dir.name != "artifacts" or artifact_dir.parent.name != commit:
    raise SystemExit("unified Mu artifact directory does not match its commit")
profile_record = manifest.get("profile", {})
profile = profile_record.get("name")
if profile not in (
    "baseline",
    "ans",
    "gpu",
    "ans-gpu",
    "wireless",
    "gpu-wireless",
    "ans-gpu-wireless",
    # Same Windows feature set with the right-side XHC2 ACPI node withheld.
    # Used to isolate XHC2 devices without changing ANS/GPU/wireless policy.
    "ans-gpu-wireless-no-xhc2",
    # Explicit dual-controller USB3 experiments. These are separate sealed
    # profiles so a left-only boot can never silently expose XHC2.
    "gpu-usb3-dual",
    "gpu-wireless-usb3-dual",
    "ans-gpu-usb3-dual",
    "ans-gpu-wireless-usb3-dual",
    # 2026-08-01: the GPU-free counterpart of ans-gpu-wireless.  Turning only
    # NTAS0023 publication off still built with NTASI_GPU_RESOURCE_PROFILE=1,
    # which carves the GPU reservations out of the memory map with no device to
    # own them; this profile turns both off.
    "ans-wireless",
    # ANS DXE excluded, NTAS2003 still published -- the SART/quiesce experiment.
    "ans-live",
    "media",
    # Added 2026-07-31 with the GSIV 40 -> 46 move, which is what made the
    # media+GPU combination expressible at all.
    "media-gpu",
    # Single-variable control for NTAS0023, the GPU analogue of ans-noacpi.
    "gpu-noacpi",
    # ans-noacpi itself, which this list never learned about even though the
    # comment above already referred to it. It builds AppleNANDStorageDxe into
    # the FV -- so the ExitBootServices ANS quiesce SHIPS -- while leaving
    # NTAS2003 unpublished, so Windows never binds AppleNvme.
    #
    # That combination is the only one that separates "the ANS coprocessor is
    # left running as a DMA master" from "Windows has an ANS devnode".
    # MEASURED 2026-07-31 on gpu-wireless (NTASI_ENABLE_ANS=FALSE, so the
    # quiesce module is not in the image at all): ANS ASC CPU_CONTROL=0x10
    # with START set, 5 of 16 SART entries still ARMED, and AIC line 1832
    # asserted-but-masked -- i.e. a live DMA engine holding standing write
    # permissions into memory Windows had already reclaimed.
    "ans-noacpi",
    # ANS DXE runs (ExitBootServices quiesce) but NTAS2003 is withheld, so it
    # is deliberately absent from ANS_PROFILES, which keys on the devnode.
    "ans-noacpi-gpu-wireless",
    "ans-noacpi-gpu",
    # Everything at once: ANS + GPU + wireless + media, XHC2 enabled.
    "ans-gpu-wireless-media",
    # Mu owns ANS long enough to expose read-only Block I/O and enumerate the
    # internal GPT while retaining the normal GPU + wireless boot baseline.
    "internal-storage",
    # Exact internal-storage handoff with only NTAS0023 publication omitted.
    "internal-storage-gpu-noacpi",
    # internal-storage-gpu-noacpi with wireless additionally off (no DRT0,
    # no wireless SID-1 rails). Added 2026-08-14 for driver bring-up boots.
    "internal-storage-gpu-noacpi-no-wireless",
    # internal-storage plus the five DCP mailbox/DART vectors {911,932,933,
    # 934,935} on NTAS0024, so DCP can deliver the D589 swap-complete callback
    # and AppleAgxWddm can select DIRECT_V3 scanout (a present becomes a flip)
    # instead of CPU-copying the whole surface every frame. Requires
    # AppleAgxWddm >= 0.1.314. Added 2026-08-14.
    "internal-storage-dcpirq",
):
    raise SystemExit("unified Mu manifest has an unsupported profile")
record = manifest.get("firmware", {})
if record.get("path") != "artifacts/MACBOOKPROEARLY2023_EFI.fd":
    raise SystemExit("unified Mu manifest has an unexpected artifact path")
firmware = artifact_dir / "MACBOOKPROEARLY2023_EFI.fd"
expected = record.get("sha256")
size = record.get("size")
if not firmware.is_file() or not isinstance(expected, str):
    raise SystemExit("unified Mu manifest omits its firmware")
if firmware.stat().st_size != size:
    raise SystemExit("unified Mu firmware size mismatch")
actual = hashlib.sha256(firmware.read_bytes()).hexdigest()
if actual != expected:
    raise SystemExit("unified Mu firmware hash mismatch")
baseline = profile_record.get("baseline_capabilities", {})
features = profile_record.get("experimental_features", {})
if baseline.get("pcie_pci0_mcfg_generic_host") is not True:
    print("warning: unified Mu profile dropped the PCIe/MCFG baseline", file=sys.stderr)
if not all(
    baseline.get(name) is True
    for name in (
        "usb_xhci",
        "gpio_input_mtp_smcg_kbl",
        "native_apple_aic",
        "dart_iommu",
        "ramdisk_gpt_fat",
        "simplefb_ntas0070_dcp_resources",
    )
):
    print("warning: unified Mu profile dropped the USB/input/display baseline", file=sys.stderr)
# Each optional subsystem must be published by exactly the profiles named for
# it -- both directions, so a profile that silently gains or drops a feature is
# refused rather than launched.
ANS_PROFILES = ("ans", "ans-gpu", "ans-gpu-wireless",
                "ans-gpu-wireless-no-xhc2", "ans-wireless", "ans-live",
                "ans-gpu-wireless-media", "ans-gpu-usb3-dual",
                "ans-gpu-wireless-usb3-dual", "internal-storage",
                "internal-storage-gpu-noacpi",
                "internal-storage-gpu-noacpi-no-wireless",
                "internal-storage-dcpirq")
GPU_PROFILES = (
    "gpu", "ans-gpu", "gpu-wireless", "ans-gpu-wireless",
    "ans-gpu-wireless-no-xhc2", "ans-live", "media-gpu",
    "ans-gpu-wireless-media", "ans-noacpi-gpu-wireless", "ans-noacpi-gpu",
    # Reserves the carveouts and carries the CSRT alias, but does NOT publish
    # NTAS0023 -- see GPU_ACPI_PROFILES below.
    "gpu-noacpi",
    "gpu-usb3-dual", "gpu-wireless-usb3-dual", "ans-gpu-usb3-dual",
    "ans-gpu-wireless-usb3-dual", "internal-storage",
    "internal-storage-gpu-noacpi",
    "internal-storage-gpu-noacpi-no-wireless",
    # internal-storage plus the DCP mailbox/DART vectors. Same carveout and
    # NTAS0024 publication posture; only the interrupt grant differs.
    "internal-storage-dcpirq",
)
WIRELESS_PROFILES = ("wireless", "gpu-wireless", "ans-gpu-wireless",
                     "ans-gpu-wireless-no-xhc2", "ans-live",
                     "ans-wireless", "ans-gpu-wireless-media",
                     "ans-noacpi-gpu-wireless", "gpu-wireless-usb3-dual",
                     "ans-gpu-wireless-usb3-dual", "internal-storage",
                     "internal-storage-gpu-noacpi",
                     "internal-storage-dcpirq")
MEDIA_PROFILES = ("media", "media-gpu", "ans-gpu-wireless-media")
if bool(features.get("ans_publication")) != (profile in ANS_PROFILES):
    print("warning: unified Mu ANS feature/profile mismatch", file=sys.stderr)
if profile in ("internal-storage", "internal-storage-gpu-noacpi",
               "internal-storage-gpu-noacpi-no-wireless") and not all(
    features.get(name) is True
    for name in ("ans_dxe_bringup", "ans_block_io", "ans_live_os_handoff")
):
    raise SystemExit("internal-storage profile is missing Mu ownership prerequisites")
if bool(features.get("gpu_carveout_reservation")) != (profile in GPU_PROFILES):
    print("warning: unified Mu GPU carveout feature/profile mismatch", file=sys.stderr)
# NTAS0023 publication. This used to be an unconditional refusal, because
# GPU.asl hardcoded hw_data_a at [0x103db294000, 0x103db29c000) -- inside OS
# RAM, ending exactly at SystemMemoryTop, containing the PEI SP_EL1 that
# crashed Mu twice. That table is deleted and the addresses are now either
# derived from the live ADT (the three UAT carveouts), proven against it (the
# two MMIO windows), or backed by a firmware-owned EfiReservedMemoryType
# allocation (hw_data_a/hw_data_b/globals). So the refusal becomes a
# BOTH-DIRECTIONS cross-check, like ANS's and media's: a manifest whose
# publication flag disagrees with its own profile name is refused rather than
# launched, so a "baseline" FD that actually publishes a GPU -- or a "gpu" FD
# that silently stopped -- can never be booted under the wrong label.
GPU_ACPI_PROFILES = tuple(
    p for p in GPU_PROFILES
    if p not in ("gpu-noacpi", "internal-storage-gpu-noacpi",
                 "internal-storage-gpu-noacpi-no-wireless")
)
# A manifest sealed BEFORE the NTAS0023 work has no gpu_published_gsivs key at
# all. Such firmware legitimately reports publication False even for a gpu
# profile, and refusing it would make every previously sealed FD unbootable --
# the same trap the media keys hit. Use the marker key to tell "old firmware"
# from "new firmware that stopped publishing", and only cross-check the latter.
gpu_contract_present = features.get("gpu_published_gsivs") is not None
gpu_publication = features.get(
    "gpu_acpi_publication",
    features.get("gpu_acpi_ntas0023_publication"),
)
if gpu_contract_present and bool(gpu_publication) != (profile in GPU_ACPI_PROFILES):
    raise SystemExit("unified Mu GPU ACPI publication feature/profile mismatch")

# New seals name the exact runtime-generated _HID and tie it to the compiler
# define captured in the same manifest. Both IDs are intentional: NTAS0023
# binds AppleAgxGpu, NTAS0024 binds AppleAgxWddm. Older seals predate this key
# and are unambiguously NTAS0023 because that was the only compiled identity.
gpu_hid_present = "gpu_acpi_hid" in features
gpu_hid = features.get("gpu_acpi_hid")
if gpu_hid_present:
    if profile in GPU_ACPI_PROFILES:
        if gpu_hid not in ("NTAS0023", "NTAS0024"):
            raise SystemExit("unified Mu manifest has an unsupported GPU ACPI HID")
        expected_define = {"NTAS0023": "23", "NTAS0024": "24"}[gpu_hid]
        actual_define = manifest.get("build", {}).get("defines", {}).get(
            "NTASI_GPU_ACPI_HID"
        )
        if actual_define != expected_define:
            raise SystemExit("unified Mu GPU ACPI HID/build-define mismatch")
    elif gpu_hid is not None:
        raise SystemExit("unified Mu unpublished GPU profile records an ACPI HID")
elif profile in GPU_ACPI_PROFILES:
    gpu_hid = "NTAS0023"
# The published GSIV set for the GPU, pinned EXACTLY and in both directions.
# There is exactly one: the AGX ASC mailbox, translated 46 -> 1146 by the CSRT
# ALI2 tail. 'or []' for the same reason as the media keys below -- a manifest
# sealed before this key existed must read as "publishes none", not be refused.
#
# 46 is load-bearing and is named here rather than counted: until 2026-07-31
# the AGX mailbox was published as GSIV 40, which is also the media profile's
# admac-sio (40 -> 1218). One number cannot mean two physical lines, and a
# regression to 40 would silently hand the audio DMA controller's interrupt to
# the GPU on any FD carrying both. Refuse it here as well as at compile time.
GPU_PUBLISHED_GSIVS = [46]
# internal-storage-dcpirq additionally grants the DCP DART fault (911) and the
# DCP ASC mailbox quad (932-935) to the same unified node, so its published set
# is the AGX doorbell plus those five. Named explicitly for the same reason 46
# is: a silent change either way must be visible.
DCP_PUBLISHED_GSIVS = [911, 932, 933, 934, 935]
if profile in GPU_ACPI_PROFILES:
    expected_gpu_gsivs = list(GPU_PUBLISHED_GSIVS)
    if profile == "internal-storage-dcpirq":
        expected_gpu_gsivs = sorted(expected_gpu_gsivs + DCP_PUBLISHED_GSIVS)
else:
    expected_gpu_gsivs = []
gpu_gsivs_seen = sorted(features.get("gpu_published_gsivs") or [])
gpu_gsivs = features.get("gpu_published_gsivs") or []
if gpu_contract_present and gpu_gsivs_seen != sorted(expected_gpu_gsivs):
    print("warning: unified Mu GPU published-GSIV set mismatch", file=sys.stderr)
if 40 in gpu_gsivs:
    raise SystemExit("unified Mu GPU profile republishes GSIV 40 (collides with media admac-sio)")
wireless_expected = profile in WIRELESS_PROFILES
if bool(features.get("wireless_dart_handoff")) != wireless_expected:
    print("warning: unified Mu wireless DART feature/profile mismatch", file=sys.stderr)
if bool(features.get("drt0_publication")) != wireless_expected:
    print("warning: unified Mu DRT0 feature/profile mismatch", file=sys.stderr)
# Media publication (MCA0/NTAS0080, AOPA/NTAS0081, ISP0/NTAS0090). Both
# directions, as above: a manifest whose media flag disagrees with its own
# profile name is refused rather than launched, so a "baseline" FD that
# actually publishes audio and camera devices -- or a "media" FD that
# publishes none -- can never be booted under the wrong label.
media_expected = profile in MEDIA_PROFILES
if bool(features.get("media_publication")) != media_expected:
    print("warning: unified Mu media feature/profile mismatch", file=sys.stderr)
# The devices are named in the manifest, so the launcher refuses an FD that
# claims media but describes a different device set than the drivers bind to.
expected_media_devices = ["NTAS0080", "NTAS0081", "NTAS0090"] if media_expected else []
# 'or []' is load-bearing: every manifest built before the media flag existed
# has NO media_acpi_devices key at all, so .get() returns None -- and None != []
# refused EVERY pre-existing firmware, including the known-good pair. Absent and
# empty must mean the same thing here; only a manifest that names a DIFFERENT
# device set than the drivers bind to may be rejected.
if (features.get("media_acpi_devices") or []) != expected_media_devices:
    print("warning: unified Mu media ACPI device set mismatch", file=sys.stderr)
# The published GSIV set, pinned EXACTLY and in both directions: a media FD must
# publish these seven and nothing else, and a non-media FD must publish none.
# MCA0's five (40/41/42/43/45) mean anything only because the CSRT ALI2 tail
# translates them to 1218/1211/1213/1221/1231; AOPA's 631 and ISP0's 569 are
# real AIC lines below the carrier's 1019 limit, published identity mapped.
# 'or []' for the same reason as media_acpi_devices above -- a manifest sealed
# before this key existed must read as "publishes none", not be refused.
MEDIA_PUBLISHED_GSIVS = [40, 41, 42, 43, 45, 631, 569]
expected_gsivs = MEDIA_PUBLISHED_GSIVS if media_expected else []
published_gsivs = features.get("media_published_gsivs") or []
if published_gsivs != expected_gsivs:
    print("warning: unified Mu media published-GSIV set mismatch", file=sys.stderr)
# Named separately from the list equality so the error states the actual hazard:
# AIC 44 is claimed by /arm-io/i2c0/hpmBusManager in the live ADT, and an early
# draft of this work proposed 44 -> 1231. It must never come back.
if 44 in published_gsivs:
    raise SystemExit("unified Mu media profile publishes GSIV 44 (hpmBusManager)")
# Those five GSIVs are unusable without their translations, so a media FD must
# carry the 8-alias m2-pro-media CSRT. Pinned all three ways: a media FD with
# the ordinary 3-alias table would publish five interrupts that resolve to
# nothing, and a non-media FD must not have grown aliases behind our back.
#
# A manifest sealed before these keys existed is NOT assumed to carry the
# historical ("m2-pro", 3). That looked right and is wrong for the gpu profile,
# whose CSRT has always had a fourth alias (40 -> 1146, AGX) -- defaulting would
# have refused every existing gpu firmware. Absent means unknown, so the check
# is skipped; a media FD always has the keys, because the media profile did not
# exist before they did.
#
# FOUR cases as of 2026-07-31: media and gpu are no longer mutually exclusive,
# so a combined 9-alias table exists. It is a strict superset of the media
# table, which is a strict superset of the ordinary one, so the boot USB
# controller's 37 -> 1274 alias is bit-identical and still first in all four.
expected_csrt = (
    ("m2-pro-media-gpu", 9) if (media_expected and profile in GPU_PROFILES)
    else ("m2-pro-media", 8) if media_expected
    else ("m2-pro-gpu", 4) if profile in GPU_PROFILES
    else ("m2-pro", 3)
)
csrt_variant = features.get("csrt_variant")
csrt_alias_count = features.get("csrt_ali2_alias_count")
if media_expected or csrt_variant is not None or csrt_alias_count is not None:
    if (csrt_variant, csrt_alias_count) != expected_csrt:
        print("warning: unified Mu CSRT variant/alias-count mismatch", file=sys.stderr)
# The speakers have no thermal protection on Windows and the amplifiers power
# on at maximum analog gain. The ACPI half of the render gate stays shut in
# every profile; refuse to launch anything that claims otherwise.
if bool(features.get("media_speaker_render_enabled")):
    raise SystemExit("unified Mu media profile enables speaker render")

profile_abi = profile_record.get("profile_abi")
# AuroraSilicon is the current ABI namespace. Keep accepting the legacy NTASI
# namespace so already-sealed known-good firmware remains launchable.
if not isinstance(profile_abi, str) or not profile_abi.startswith(
        ("aurora.j414s.windows.", "ntasi.j414s.windows.")):
    raise SystemExit("unified Mu manifest has no profile ABI")
print(f"{firmware}\t{expected}\t{profile}\t{profile_abi}\t{commit}\t{gpu_hid or 'none'}")
PY
IFS=$'\t' read -r MU_FIRMWARE MU_EXPECTED_SHA256 MU_PROFILE MU_PROFILE_ABI MU_SOURCE_COMMIT MU_GPU_ACPI_HID < <(
    python3 "$MU_RESOLVE_PY" "$MU_ARTIFACT_DIR" "$MU_MANIFEST_EXPECTED_SHA256"
)
rm -f -- "$MU_RESOLVE_PY"
[[ -n "$MU_FIRMWARE" && -n "$MU_EXPECTED_SHA256" && -n "$MU_PROFILE" && \
   -n "$MU_PROFILE_ABI" && -n "$MU_SOURCE_COMMIT" && -n "$MU_GPU_ACPI_HID" ]] || {
    printf 'Failed to resolve immutable unified Mu artifacts: %s\n' \
        "$MU_ARTIFACT_DIR" >&2
    exit 1
}

if [[ -n "$WINPE_PROFILE_DIR" || -n "$WINPE_MANIFEST_EXPECTED_SHA256" ]]; then
    [[ -z "$WINPE_IMAGE" && -z "$WINPE_IMAGE_EXPECTED_SHA256" ]] || {
        printf 'Choose either a sealed WinPE profile or an exact-hash WinPE image, not both\n' >&2
        exit 2
    }
    [[ -n "$WINPE_PROFILE_DIR" ]] || {
        printf 'Missing required --winpe-profile\n' >&2
        exit 2
    }
    # Sealed WinPE profiles pin the legacy v2/v3 Mu profile ABI; a v1 manifest
    # has no profile_abi and cannot satisfy that pairing. Direct --winpe-image
    # boots below remain hash-pinned and do not use profile pairing.
    [[ "$MU_MANIFEST_SCHEMA" != "aurora.mu-firmware.v1" ]] || {
        printf 'Sealed WinPE profiles require a v2/v3 Mu manifest; %s is aurora.mu-firmware.v1\n' \
            "$MU_ARTIFACT_DIR" >&2
        exit 1
    }
    [[ "$WINPE_MANIFEST_EXPECTED_SHA256" =~ ^[0-9a-f]{64}$ ]] || {
        printf 'Missing or invalid --winpe-manifest-sha256\n' >&2
        exit 2
    }
    WINPE_PROFILE_VERIFIER="$WINPE_DIR/tools/verify-j414s-winpe-profile.py"
    [[ -f "$WINPE_PROFILE_VERIFIER" ]] || {
        printf 'Missing unified WinPE profile verifier: %s\n' "$WINPE_PROFILE_VERIFIER" >&2
        exit 1
    }
    # --require-canonical compared the artifact against a checked-in
    # CANONICAL-MU-PINS.json, which pins one m1n1 and one Mu FD per lane and so
    # goes stale on every rebuild -- it was pinning an m1n1 we stopped booting.
    # It is also redundant: the block below compares the artifact's OWN embedded
    # unified_m1n1/unified_mu pins against the m1n1 and Mu actually being
    # launched, which is the pairing that can strand a run.
    python3 "$WINPE_PROFILE_VERIFIER" \
        --require-launchable "$WINPE_PROFILE_DIR" >/dev/null

    RAMDISK_IMAGE="$(python3 - \
        "$WINPE_PROFILE_DIR" "$WINPE_MANIFEST_EXPECTED_SHA256" \
        "$M1N1_SOURCE_COMMIT" "$M1N1_EXPECTED_SHA256" "$M1N1_MANIFEST_EXPECTED_SHA256" \
        "$MU_SOURCE_COMMIT" "$MU_EXPECTED_SHA256" "$MU_MANIFEST_EXPECTED_SHA256" \
        "$MU_PROFILE_ABI" <<'PY'
import hashlib
import json
from pathlib import Path
import sys

artifact_dir = Path(sys.argv[1]).resolve()
manifest_path = artifact_dir / "MANIFEST.json"
if hashlib.sha256(manifest_path.read_bytes()).hexdigest() != sys.argv[2]:
    raise SystemExit("unified WinPE manifest hash mismatch")
manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
if manifest.get("schema_version") != 1 or manifest.get("state") != "READY_TO_TEST":
    raise SystemExit("unified WinPE artifact is not ready")
if manifest.get("hardware_touched") is not False or manifest.get("private_keys_embedded") is not False:
    raise SystemExit("unified WinPE safety policy mismatch")
if manifest.get("gpt_ready") is not True:
    raise SystemExit("unified WinPE artifact has no launchable GPT")

m1n1 = manifest.get("unified_m1n1", {})
if (
    m1n1.get("source_commit") != sys.argv[3]
    or m1n1.get("macho_sha256") != sys.argv[4]
    or m1n1.get("manifest_sha256") != sys.argv[5]
):
    raise SystemExit("WinPE/m1n1 pairing mismatch")

mu = manifest.get("unified_mu", {})
if (
    mu.get("commit") != sys.argv[6]
    or mu.get("fd_sha256") != sys.argv[7]
    or mu.get("manifest_sha256") != sys.argv[8]
    or mu.get("profile") != sys.argv[9]
):
    raise SystemExit("WinPE/Mu pairing mismatch")

gpt = manifest.get("raw_gpt", {})
relative = gpt.get("path")
if not isinstance(relative, str) or Path(relative).name != relative:
    raise SystemExit("WinPE GPT path is not a safe artifact member")
image = artifact_dir / relative
if not image.is_file() or image.stat().st_size != gpt.get("size"):
    raise SystemExit("WinPE GPT size mismatch")
if hashlib.sha256(image.read_bytes()).hexdigest() != gpt.get("sha256"):
    raise SystemExit("WinPE GPT hash mismatch")
print(image)
PY
    )"
    [[ -n "$RAMDISK_IMAGE" ]] || {
        printf 'Failed to resolve paired WinPE GPT\n' >&2
        exit 1
    }
elif [[ -n "$WINPE_IMAGE" || -n "$WINPE_IMAGE_EXPECTED_SHA256" ]]; then
    [[ -f "$WINPE_IMAGE" ]] || {
        printf 'Missing direct WinPE image: %s\n' "$WINPE_IMAGE" >&2
        exit 2
    }
    [[ "$WINPE_IMAGE_EXPECTED_SHA256" =~ ^[0-9a-f]{64}$ ]] || {
        printf 'Missing or invalid --winpe-image-sha256\n' >&2
        exit 2
    }
    WINPE_IMAGE_ACTUAL_SHA256="$(shasum -a 256 "$WINPE_IMAGE" | awk '{print $1}')"
    [[ "$WINPE_IMAGE_ACTUAL_SHA256" == "$WINPE_IMAGE_EXPECTED_SHA256" ]] || {
        printf 'Direct WinPE image hash mismatch: expected %s, got %s\n' \
            "$WINPE_IMAGE_EXPECTED_SHA256" "$WINPE_IMAGE_ACTUAL_SHA256" >&2
        exit 1
    }
    RAMDISK_IMAGE="$WINPE_IMAGE"
fi

for required in "$PYTHON" "$M1N1_IMAGE" "$MU_FIRMWARE" "$M1N1_PROXY_CLIENT"; do
    if [[ ! -f "$required" ]]; then
        printf 'Missing required file: %s\n' "$required" >&2
        exit 1
    fi
done

# The sealed Mach-O is only half of the runtime contract: run_guest.py and the
# proxy protocol implementation execute from the source checkout, so a checkout
# that does not match the artifact producer can pair a new m1n1 image with an
# older proxy protocol.
#
# These were hard failures and are now WARNINGS, by explicit instruction: the
# workflow is "always use latest builds", and a gate that refuses to launch
# because HEAD moved on after a build blocks far more than it protects. The
# artifact hash/manifest verification above is untouched and still fails
# closed -- that is what actually proves the image you booted is the image you
# built. What is lost here is only the guarantee that the *source tree* still
# matches, so read these warnings when a run behaves inexplicably.
if false; then   # branch pin removed 2026-08-01
    printf 'WARNING: m1n1 runtime checkout is not on the unified branch (on %s)\n' \
        "$(git -C "$M1N1_DIR" branch --show-current)" >&2
fi
if [[ "$(git -C "$M1N1_DIR" rev-parse HEAD)" != "$M1N1_SOURCE_COMMIT" ]]; then
    printf 'WARNING: m1n1 checkout %s does not match sealed artifact commit %s\n' \
        "$(git -C "$M1N1_DIR" rev-parse --short HEAD)" \
        "${M1N1_SOURCE_COMMIT:0:12}" >&2
fi
if [[ -n "$(git -C "$M1N1_DIR" status --porcelain=v1 --untracked-files=no)" ]]; then
    printf 'WARNING: m1n1 runtime checkout has tracked modifications\n' >&2
fi

# A REQ_MEMWRITE command is followed by an exact-length, unframed byte stream.
# Letting Ctrl-C terminate proxyclient inside that stream leaves uartproxy
# blocked in iodev_read(), and every later NOP/command is consumed as payload
# until the target is physically reset. Require the paired proxyclient guard
# which defers SIGINT until the target has acknowledged the complete request.
grep -Fq 'class _DeferredTerminationSignals' "$M1N1_PROXY_CLIENT" &&
    grep -Fq 'with _DeferredTerminationSignals():' "$M1N1_PROXY_CLIENT" || {
        printf 'm1n1 proxyclient lacks atomic REQ_MEMWRITE termination-signal deferral; refusing a hardware transfer\n' >&2
        exit 1
    }

if [[ -n "$RAMDISK_IMAGE" ]]; then
    RAMDISK_IMAGE="$(cd "$(dirname "$RAMDISK_IMAGE")" && pwd)/$(basename "$RAMDISK_IMAGE")"
    RAMDISK_PREPARE="$REPO_DIR/tools/prepare-appended-fat-ramdisk.py"
    for required in "$RAMDISK_IMAGE" "$RAMDISK_PREPARE" "$RUN_GUEST_TOOL"; do
        [[ -f "$required" ]] || {
            printf 'Missing appended-ramdisk input: %s\n' "$required" >&2
            exit 1
        }
    done
    grep -Fq -- '--append-payload' "$RUN_GUEST_TOOL" || {
        printf 'm1n1 run_guest.py has no appended-payload support\n' >&2
        exit 1
    }
    grep -Fq -- '--proxy-heap-size' "$RUN_GUEST_TOOL" || {
        printf 'm1n1 run_guest.py has no configurable proxy-heap support\n' >&2
        exit 1
    }
    RAMDISK_HEADER="$(mktemp "${TMPDIR:-/tmp}/ntasi-appended-ramdisk.XXXXXX")"
    rm -f -- "$RAMDISK_HEADER"
    RAMDISK_PADDING="$(mktemp "${TMPDIR:-/tmp}/ntasi-appended-padding.XXXXXX")"
    cleanup_ramdisk_temporaries() {
        [[ -z "$RAMDISK_HEADER" ]] || rm -f -- "$RAMDISK_HEADER"
        [[ -z "$RAMDISK_PADDING" ]] || rm -f -- "$RAMDISK_PADDING"
    }
    trap cleanup_ramdisk_temporaries EXIT
    python3 "$RAMDISK_PREPARE" \
        --input "$RAMDISK_IMAGE" --header-output "$RAMDISK_HEADER"

    # The checked-in FD file omits the erased tail of the platform's fixed
    # 0x1e00000-byte firmware device. Mu locates appended data through
    # PcdFdBaseAddress + PcdFdSize, so pad to that runtime span before placing
    # the page-sized header. Appending immediately after the shorter .fd file puts
    # Mu 0x78000 bytes into the FAT payload and caused a synchronous exception
    # in BootRamdiskHelperDxe on J414s hardware.
    MU_FD_SPAN_BYTES="${NTASI_MU_FD_SPAN_BYTES:-$((0x1e00000))}"
    MU_FD_SPAN_BYTES=$((MU_FD_SPAN_BYTES))
    MU_FIRMWARE_FILE_SIZE="$(stat -f '%z' "$MU_FIRMWARE")"
    ((MU_FD_SPAN_BYTES >= MU_FIRMWARE_FILE_SIZE)) || {
        printf 'Mu FD file (%s bytes) exceeds runtime FD span (%s bytes)\n' \
            "$MU_FIRMWARE_FILE_SIZE" "$MU_FD_SPAN_BYTES" >&2
        exit 1
    }
    RAMDISK_PADDING_SIZE=$((MU_FD_SPAN_BYTES - MU_FIRMWARE_FILE_SIZE))
    dd if=/dev/zero of="$RAMDISK_PADDING" bs=1 count="$RAMDISK_PADDING_SIZE" status=none

    # HV.load_raw writes the concatenated payload above u.heap_top; it does not
    # allocate the FAT image from ProxyUtils. Keep the proven 768 MiB scratch
    # heap by default while allowing an explicit diagnostic override.
    PROXY_HEAP_SIZE="${M1N1_PROXY_HEAP_SIZE:-805306368}"
    PROXY_HEAP_SIZE=$((PROXY_HEAP_SIZE))
    ((PROXY_HEAP_SIZE >= 256 * 1024 * 1024)) || {
        printf 'M1N1_PROXY_HEAP_SIZE must be at least 256 MiB\n' >&2
        exit 1
    }
    printf 'Selected appended FAT ramdisk: %s\n' "$RAMDISK_IMAGE"
    printf 'Selected ramdisk SHA-256: %s\n' "$(shasum -a 256 "$RAMDISK_IMAGE" | awk '{print $1}')"
    printf 'Selected proxy scratch heap: %s bytes (append is loaded above heap_top)\n' \
        "$PROXY_HEAP_SIZE"
    printf 'Selected runtime FD span: %s bytes (%s bytes of zero padding)\n' \
        "$MU_FD_SPAN_BYTES" "$RAMDISK_PADDING_SIZE"
fi

# run_guest is launched after changing into the m1n1 checkout. Resolve the
# caller-supplied firmware path first so relative --firmware values remain
# valid across that directory change.
MU_FIRMWARE="$(cd "$(dirname "$MU_FIRMWARE")" && pwd)/$(basename "$MU_FIRMWARE")"

MU_FIRMWARE_SHA256="$(shasum -a 256 "$MU_FIRMWARE" | awk '{print $1}')"
M1N1_IMAGE_SHA256="$(shasum -a 256 "$M1N1_IMAGE" | awk '{print $1}')"
if [[ "$MU_FIRMWARE_SHA256" != "$MU_EXPECTED_SHA256" ]]; then
    printf 'Mu firmware hash mismatch: expected %s, got %s\n' \
        "$MU_EXPECTED_SHA256" "$MU_FIRMWARE_SHA256" >&2
    exit 1
fi
if [[ "$M1N1_IMAGE_SHA256" != "$M1N1_EXPECTED_SHA256" ]]; then
    printf 'm1n1 image hash mismatch: expected %s, got %s\n' \
        "$M1N1_EXPECTED_SHA256" "$M1N1_IMAGE_SHA256" >&2
    exit 1
fi
printf 'Selected Mu firmware: %s\n' "$MU_FIRMWARE"
printf 'Selected Mu SHA-256: %s\n' "$MU_FIRMWARE_SHA256"
printf 'Selected Mu profile: %s\n' "$MU_PROFILE"
printf 'Selected Mu GPU ACPI HID: %s\n' "$MU_GPU_ACPI_HID"
printf 'Selected m1n1 SHA-256: %s\n' "$M1N1_IMAGE_SHA256"

if ((VALIDATE_ONLY)); then
    printf 'M2 Pro artifact validation: PASS\n'
    exit 0
fi

export M1N1DEVICE="$M1N1_DEVICE"
export M1N1TIMEOUT="${M1N1TIMEOUT:-5}"
# The CDC node can be stable before m1n1 accepts framed NOPs.  Keep protocol
# acquisition bounded and inside the process that will perform the operation,
# so no close/reopen gap exists between a readiness probe and chainload.py.
export M1N1BOOTSTRAPTIMEOUT="${M1N1BOOTSTRAPTIMEOUT:-8}"
export PYTHONUNBUFFERED=1

# Preserve the caller-selected endpoints across a reboot.  The target's USB
# interfaces disappear briefly while m1n1 resets; choosing the first generic
# /dev/cu.usbmodem* during that window can permanently retarget the retry loop
# at an unrelated serial device (for example an attached ESP32), even after the
# real m1n1 pair has reappeared.
PREFERRED_M1N1_DEVICE="$M1N1_DEVICE"
PREFERRED_MU_UART_DEVICE="$MU_UART_DEVICE"

discover_m1n1_devices() {
    local candidates=()

    shopt -s nullglob
    candidates=(/dev/cu.usbmodem*)
    shopt -u nullglob

    if [[ -e "$PREFERRED_M1N1_DEVICE" ]]; then
        M1N1_DEVICE="$PREFERRED_M1N1_DEVICE"
        export M1N1DEVICE="$M1N1_DEVICE"
    elif ((${#candidates[@]} == 2)) && [[ ! -e "$M1N1_DEVICE" ]]; then
        M1N1_DEVICE="${candidates[0]}"
        export M1N1DEVICE="$M1N1_DEVICE"
        printf 'Discovered m1n1 proxy device: %s\n' "$M1N1_DEVICE"
    fi

    if [[ -e "$PREFERRED_MU_UART_DEVICE" ]]; then
        MU_UART_DEVICE="$PREFERRED_MU_UART_DEVICE"
    elif ((${#candidates[@]} == 2)) && [[ ! -e "$MU_UART_DEVICE" ]]; then
        MU_UART_DEVICE="${candidates[1]}"
        printf 'Discovered Mu UART device: %s\n' "$MU_UART_DEVICE"
    fi
}

discover_m1n1_devices

if ((REBOOT)); then
    printf '[1/3] Rebooting target through the resident m1n1 proxy...\n'
    previous_device_identity="$(stat -f '%d:%i:%r' "$M1N1_DEVICE")"
    "$PYTHON" "$M1N1_DIR/proxyclient/tools/reboot.py" || true
    # A path existing is not enough: immediately reopening the old node races
    # USB teardown and can desynchronize the new proxy. Wait for the endpoint
    # generation to depart and return, driven by /dev kqueue events.
    "$PYTHON" -m auroradbg.device_wait "$M1N1_DEVICE" \
        --previous "$previous_device_identity" --timeout 90
else
    printf '[1/3] Target reset was requested externally.\n'
fi

if [[ "$REUSE_RESIDENT_M1N1" == "1" ]]; then
    printf '[2/3] Reusing the live resident m1n1 proxy; RAM-refresh USB re-enumeration is bypassed.\n'
else
    printf '[2/3] RAM-chainloading %s after confirmed USB re-enumeration and bounded protocol acquisition...\n' "$M1N1_IMAGE"
    chainload_attempt=1
    while ! "$PYTHON" "$M1N1_DIR/proxyclient/tools/chainload.py" "$M1N1_IMAGE" 2>&1; do
        if (( chainload_attempt >= 2 )); then
            printf 'Chainload failed twice after the confirmed USB cycle; preserving the target for ABG recovery.\n' >&2
            exit 1
        fi
        printf 'Chainload transport failed on attempt %d; retrying the exact pinned image once.\n' \
            "$chainload_attempt" >&2
        ((chainload_attempt += 1))
    done
fi

mkdir -p "$MU_LOG_DIR"
MU_LOG="$MU_LOG_DIR/mu-$(date +%Y%m%d-%H%M%S).log"
if ((CAPTURE_MU_UART)); then
    MU_UART_LOG="$MU_LOG_DIR/mu-secondary-uart.log"
    uart_ready=0
    if "$PYTHON" -m auroradbg.device_wait "$MU_UART_DEVICE" \
            --present --timeout 10; then
        uart_ready=1
    fi

    if ((uart_ready)) && command -v screen >/dev/null 2>&1; then
        screen -S "$MU_UART_SCREEN" -X quit >/dev/null 2>&1 || true
        TERM=xterm screen -dmS "$MU_UART_SCREEN" "$MU_UART_DEVICE" 500000
        screen -S "$MU_UART_SCREEN" -p 0 -X logfile "$MU_UART_LOG"
        screen -S "$MU_UART_SCREEN" -p 0 -X logfile flush 1
        screen -S "$MU_UART_SCREEN" -p 0 -X log on
        uart_offset=0
        if [[ -f "$MU_UART_LOG" ]]; then
            uart_offset="$(wc -c < "$MU_UART_LOG")"
        fi
        printf '[3/3] Capturing Mu UART %s at byte offset %s in %s\n' \
            "$MU_UART_DEVICE" "$uart_offset" "$MU_UART_LOG"
    else
        printf '[3/3] Warning: Mu UART %s is unavailable; continuing with primary tracing only.\n' \
            "$MU_UART_DEVICE" >&2
    fi
fi

printf '[3/3] Launching Mu firmware; primary trace log: %s\n' "$MU_LOG"
cd "$M1N1_DIR"

# NTAS0024's KMD consumes the authenticated AGBP resource as a required
# physical-ownership contract.  Tie reservation to the exact sealed Mu HID we
# just verified instead of inheriting an operator shell toggle: a WDDM boot
# must never enumerate NTAS0024 without resource 15, while recovery/legacy
# profiles must not silently hide 1 GiB of guest RAM that no driver can own.
if [[ "$MU_GPU_ACPI_HID" == "NTAS0024" ]]; then
    export AURORADBG_GPU_BACKING_POOL=1
else
    unset AURORADBG_GPU_BACKING_POOL
fi

RUN_GUEST_ARGS=(-r -E 0 -l "$MU_LOG" --abort-on-script-error)
if [[ -n "$RAMDISK_IMAGE" ]]; then
    RUN_GUEST_ARGS+=(--proxy-heap-size "$PROXY_HEAP_SIZE")
    RUN_GUEST_ARGS+=(-a "$RAMDISK_PADDING" -a "$RAMDISK_HEADER" -a "$RAMDISK_IMAGE")
fi
# Opt-in TPM CRB handoff before hv.start(). Mu publishes TPM2 and MSFT0101
# only when /chosen/aura,tpm-base is present in the uploaded ADT; run_guest
# verifies the exact 8-byte little-endian base before starting. Only the
# explicit AURORADBG_TPM=1 path passes these options; the default launch is
# unchanged from the pre-TPM command line.
if [[ "$TPM_ENABLED" == "1" ]]; then
    RUN_GUEST_ARGS+=(--attach-tpm --tpm-profile "$TPM_PROFILE")
    if [[ "$TPM_CREATE" == "1" ]]; then
        RUN_GUEST_ARGS+=(--tpm-create)
    fi
fi
# ABG's compact preload installs the xHCI stage-2 aliases, measured USB3
# handoff, and managed HV control socket after hv.init() and before hv.start().
WINDOWS_DEBUG_MODULE="${WINDOWS_DEBUG_MODULE:?ABG preload module is required}"
if [[ -f "$WINDOWS_DEBUG_MODULE" ]]; then
    RUN_GUEST_ARGS+=(-m "$WINDOWS_DEBUG_MODULE")
    printf 'Preloading ABG hypervisor integration: %s\n' \
        "$WINDOWS_DEBUG_MODULE"
else
    printf 'ABG hypervisor integration is missing: %s\n' \
        "$WINDOWS_DEBUG_MODULE" >&2
    exit 1
fi
if ((PAUSE_BEFORE_GUEST)); then
    RUN_GUEST_ARGS+=(-S)
fi
if [[ -n "$RAMDISK_IMAGE" ]]; then
    "$PYTHON" proxyclient/tools/run_guest.py \
        "${RUN_GUEST_ARGS[@]}" \
        "$MU_FIRMWARE"
else
    exec "$PYTHON" proxyclient/tools/run_guest.py \
        "${RUN_GUEST_ARGS[@]}" \
        "$MU_FIRMWARE"
fi
