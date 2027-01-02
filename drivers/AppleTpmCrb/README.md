# AppleTpmCrb

Shared TPM 2.0 Command Response Buffer (CRB) wire contract, host-side TPM
engine transport, and cross-repository parity test suite shared across Glass,
`m1n1`/Aura (`src/hv_tpm.c`), and Project Mu (`AuraTpmCrbAcpi.h`).

> **Not a Windows kernel driver:** Windows binds its inbox `tpm.sys` directly
> to the Project Mu `TPM2` ACPI table and `ACPI\MSFT0101` device backed by
> Aura/m1n1's EL2 CRB locality 0 register page. Accordingly, `AppleTpmCrb` has
> no `.sys` binary or `.inx` file and is **absent from `tools/driver list`**
> (its host suite runs via `tests/run-platform-host-tests.sh` and directly).

## Overview & Wire Contract

Three independent components must agree on every byte of the emulated TPM 2.0
CRB device:

1. **Guest / EL2 device (`m1n1` `src/hv_tpm.c`):** Implements the 4 KiB CRB
   locality 0 register page (`0x000`–`0x080`, `INTF_ID = 0x00024011`: CRB type
   1, version 1, `CapCRB`, `InterfaceSelector = CRB`, locality 0 only),
   validates guest command framing, and raises `HV_TPM` proxy events.
2. **Firmware (Project Mu):** Publishes the 52-byte revision 4 `TPM2` ACPI
   table (`StartMethod = 7`, `AddressOfControlArea = locality_base + 0x40`) and
   the `MSFT0101` ACPI device with a 48-byte `QWordMemory` `_CRS` template
   covering the 4 KiB locality page.
3. **Host transport (`host/tpm_host.py`):** Imported by `m1n1`'s
   `proxyclient/m1n1/hv/tpm.py` to lock the NV profile (`TpmProfile`), execute
   raw TPM 2.0 commands against `swtpm` (`SwtpmEngine`) or the Microsoft TPM
   2.0 reference simulator (`MssimEngine`), and fail closed with a well-formed
   10-byte `TPM_RC_FAILURE` (`0x00000101`) response on any engine, socket, or
   framing error.

## Architecture / Layout

- `AppleTpmCrbCore.{c,h}`: Pure-C11 (zero WDK/OS dependencies) normative
  constants, CRB/ACPI builders (`ntasi_tpm_control_area`,
  `ntasi_tpm_acpi_build_tpm2`, `ntasi_tpm_acpi_build_crs`), wire frame checks
  (`ntasi_tpm_cmd_frame_check`, `ntasi_tpm_rsp_frame_check`,
  `ntasi_tpm_failure_frame`, `ntasi_tpm_backend_finalize`), and liveness probe
  builder (`TPM2_GetCapability(TPM_PT_MANUFACTURER)`).
- `host/tpm_host.py`: Python stdlib-only host TPM engine transport and NV store
  manager.
- `tests/AppleTpmCrbCoreTests.c`: C11 wire/ACPI core tests.
- `tests/test_tpm_host.py`: Python host transport & fail-closed tests.
- `tests/check_hv_tpm_parity.py`: Cross-checks constants and framing against
  `<m1n1>/src/hv_tpm.c` (via `M1N1_TPM_SOURCE` or sibling `../../../m1n1`;
  skipped cleanly when no `m1n1` checkout is present).
- `tests/check_tpm_constants.py`: Cross-checks Project Mu's
  `AuraTpmCrbAcpi.h` (via `MU_ROOT` or sibling `../../../mu`; skipped cleanly
  when no Mu checkout is present).

## Test

`AppleTpmCrb` is not listed in `tools/driver list`; run its host suite directly
or via the repo-wide test runners:

```sh
# Full C11 (plain + ASan/UBSan), Python host transport, and optional m1n1/Mu parity tests:
drivers/AppleTpmCrb/tests/run-host-tests.sh

# With explicit cross-repo parity sources:
M1N1_TPM_SOURCE=/path/to/m1n1/src/hv_tpm.c \
MU_ROOT=/path/to/mu \
  drivers/AppleTpmCrb/tests/run-host-tests.sh

# Repo-level contract test & platform host suite:
python3 -m unittest tests/test_apple_tpm_crb_contract.py
tools/driver test all
```
