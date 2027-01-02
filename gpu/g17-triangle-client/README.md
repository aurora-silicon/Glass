# g17-triangle-client

A Windows ARM64 console program that drives **one J813 (Apple M5, G17) render
job through the real WDDM path of AppleAgxWddm** and judges the result against
the Linux hardware output. It uses only the D3DKMT thunks a user-mode driver
would use: adapter, device, paging queue, GPU-VA reservations, allocations
mapped at fixed VAs, one virtual-addressing context, one ADM1 DMA buffer and
one monitored fence. Until the Honeykrisp port runs on Windows, the GPU memory
content is the user-side pages of the triangle captured on Linux (the private
`m5-graphics.bin` bundle).

Read `FAILURE-MODEL.md` first: it lists how this client could pass falsely or
fail confusingly, and what each step does about it.

## What it does

1. Self-tests SHA-256, reads and validates the bundle (`agxw_g17_bundle_parse`,
   then SHA-256 must be `915c3c1e…708c`), builds the allocation plan and the
   submit bytes.
2. Finds the adapter: every `D3DKMTEnumAdapters2` adapter is printed; the one
   used must carry the AGXW identity (`KMTQAITYPE_UMDRIVERPRIVATE`) **and** be
   the adapter `ACPI\AURA8170\0` opens to (cfgmgr32 interface path →
   `D3DKMTOpenAdapterFromDeviceName`) or have a driver description containing
   `Apple M5 GPU`. Not exactly one: exit 3.
3. `D3DKMTCreateDevice`, `D3DKMTCreatePagingQueue`.
4. For the bundle's 35 contiguous same-permission runs (334 × 16 KiB pages):
   reserve the merged 64 KiB envelopes (30 reservations) at their exact base,
   create one allocation per run (64 KiB-rounded, `agxw_alloc_private` v1,
   flags 0 = write-combined and CPU-visible, `align_log2 = 16`), make every
   allocation resident, fill through `D3DKMTLock2`, verify every byte back
   through the mappings, check the 16 output pages read `0xa5`, then
   `D3DKMTMapGpuVirtualAddress` each run at its bundle VA (RO runs with
   `Write = 0`; runs inside the USC window `[0x100_0000_0000, +4 GiB)` with
   `Execute` and `AGXW_VAPROT_USC`). The returned VA must equal the request.
5. A 64 KiB DMA-buffer allocation at `0x40_0000_0000` (GPU read-only) holds
   the 472 submit bytes: `agxw_dma_header` (ADM1, 16, 456, 0), then
   `ntasi_kmd_uapi_cmd_header` (RENDER, 448, 0xffff, 0xffff), then the
   448-byte `agxw_g17_uapi_cmd_render` filled exactly like `replay.c`
   `triangle_uapi()`.
6. `D3DKMTCreateContextVirtual` (node 0, affinity 1, `agxw_context_private`
   v1: priority MEDIUM, flags 0, `usc_exec_base = 0x100_0000_0000`) and a
   monitored fence.
7. `D3DKMTSubmitCommand` (Commands = DMA VA, CommandLength = 472, private data
   `agxw_submit_private_v5`: READ_SET | CLEAN_SET | HOST_WRITES_RELEASED, the
   mapped runs as read ranges and again as clean ranges, no syncs, no result
   allocation), then `D3DKMTSignalSynchronizationObjectFromGpu(fence, 1)`.
8. Bounded wait (default 10 s) via `D3DKMTWaitForSynchronizationObjectFromCpu`
   with an event, read back the 16 output pages, classify them
   (untouched/partial/written), run `agxw_g17_triangle_check` (expected
   18432/47104/0/0) and SHA-256 (Linux: `ce4e527e…0a13`).
9. Writes `triangle.rgba` and `receipt.json`, **then** tears down, then
   rewrites the receipt with the teardown statuses. After a timeout there is
   no explicit teardown.

