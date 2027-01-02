# G17G device parameters (GET_PARAMS escape): failure model (written before the C)

Scope: `drivers/AppleAgxWddm/core/agxw_agx3_params.{h,c}` *(formerly `agxw_g17_params.{h,c}`)*, the WDK-free builder of
the 616-byte `drm_asahi_params_global` the KMD returns from the GET_PARAMS escape
on a G17 render-only adapter, the adapter identity derived from it, and the shared
escape validator (`core/agxw_contract.c`). Reference: public Linux
`e50ba38b24140fc0751b811ea093c8f843bcec76` (`file.rs` get_params, `m5/drm.rs`
`M5DrmGpu::get_params`/`user_range`, `gpu.rs` `feature_flags`, `regs.rs`
`get_g17_id`/`split_core_masks`/`gpu_revision`, `memacct.rs` limits) and the
struct layout of Mesa `cd05d39` `include/drm-uapi/asahi_drm.h`. Consumer: the
D3DKMT winsys at Mesa `6688bd96dc5` (`agx_device_d3dkmt.c`, `agx_d3dkmt_core.c`).

Each item names how the KMD's bytes could be wrong and the check that catches it.

## Layout

1. The KMD struct is not Mesa's: a field at the wrong offset or width, missing
   tail padding, or a 592-byte block where the winsys requires 616. Check: the C
   replay includes Mesa cd05d39's `asahi_drm.h` and asserts sizeof and every
   offset of `struct drm_asahi_params_global` equal the KMD struct's; the Rust
   reference writes the e50ba38 struct byte-for-byte; run.py checks the two
   headers' struct bodies are identical once comments are stripped.
2. Endianness or padding garbage: bytes the builder never writes are stack
   garbage. Check: the replay pre-fills the output with a pattern; the builder
   must write all 616 bytes (every byte is compared with the reference).

## Values from the measured identity

3. Revision taken from the wrong nibble or byte of `ID_VERSION`, or the Rust
   enum discriminant confused with `GpuRevisionID` (1..6) instead of
   `GpuRevision` (0x00, 0x01, 0x10, 0x11, 0x20, 0x21). Check: every revision
   byte 0..255 (six accepted, the rest refused) against the reference.
4. Dies, clusters and cores decoded from the wrong byte of `ID_COUNTS_1`, or
   clusters not multiplied by dies. Check: sweeps of each byte, both engines.
5. `split_core_masks`: wrong shift direction, the carry from the next register
   dropped, `num_cores == 32` (Rust `checked_shr(32)` is 0 and
   `checked_shl(0)` is the identity; C `>> 32` is undefined), masks wider than
   the core count not trimmed, leftover bits not refused. Check: random and
   edge masks for 1..32 cores and 1..96/cores clusters, UBSan.
6. Validation order and coverage: cores 0 or > 32, cores x clusters > 96,
   leftover mask bits, unknown revision, more than 64 clusters (the
   `core_masks` slot write fails with EIO). A KMD that accepts what Linux
   refuses would publish a device Linux never would. Check: refusal parity on
   every case (the C refuses exactly when Rust returns an error).
7. Measured values replaced by constants (e.g. one cluster, mask 0x3ff), or
   constants replaced by measured values (generation from the ID family).
   Check: cases with 1, 2 and 3 clusters and 8/10/other core counts.

## Constants and policy

8. `gpu_generation` 17, `gpu_variant` 'G', `chip_id` 0x8142,
   `max_frequency_khz` 0, `usc_generation` 3, `gpu_hal_generation` 300,
   `max_commands_per_submission` 1 (m5 overrides file.rs's 64),
   `max_attachments` 16, `command_timestamp_frequency_hz` 1e9, `vm_end`
   2^42 - 0x8000. Any drift. Check: field-by-field equality with the Rust.
9. Features: Linux computes VM_STATUS | VM_STATUS_MIRROR (supports_vm_status),
   no INDEPENDENT_QUEUES (no queue_limits), SOFT_FAULTS (module default
   fault_control 0xb). The KMD must report only what it implements: no
   VM_STATUS group exists in the escape, so those two bits are cleared;
   SOFT_FAULTS is kept as Linux m5 reports it. A KMD that sets EXACT_PRIOR,
   PER_COMMAND_INPUT_SYNCS or any other bit lies to Mesa. Check: the features
   word is a documented difference with one exact expected value.
10. VA fields that differ from Linux's: `vm_start`, `vm_end` and
   `vm_kernel_min_size` must equal Linux's (0x4000, 2^42 - 0x8000, 512 MiB),
   so Mesa reserves and binds the same addresses on both (the zero and scratch
   pages at 4 GiB). The KMD's fixed driver range is not a params field: the
   contract core names it (integration/agx-wddm-g17-va proves the KMD and the
   winsys refuse it). Check: field-by-field equality with the Rust, and the
   profile's user window is the published one; Mesa cd05d39's
   own `agx_m5_va_layout()` (agx_m5_va.h) must accept the KMD's values with the
   M5 shader base, and its driver window must contain the KMD's driver range
   and sit below the data window (0x40_0000_0000).
11. Memory limits that the KMD does not enforce: Linux reports 67 % / 50 % of
   RAM from its ledger; the G17 KMD has no committed-memory ledger (VidMm owns
   residency), so both are 0 ("no driver limit"). Check: documented
   difference with expected value 0 for every RAM size the reference is run
   with.

## Publication and the escape

12. The identity disagrees with the params (the winsys refuses the adapter):
   chip, generation, variant, revision, features or `params_blob_size` taken
   from a different source than the params. Check: the identity is derived
   from the built params by one core function and compared field by field.
13. The shared escape validator still demands 592 bytes for GET_PARAMS (every
   G17 escape refused) or now accepts sizes other than 592/616, or reports a
   `required` size other than the one asked for. Check: replay runs
   `agxw_escape_validate` for 0, 591, 592, 593, 615, 616, 617 and a blob one
   byte short.
14. A 592-byte request answered on a G17 adapter (or 616 on G14): the KMD must
   require `payload_size == identity.params_blob_size`. Covered by the WDK build
   only (km glue); named here.
15. Params published before the measured identity exists, or after a failed
   boot. The km glue builds them only after `AgxwG17BootSession` succeeded and
   before `Started`; GET_PARAMS refuses with ENODEV until then. WDK build only.
16. GET_POOL on G17: the winsys never issues it (no AGXW_ESC_GET_POOL user at
   Mesa 6688bd96dc5); it stays refused (no backing pool on the aperture-only
   path).

## Harness

17. The harness proves nothing: Linux sources not pinned (SHA-256 of every
   `git show`), excerpts edited (compared line-for-line with the pinned files),
   too few cases, or a comparison that cannot fail. Check: minimum case
   counts, every documented difference has an exact expected value, and
   mutation testing (one plausible mistake per field family must be caught).
