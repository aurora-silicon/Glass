# AppleSepAttest

Universal Apple Silicon read-only Secure Enclave Processor (SEP) attestation KMDF 1.33 driver (`1.0.0.2` in `AppleSepAttest.inx`) and CLI collector (`cli/aurora_attest.c`, built as `aurora-attest.exe`).

## Windows-Visible Contract

- **ACPI binding:** `ACPI\AURASEC0` (`\_SB.SEC0`, published by Mu `AuraSecBootPublisher` with a 368-byte CRC32-authenticated `'SEC1'` handoff blob).
- **Device surface:** `\\.\AuroraSepAttest` and `GUID_DEVINTERFACE_APPLE_SEP_ATTEST` (`{8e4a9c31-7b25-4d86-a3c1-5e72f908d41b}`, defined in `AppleSepAttestIoctl.h`), restricted to `SYSTEM` and `Administrators` (`SDDL_DEVOBJ_SYS_ALL_ADM_ALL` / `D:P(A;;GA;;;SY)(A;;GA;;;BA)`).
- **IOCTLs (`AppleSepAttestIoctl.h`, all `METHOD_BUFFERED`, `FILE_READ_ACCESS`):** `IOCTL_AURORA_ATTEST_GET_HANDOFF`, `GET_INFO`, `READ_MBL`, `READ_LPOL`, `READ_PNON`, `OSKA_DAK`, `SYSKEY_PUB`, and `SYSKEY_CERT`.
- **Transport:** Brokers strictly read-only attestation queries to Aura EL2 via `AURA_WIN_SECBOOT_HVC_CALL` (`"AURSEC\0\0"`).
- **CLI collector:** `cli/aurora_attest.c` (`aurora-attest.exe`) fetches status, boot measurement event log, and signed SEP attestation quotes from Windows user mode.

## Status & Supported Hardware

- **Hardware-verified:** `j813` (`T8142` M5), `j516c` (`T6031` M3 Max), and `j514s` (`T6030` M3 Pro) end-to-end with Mu UEFI Secure Boot + Measured Boot (`OP_LOCK` verified).
- **Built / universal scaffolding:** Uses the SoC-agnostic `'SEC1'` handoff and EL2 hypercall ABI across Apple M-series Macs supported by `aura` and `mu`.

## Safety Constraints

- Strictly read-only: mutating hypercalls (`OP_EXTEND`, `OP_LOCK`) are never exposed or invoked from Windows.
- Validates the `'SEC1'` handoff magic, version, bounds, and CRC32 before enabling IOCTL dispatch.

## Build

```sh
WDK_ROOT=/path/to/wdk-arm64-26100.6584/package/c \
SDK_ROOT=/path/to/windows-sdk-cpp-26100.6584/package/c \
OUT_DIR=/path/to/out \
  drivers/AppleSepAttest/build-macos.sh
# or:
tools/driver build sep-attest
```