## Build (macOS host)

    make            # build/g17-triangle-client-arm64.exe
    make check      # + PE machine/subsystem and import audit
    make host-test  # offline checks -> build/result.json
    make get-params-test  # --get-params vs a mock KMD -> build/get-params-e2e/result.json
    make all-checks

The client has no C runtime: own entry point (`g17tc_entry`), own
`memcpy`/`memset`/`memcmp`/`memmove` (`src/g17tc_rt.c`), import libraries
generated from `src/kernel32.def` and `src/shell32.def`. `make check` fails if
anything but `kernel32.dll` and `shell32.dll` is imported; `gdi32.dll`
(D3DKMT) and `cfgmgr32.dll` (PnP) are loaded with `LoadLibraryW`.

Toolchain: llvm-mingw at `$(TOOLCHAINS)/llvm-mingw/bin` (default
`~/toolchains`, as `gpu/vkprobe`) when present; otherwise Homebrew LLVM
(`/opt/homebrew/opt/llvm/bin`: clang, lld, llvm-dlltool) with the Homebrew
mingw-w64 headers. The build prints which one it used.

Host-test inputs (read in place, never copied into the repo): `BUNDLE=`,
`LINUX_RGBA=` (local capture bundle paths), and `LINUX_TREE=` for `asahi_drm.h`
(skipped, not failed, when absent). `make host-test TRANSLATE=1`
also parses the payload with the helper-owned `agxw_agx3_translate.c`
(opt-in because that file is being edited elsewhere).

## Run on the J813 guest

Copy `build/g17-triangle-client-arm64.exe` and the bundle
(`m5-25g76-graphics.bin`, private: keep it out of shared locations) to the
guest, then from an elevated or normal console:

    g17-triangle-client-arm64.exe --bundle C:\aurora\m5-graphics.bin --dry-run --out C:\aurora\g17
    g17-triangle-client-arm64.exe --list-adapters
    g17-triangle-client-arm64.exe --bundle C:\aurora\m5-graphics.bin --out C:\aurora\g17 > C:\aurora\g17\log.jsonl
    g17-triangle-client-arm64.exe --bundle C:\aurora\m5-graphics.bin --repeat 32 --out C:\aurora\g17 > C:\aurora\g17\log.jsonl
    g17-triangle-client-arm64.exe --get-params --out C:\aurora\g17-params > C:\aurora\g17-params\log.jsonl

`--dry-run` touches no GPU object (bundle, plan, submit bytes, advisory
validator verdicts; receipt `result: "dry_run"`). `--list-adapters` performs
discovery only (no receipt). The `--out` directory must exist.

Options:

- `--bundle PATH` (required except for `--list-adapters`)
- `--out DIR` (default `.`): `receipt.json`, `triangle.rgba` (and
  `triangle-fail.rgba` with `--repeat`)
- `--timeout-ms N` (default 10000, max 120000): every wait is bounded by it
- `--map exact|block64` (default `exact`): `block64` maps whole 64 KiB blocks
  (30 allocations, 0xf8000 extra zero bytes mapped, no RO/RW mixing) for a
  driver/VidMm that refuses 16 KiB-aligned map bases
- `--submit-version 5|1` (default 5): 1 sends the 24-byte header only
- `--dma-va HEX` (default `0x4000000000`, 64 KiB aligned)
- `--pnp ID` (default `ACPI\AURA8170\0`), `--description TEXT` (default
  `Apple M5 GPU`). **Unified J813 boots:** the default `ACPI\AURA8170\0` was
  the legacy render-only node and does not exist on unified boots; pass
  `--pnp ACPI\AURA8171\0` (J813 `_CID`) or `--pnp ACPI\AURAAGX0\0` (canonical
  unified `_HID`).
- `--ro-as-rw`: map RO runs writable (recorded fidelity downgrade)
- `--no-exec`: no `Execute`/`AGXW_VAPROT_USC` on USC-window runs
- `--repeat N` (1..64, default 1): run the job N times on the same device;
  1 is the single run with an unchanged receipt (see below)

