# ARM64 console loader validation

## Failure model (recorded before the artifact gate)

- The build can produce valid ARM64 machine code that Windows rejects before entry because the console subsystem version is 10.0. Inspect the final executable optional header, not source text or link-command substrings.
- Fixing the console client could accidentally downgrade native driver headers. Check the separately linked SYS keeps NATIVE 10.0 and OS 10.0; require CONSOLE 6.2 and OS 10.0 only for the EXE.
- A wrong architecture, truncated PE header, or non-executable output could make a superficial version check pass. Validate DOS/PE signatures, complete optional header and section table, ARM64/PE32+, executable characteristic, and an entry point in an executable section.
- A stale output could pass unrelated source checks. Emit SHA-256 and actual header fields for every final artifact and the gate itself. Run the real build and retain the generated receipt.
- Missing base relocations alone must not reject a fully position-independent EXE. The physically executed CPU client and verifier have zero base relocations. Record that directory without inventing an anchor.
- A successful process launch does not qualify CPU scaling or Wi-Fi. The CPU client test ran without an admitted device; the Wi-Fi correction inherits loader evidence and still needs its own Windows execution and radio tests.

## Physical regression reproduced

On J813 Windows, the original CPU client and catalog verifier failed before entry with 0xC000007B and empty output. Relinking each frozen object with OS 10.0 preserved and CONSOLE 6.2 changed exactly file bytes 192 (10 to 6) and 194 (0 to 2). Every other byte, including imports, sections and relocations, was identical.

The corrected CPU client *(a historical Nov 2026 `AppleCpuFreq` / `AURA8142` diagnostic client, since superseded by the Primitive INF `AppleCpuFreqPep` driver and retired in `mu#149`)* executed and returned the expected JSON error `no admitted AURA8142 device`, Win32 259, exit 1. The corrected verifier passed signed catalog/member and embedded SYS verification, and rejected unsigned CAT, altered INF and altered SYS. Loaded AppleSerial and AppleNvme drivers use native subsystem 10.0; that version remains unchanged.

The original local receipt from the 2026-11-06 J813 run was not committed in-tree; run the normal native build to reproduce fresh PE receipts, and verify any candidate console executable (or confirm rejection of a `CONSOLE 10.0` binary) with `tools/internal/driver/verify-windows-arm64-pe.py --kind console --receipt <new-json> <exe>`.

Primary format references: [Microsoft /SUBSYSTEM](https://learn.microsoft.com/en-us/cpp/build/reference/subsystem-specify-subsystem?view=msvc-170) (ARM console baseline 6.2) and [PE format](https://learn.microsoft.com/en-us/windows/win32/debug/pe-format). The two-byte Windows A/B supplies the runtime proof for this change.