## Read-only GET_PARAMS (`--get-params`)

    g17-triangle-client-arm64.exe --get-params --out DIR [--pnp ID] [--description TEXT]

Reads back what the live KMD tells the Honeykrisp D3DKMT winsys before it
creates a device, and nothing else (`agx_d3dkmt_open_device` in
`mesa-wt/j813-g17-windows` `src/asahi/lib/agx_device_d3dkmt.c`). Adapter
selection is step 2 above (the submit-version check is skipped: nothing is
submitted); then `D3DKMTOpenAdapterFromLuid`, and:

1. `D3DKMTQueryAdapterInfo(KMTQAITYPE_UMDRIVERPRIVATE)` into the 48-byte
   `agxw_adapter_identity`; the winsys's checks: magic `'AGXW'`, version 1,
   `struct_size` 48, `contract_version` 3, `params_blob_size` 616. Any
   failure: exit 13, no escape.
2. One `D3DKMTEscape` on the adapter (no device; `Type` DRIVERPRIVATE,
   `Flags` 0): `agxw_escape_header` (`'AGXE'`, version 1, op `GET_PARAMS`,
   `payload_size` 616, `status`/`reserved` 0) + 616 zero bytes, 640 in all.
   NTSTATUS failure or reply `status` ≠ 0: exit 14.
3. `params.chip_id/gpu_generation/gpu_variant/gpu_revision` must equal the
   identity's: else exit 15.
4. `agxw_va_layout_from_params` (the winsys at `ab5e5ac02dc`) must accept
   the reply's `vm_start`/`vm_end`/`vm_kernel_min_size`: else exit 16. The
   resulting user and driver ranges are in `receipt.vm_layout`.
5. `D3DKMTCloseAdapter`.

`DIR` must exist. Writes `identity.bin` (48 bytes, whenever the query
succeeded), `params.bin` (616 bytes, whenever the reply succeeded) and
`receipt.json`: `calls`, `identity` (decoded, SHA-256), `get_params` (request
and reply headers, NTSTATUS, errno, SHA-256), `params` (every
`drm_asahi_params_global` field: features, chip/generation/variant/revision,
dies/clusters/cores and the per-cluster `core_masks`, max frequency,
`vm_start`/`vm_end`/`vm_kernel_min_size`, `max_commands_per_submission`,
`max_attachments`, `command_timestamp_frequency_hz`, USC/HAL generations,
`memory_limit`/`client_memory_limit`), `checks` (13, winsys order, each
`pass`/`fail`/`not_reached` with expected and actual), `hardware_dependent`
and `kmd_params_rebuild`. The same code (`src/g17tc_params.c`) runs in the
host test.

**Comparing with the committed bytes.** `gpu_revision` (bytes 16-19),
`num_dies`, `num_clusters_total`, `num_cores_per_cluster` (24-35) and
`core_masks` (40-551) come from the identity registers the G17 boot measured;
every other byte is fixed by the KMD code and the J813 profile.
`kmd_params_rebuild` (advisory, never changes the exit code) runs the KMD's
`agxw_g17_params_build`, compiled into the client, on identity words rebuilt
from those measured fields: `matches: true` means the live bytes are exactly
what this KMD code produces for this hardware; `differing_fields` names any
field that is not. For the KMD at 1b03380 (vm_start `0x4000`):

- the suite's committed J813 record, the words the J813 measured (boot 103
  and 104 boot traces: ID_VERSION `0x0b022000`, ID_COUNTS_1 `0x0011010a`,
  masks `0x3ff/0/0`, so revision `0x20` = C0): `6540dd68…7328e1`
  (`test/get_params_expected.json`), Linux e50ba38's GET_PARAMS on the J813
  but for features `0x1` and memory limits 0. `make get-params-test`
  recomputes it from the boot 103 trace when present (`BOOT_TRACE=`);
- boot 104's live reply, from the KMD at e628c6c (vm_start
  `0x10_0000_0000`, before the VA change): `8b6101af…f8468f`.

**Host test** (`make get-params-test`, no private inputs): a mock KMD built
from the KMD's own code (identity as `AppleAgxWddm.c` initialises it,
`agxw_g17_params_build` + `agxw_g17_params_identity_fill` as
`AgxwG17PublishParams`, escape dispatch as `AgxwEscape`, dxgkrnl-style copy
back on success) answers the client's calls. The identity words are the
record `integration/agx-wddm-g17-params/run.py` selects from its own case
generator. Checked: the two calls and every argument field, both files, every
decoded field against the committed expectation and against a Python decode
with `run.py`'s `FIELDS` table, the SHA-256 against the expectation and the
suite README's prefix; one negative case per winsys check (identity query,
magic, version, struct size, contract version, params size, escape call,
reply status, chip/generation/variant/revision mismatch, VM layout); an
all-non-zero reply for the decoder; and, with the boot trace, the expected
bytes above.

## Repeat (`--repeat N`)

One adapter, device, context, set of allocations and maps; steps 1-6 run
once, then for generation g = 1..N:

1. refill the 16 output pages with `0xa5` through the `Lock2` pointers kept
   since the upload, `FlushProcessWriteBuffers` + `dsb sy`, read all 262144
   bytes back as `0xa5` (otherwise the generation is not submitted);
2. `D3DKMTSubmitCommand` with the same DMA buffer and v5 private data (every
   mapped run, output pages included, as read and clean ranges with
   `HOST_WRITES_RELEASED`, so the KMD's host-to-GPU handoff covers each
   refill), then `D3DKMTSignalSynchronizationObjectFromGpu(fence, g)`: the
   fence starts at 0, so values are 1, 2, … N and the CPU-visible value must
   be below g before the submit;
3. the same bounded wait; the fence must read exactly g afterwards (all ones
   = device error);
4. read back, classify, oracle, SHA-256, one `repeat_gen` stdout step.

It stops at the first failing generation (`g17tc_gen_judge`: refill, fence
reuse, submit, device error, timeout, wait error, fence low/ahead, untouched,
partial, oracle, not bit-exact). The receipt gains

    "repeat": {"requested": N, "completed": c, "passed": p,
               "first_failed_gen": g|null, "fail_image": "triangle-fail.rgba"|null,
               "generations": [{"gen", "verdict", "signal_value",
                 "fence_value_before_submit", "wait", "wait_ms",
                 "fence_value_after_wait", "refill_bytes_a5", "classification",
                 "bytes_a5", "pixels_a5", "foreground", "background",
                 "unexpected", "wrong", "oracle_passed", "sha256" (first 16 hex),
                 "matches_linux"}, …]}

`completed` counts the failing generation; `result` is `pass` only when every
requested generation matched Linux. The existing top-level fields
(`submit`, `fence`, `wait`, `output`, `oracle`, `sha256`, `matches_linux`)
describe the last generation, `triangle.rgba` holds its pixels, and the first
failing generation's pixels are also written as `triangle-fail.rgba` (with
the stop at the first failure they are the same generation). A failing
generation exits with the single run's code for the same condition (below).

## Outputs

- stdout: one JSON object per step (`seq`, `t_ms`, `step`, and for every
  D3DKMT call `call`, `ntstatus`, `ok`). The last line is `{"step":"exit",…}`.
- `receipt.json`: run id, options, inputs (bundle SHA-256/FNV, page counts),
  adapter (LUID, description, identity, how it matched), plan
  (reservations), every allocation (VA, sizes, RO/RW, protection, handle,
  create/lock/map NTSTATUS, returned VA, `va_honoured`, `upload_verified`),
  `kmd_validators_today` (advisory), submit (DMA VA and SHA-256, private
  version/bytes/ranges, NTSTATUS), fence, wait (result, elapsed, timeout),
  upload (verified, `uploaded_pages_sha256`), output classification, oracle,
  `sha256`, `linux_sha256`, `matches_linux`, `teardown`, and every step.
- `triangle.rgba`: 256×256 RGBA8 read back from GPU VA `0x100_0005_8000`
  (written whenever a read-back happened, including after a timeout).

The receipt's `submit.dma_sha256` and `upload.uploaded_pages_sha256` must
equal `artifacts` in `build/result.json` from the host test
(`f6628bc7…a59d` and `0d978c8c…b525` today).

## Exit codes

- 0: fence signalled, output pre-checked, oracle pass, SHA-256 equals Linux
- 1: usage
- 2: input (bundle unreadable/invalid/not the triangle bundle, plan refused)
- 3: adapter (none, more than one, or submit version not accepted)
- 4: setup (gdi32 thunks, device, paging queue, event, context, fence)
- 5: memory/VA (reserve, allocation, residency, lock, map, VA not honoured,
  upload verification, output pre-check)
- 6: submit (SubmitCommand, or the GPU signal could not be queued)
- 7: timeout (paging or completion fence)
- 8: wait error (wait call failed, event error, fence value below 1)
- 9: output wrong (untouched, partial, oracle failure)
- 10: receipt/image write failed
- 11: SHA-256 self-test failed
- 12: oracle passed but SHA-256 differs from Linux (not bit-exact)

With `--repeat`, a failing generation maps to: 5 refill not read back as
`0xa5`; 6 submit or GPU signal refused; 7 timeout; 8 wait error, fence value
reused/low/ahead, or all ones (device error); 9 untouched, partial, oracle
failure; 12 oracle pass but not bit-exact.

With `--get-params`: 0 identity and GET_PARAMS read and every winsys check
passed; 1 usage (no `--out`, or a triangle-only option, `--bundle`,
`--dry-run` or `--list-adapters` given); 3 adapter; 4 setup (gdi32 thunks
including `D3DKMTEscape`, `OpenAdapterFromLuid`); 10 a file could not be
written; 11 SHA-256 self-test; 13 identity query failed or refused (magic,
version, struct size, contract version, params size), GET_PARAMS not issued;
14 GET_PARAMS escape call or reply status failed; 15 GET_PARAMS chip,
generation, variant or revision differs from the identity; 16 GET_PARAMS VM
window is not a well-formed layout (`agxw_va_layout_from_params`).

## Historical KMD blockers (all 5 resolved on `unified-windows` HEAD)

*(Originally written before G17 render bring-up; all five items below have
since been resolved in `drivers/AppleAgxWddm/`:)*

- **Resolved:** `agxw_context_private_validate_layout` (`core/agxw_contract.c`)
  validates `usc_exec_base` against the profile's 42-bit layout instead of the
  39-bit G14 limit.
- **Resolved:** `agxw_submit_private_validate_layout` (`core/agxw_contract.c`)
  accepts 42-bit read/clean ranges in the USC window.
- **Resolved:** `core/agxw_profile.c` and `core/agxw_contract.h` set
  `AGXW_J813_DRIVER_START = 0x10_0040_0000`, keeping the first 4 MiB
  (`[0x10_0000_0000, 0x10_0040_0000)`) in the user window.
- **Resolved:** unified G17 submission routes through
  `km/AppleAgxWddmUnifiedRender.c` (no G14 fallback-shadow early completion).
- **Resolved:** `AppleAgxWddm.inx` now ships `AgxwStartMode = 2` (FULL mode)
  on unified `ACPI\AURA8171` / `ACPI\AURAAGX0` adapters rather than the
  one-shot boot probe. Pass `--pnp ACPI\AURA8171\0` or `--pnp ACPI\AURAAGX0\0`
  when targeting a unified boot.
