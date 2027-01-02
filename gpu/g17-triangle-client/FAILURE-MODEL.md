# g17-triangle-client: failure model

> [!NOTE]
> **Current HEAD note (`origin/unified-windows`):** All 5 early KMD blockers
> referenced in §2 and §5 below (42-bit context/submit layout validation,
> `AGXW_J813_DRIVER_START = 0x10_0040_0000`, unified G17 submit routing, and
> `AgxwStartMode = 2` FULL start in `AppleAgxWddm.inx`) are now resolved.
> On unified J813 boots, override the legacy default `--pnp ACPI\AURA8170\0`
> with `--pnp ACPI\AURA8171\0` or `--pnp ACPI\AURAAGX0\0`.

Written before the code. Each entry says how the client could produce a
**false pass** (claims the GPU drew the triangle when it did not, or claims
fidelity it does not have) or a **confusing failure** (fails, but the log does
not say where or why), and what the client does about it. "Detected" means a
specific step, exit code and receipt field; "residual" is what stays unproven.

The pass condition is deliberately narrow: exit 0 only when the completion
fence was observed signalled within the bound, the 16 output pages were
verified to hold 0xa5 *before* submission, the read-back image passes
`agxw_g17_triangle_check` (18432/47104/0/0) and its SHA-256 equals the Linux
output `ce4e527e…0a13`.

## 1. Wrong adapter

- *False pass*: impossible by itself (a different adapter cannot draw this
  bundle), but a wrong adapter produces misleading NTSTATUS values that look
  like driver bugs (a J414s AppleAgxWddm, Microsoft Basic Display, WARP).
- *Detected*: every adapter from `D3DKMTEnumAdapters2` is printed (LUID,
  adapter type, driver description, `KMTQAITYPE_UMDRIVERPRIVATE` identity).
  A candidate must carry the AGXW identity magic **and** either be the adapter
  that `ACPI\AURA8170\0`'s display-adapter interface opens to (PnP instance →
  interface path → `D3DKMTOpenAdapterFromDeviceName` → LUID) or have a driver
  description containing `Apple M5 GPU`. Zero or more than one candidate is
  exit 3, before any device exists. The identity's `submit_private_max_version`
  must cover the submit version the client will send.
- *Residual*: on J813 the identity's chip id / generation were deliberately 0
  ("must not impersonate measured GET_PARAMS"), so identity alone cannot tell
  J813 from another AGXW adapter; the PnP/description match carries that.
  (Since 73917be the G17 render adapter's identity carries the chip,
  generation, variant and revision of its GET_PARAMS record; §22 reads both.)

## 2. Driver not in a render-capable start mode

- *(Historical pre-FULL note: `AppleAgxWddm.inx` now ships `AgxwStartMode = 2`
  FULL mode on unified `ACPI\AURA8171` / `ACPI\AURAAGX0` adapters.)* If the
  adapter is booted in a one-shot probe mode, `CreateDevice`/`CreateContextVirtual`
  are expected to fail.
- *Detected*: the failing call and its NTSTATUS are the last JSON line;
  exit 4. Nothing later runs, so no later step can be blamed.

## 3. Mismatched struct layouts between client and driver

Four separate ABIs, each checked independently:

1. **D3DKMT thunk structs** (client ↔ dxgkrnl). llvm-mingw ships no
   `d3dkmthk.h`, so the client mirrors the ~25 structs it uses. The host test
   compiles them against Honeykrisp's vendored header (patch 0014,
   `agx_d3dkmt.h`, itself pinned to the Windows SDK by a pairwise
   `static_assert` conformance TU) and asserts every `sizeof`/`offsetof`
   pair. A drift is a host-test build failure.
2. **Contract blobs** (alloc/context/submit private data, ADM1 header). The
   client includes `drivers/AppleAgxWddm/core/agxw_contract.h`, the header the
   KMD compiles, and the host test re-encodes the same bytes from literal
   offsets without those structs.
3. **The 448-byte render payload**. The client fills
   `struct agxw_g17_uapi_cmd_render` (the header the driver uses) exactly as
   `integration/agx-wddm-g17-job/replay.c` `triangle_uapi()` does. The host
   test compares the bytes against (a) a literal-offset encoding of the Linux
   `m5-drm-render.c` initializer and (b) the real Linux
   `asahi_drm.h` at `e50ba38` when that tree is present.
   **Known divergence:** at `e50ba38` `asahi_drm.h` puts `prior_vdm` at 320,
   while `m5/command.rs` (and the WDK-free port `agxw_agx3_translate.c`) read it
   at 0x100 and read only 272 bytes. The triangle has every byte from 256 to
   447 zero, so both readings agree; the host test asserts that tail is zero
   so this cannot silently start to matter.
4. **The command header** `size`. Linux HEAD of the j813 tree (`78828af`)
   has a 256-byte `drm_asahi_cmd_render`; `e50ba38` has 448. The client sends
   448 (`sizeof(struct agxw_g17_uapi_cmd_render)`), with a zero tail. A
   driver that insisted on 256 or 272 would refuse with an NTSTATUS at submit
   (confusing failure, but located: exit 6, step `submit`).

## 4. VA not honoured

- *False pass risk*: low (wrong VAs break the draw), but a silent relocation
  would make every later failure look like a GPU problem.
- *Detected*: each `D3DKMTReserveGpuVirtualAddress` and
  `D3DKMTMapGpuVirtualAddress` passes an explicit `BaseAddress` and the
  returned `VirtualAddress` must equal it; mismatch is exit 5 with both values.
- *Residual*: user mode cannot read the GPU page tables. That the KMD wrote
  UAT entries for exactly these VAs is proven only by the draw itself.

## 5. VA outside what the driver admits

The bundle uses two 4 MiB windows, `0x10_0000_0000` and `0x100_0000_0000`
(the USC window base). *(Historical note: the 39-bit validator and
`0x10_0000_0000` driver-range blockers from initial bring-up are now resolved
on HEAD via `agxw_*_validate_layout` and `AGXW_J813_DRIVER_START = 0x10_0040_0000`.)*

- *Confusing failure*: a submit or context refusal that looks like a client
  bug.
- *Detected*: before calling the kernel the client runs the in-tree
  validators (`agxw_context_private_validate`, `agxw_submit_private_validate`,
  `agxw_va_protection_validate`, `agxw_profile_user_range(J813)`) in
  **advisory** mode and records each verdict in the receipt
  (`kmd_validators_today`). They never block the run; they explain a refusal
  when one comes.

## 6. Partial upload / wrong CPU mapping

- *False pass risk*: none directly, but a short `Lock2` mapping or lost
  write-combined stores look like GPU faults.
- *Detected*: every allocation is zero-filled, the run's pages copied, then
  the whole allocation is read back through the same mapping and compared
  (zero gaps included). The uploaded pages are hashed in bundle order
  (VA, flags, 16 KiB data) into `uploaded_pages_sha256`, which the host test
  reproduces from the bundle file. Mismatch is exit 5.

## 7. RO mapped RW

- *False fidelity*: the WDDM path could map read-only pages writable (client
  request ignored, or a 64 KiB block shared by RO and RW pages).
- *Prevented*: RO runs are mapped with `Protection.Write = 0`. The `block64`
  plan refuses any 64 KiB block that mixes RO and RW pages (none do in this
  bundle; the host test proves it). `--ro-as-rw` exists only as an explicit,
  recorded fidelity downgrade (`ro_as_rw: true` in the receipt).
- *Residual*: user mode cannot prove the KMD honoured `Write = 0`. The
  triangle never writes RO pages, so a pass does not prove RO enforcement and
  the receipt does not claim it.

## 8. Mappings that Linux did not have

- `block64` maps whole 64 KiB blocks, so 0xf8000 bytes of zero pages around
  the bundle's runs become GPU-visible. A stray GPU read there returns zero
  instead of faulting. The receipt records `map_mode` and `gap_bytes`; the
  default `exact` mode maps exactly the bundle's pages (gap_bytes 0).

## 9. Stale output from a previous run

- *False pass*: an old `triangle.rgba`/`receipt.json`, or old pixels in
  reused memory, read as this run's result.
- *Prevented*: every run creates fresh allocations; the output pages are
  filled from the bundle (all 0xa5) and **read back as 0xa5 before
  submission** (`output_precheck`). `triangle.rgba` and `receipt.json` are
  deleted at start-up and written through a temporary file and rename. Each
  receipt carries a `run_id` (PID + QPC) that also appears in the first
  stdout line, and the full step list with sequence numbers.

## 10. Completion reported but pixels not written

- The KMD can legitimately complete a DMA buffer without running it (the
  J414s path completes with an immediate fence when the write set is
  incomplete and fallback shadow pages exist), a G17 job can be refused after
  the fence, or a shadow copy-back can be missing.
- *Detected*: output classification after a signalled wait:
  `untouched` (all 262144 bytes still 0xa5), `partial` (some pixels still
  `a5a5a5a5`), or `written`. Untouched/partial are exit 9 with the
  classification in the receipt. The oracle alone would also fail, but the
  classification says *why*.

## 11. Pixels written but wrong / not bit-exact

- Oracle failure is exit 9 with foreground/background/unexpected/wrong.
- Oracle pass with a different SHA-256 is exit 12 (`oracle_pass_not_bit_exact`),
  never exit 0: it means a ±1 colour difference against the Linux image.

## 12. Timeout masking a hang

- *Confusing failure*: an unbounded wait turns a GPU hang into a hung client
  with no record; or a bounded wait whose timeout is reported as success.
- *Prevented*: every wait (paging fences, completion fence) uses
  `D3DKMTWaitForSynchronizationObjectFromCpu` with an event plus a bounded
  `WaitForSingleObject`. Timeout is exit 7 (`wait.result = "timeout"`), the
  fence's CPU-visible value is recorded, and pixels read after a timeout are
  recorded as diagnostic only (`output_after_timeout`), never as a pass.
- After a timeout the client writes the receipt and exits **without** the
  explicit teardown (`DestroyContext` would wait on the hung context);
  process exit may still block in dxgkrnl until TDR, but the evidence is
  already on disk and on stdout.

## 13. Fence signalled by something other than this job

- The completion fence is created for this run with initial value 0; value 1
  is queued with `D3DKMTSignalSynchronizationObjectFromGpu` on the same
  context only after `D3DKMTSubmitCommand` succeeded. If that signal call
  fails, the client does not wait (exit 6). After the event fires the
  CPU-visible fence value must be ≥ 1, otherwise exit 8.

## 14. Submit refused (located failure)

- Exit 6 with the NTSTATUS. The KMD checks, in order: node 0 / engine 0 /
  flags 0; `DmaBufferSize` in (16, 16 MiB + 16]; private-data size within the
  context template; the ADM1 header (`magic`, `header_size == 16`,
  `reserved == 0`, `16 + cmdbuf_size == CommandLength`), read through the
  device's UAT with read permission; the private-data validator
  (`in_sync_count == 0`, `out_sync_count == 0`, `result_allocation == 0`,
  version rules, canonical read/clean ranges).

## 15. Wrong bundle

- `agxw_g17_bundle_parse` checks header, FNV-1a-64 body checksum, page
  records, the two address windows, ascending VAs and the 16 untouched output
  pages; then SHA-256 must equal `agxw_g17_triangle_bundle_sha256`
  (`915c3c1e…708c`). Otherwise exit 2 before any D3DKMT call.

## 16. Broken SHA-256 or oracle

- The client carries its own SHA-256 (pulling `agxw_agx3_job.c` in would drag
  the whole job core). It self-tests three FIPS 180-4 vectors at start-up on
  the target (exit 11 on failure). The host test checks the vectors, the
  million-`a` vector, split-update equivalence and, on macOS, CommonCrypto on
  random buffers; it also hashes the Linux RGBA and bundle to their known
  answers.
- The oracle is `agxw_g17_triangle_check` from `core/agxw_agx3_bundle.c`,
  compiled unchanged; the host test runs it on the Linux RGBA (18432/47104/0/0).

## 17. Packaging

- A green build that needs a DLL the J813 guest lacks fails at launch with no
  output. The client is built without any C runtime (own entry point, own
  `memcpy`/`memset`), imports only `kernel32.dll` and `shell32.dll`, and loads
  `gdi32.dll` (D3DKMT) and `cfgmgr32.dll` (PnP lookup) with `LoadLibrary`, so
  a missing thunk is a logged failure, not a loader error. `make check`
  asserts the machine type and the import table.

## 18. Cached CPU view of GPU output

- Allocations are created write-combined (no `AGXW_ALLOC_WRITEBACK`), mapped
  once with `Lock2` and kept mapped; a `dsb sy` precedes the read-back.
  Host writes are released with `FlushProcessWriteBuffers` plus `dsb sy`
  before submit, which is what `AGXW_SUBMIT_HOST_WRITES_RELEASED` (v5)
  promises.

## 19. Residency

- WDDM 2 GPU-VA allocations must be resident before the GPU touches them.
  The client calls `D3DKMTMakeResident` on every allocation (DMA buffer
  included) and waits for the returned paging-fence value (bounded).

## 20. What the offline host test cannot prove

It proves the plan (runs, VAs, flags, segments, reservations), the exact
submit bytes, the private-data bytes, the D3DKMT struct layouts, SHA-256 and
the oracle, and for `--repeat` the argument bounds, the stop-at-first-failure
judgement (on the Linux image and its partial/untouched/±1 variants) and the
receipt encoding. It cannot prove anything about dxgkrnl's or the KMD's
behaviour: those are exactly the J813 run's job, and the receipt is laid out
so that run can be judged without re-running it.

## 21. Repeat: many generations on one device (`--repeat N`)

`--repeat N` (2..64) runs the same job N times on one adapter, device,
context, set of allocations and maps: refill the output pages with 0xa5,
submit, wait, read back, judge. Pass = every requested generation matched
Linux. The loop stops at the first failing generation; its number, verdict
and evidence are in `repeat.generations[]`, in a `repeat_gen` stdout step,
and its pixels in `triangle-fail.rgba`. `--repeat 1` (default) is the single
run of §1-20, byte-identical receipt included.

- **Stale output if the refill never reached GPU-visible memory.** If the
  0xa5 refill is lost (sits in a write buffer, lands in a different view than
  the one read back), generation N would read generation N-1's correct pixels
  without drawing. *Detected*: each refill goes through the Lock2 pointers the
  upload used (allocations stay locked, mapped and resident for the whole
  run), then `FlushProcessWriteBuffers` + `dsb sy`, then all 262144 bytes are
  read back through the read-back mapping and must be 0xa5, else verdict
  `refill_not_a5`, exit 5, and the generation is **not submitted**.
  `submit_and_wait` releases host writes again before `D3DKMTSubmitCommand`,
  and every submit resends the v5 private data naming every mapped run,
  output pages included, as clean ranges with `HOST_WRITES_RELEASED`, so the
  KMD's CPU-to-GPU handoff runs per generation. *Residual*: the payload is
  identical every time, so a KMD that put generation N-1's pixels back after
  the refill (a stale shadow copy-back) would read as a pass; the per-generation
  fence values and `wait_ms` are the evidence then. With `--submit-version 1`
  there are no clean ranges: only write-combining plus the barrier.
- **Fence value reuse.** Signalling value 1 every time would let generation 2's
  wait return on generation 1's value and read a half-drawn or untouched
  image (or, worse, the previous one). *Prevented*: the fence starts at 0 and
  generation g signals and waits for exactly g (strictly increasing; host
  test). Before each submit the CPU-visible value must be below g (else
  `fence_value_reused`, not submitted); after the wait it must equal g:
  below is `fence_value_low`, above any value this client signalled is
  `fence_value_ahead`. All exit 8.
- **Partial images from an early completion race.** A fence reported before
  the GPU's writes land is the race the KMD completion design closes. The
  per-generation refill turns a premature read into `partial` (pixels still
  `a5a5a5a5`, counted in `pixels_a5`) or `untouched`, exit 9, with the
  image kept as `triangle-fail.rgba`. *Residual*: a late write from
  generation N that lands after N+1's refill check carries the same pixels
  and can hide a partial N+1; the refill check only catches late writes that
  land between the refill and its read-back.
- **Device error.** dxgkrnl sets monitored fences to all ones on device
  removal/reset, which satisfies every wait. A fence of all ones before the
  submit or after the wait is `device_error` (exit 8), judged before the wait
  result and the pixels, so stale Linux-identical memory cannot pass.
- **Timeout in generation g**: exit 7, pixels recorded as
  `output_after_timeout`, no explicit teardown (§12).
- **Counting.** `requested`, `completed` (generations judged, the failing one
  included) and `passed`; `result` is `pass` only when all three are equal.
  The top-level `output`/`oracle`/`sha256`/`wait`/`fence` fields describe the
  last generation, which after a failure is the failing one.
- *Not covered*: a second device in the same boot (a known driver failure,
  fixed separately). The single run (`--repeat 1`) keeps its §13 fence check
  (value ≥ 1) and does not add the all-ones or above-value checks.

## 22. Read-only GET_PARAMS (`--get-params`)

`--get-params --out DIR` selects the adapter exactly as §1, opens it, and then
issues only what the Honeykrisp D3DKMT winsys issues before it creates a
device (`agx_d3dkmt_open_device`, `mesa-wt/j813-g17-windows`
`src/asahi/lib/agx_device_d3dkmt.c`): `D3DKMTQueryAdapterInfo
(UMDRIVERPRIVATE)` into a 48-byte `agxw_adapter_identity`, the winsys's
identity checks (`agx_d3dkmt_parse_identity`), then one `D3DKMTEscape`
`GET_PARAMS` of `params_blob_size` bytes on the adapter (no device), then
`agx_d3dkmt_params_match_identity` and (winsys `ab5e5ac02dc`)
`agxw_va_layout_from_params` on the reply's VM window. Output:
`identity.bin`, `params.bin`, `receipt.json`. Written before the code; each
item names what catches it.

- **Calls the winsys does not make** (a device, an allocation, a second
  escape op) would turn a read into a state change and make the reply depend
  on this client. *Prevented*: the mode never reaches `create_device`; the
  only calls after discovery are `OpenAdapterFromLuid`, the identity query,
  one escape and `CloseAdapter`. *Detected*: every call is a stdout step and
  is listed in `receipt.calls`; the host test's mock KMD counts calls and
  fails on any other op, size or a second escape. *Residual*: discovery's
  read-only `ADAPTERTYPE`/`DRIVER_DESCRIPTION` queries are this client's
  adapter selection (§1), not the winsys's; they are not escapes.
- **Escape ABI drift** (`D3DKMT_ESCAPE` layout, `Type`, header magic). The
  struct is asserted field for field against Honeykrisp's SDK-pinned
  `agx_kmt_escape` (test/kmt_layout.c); `Type = 0` (DRIVERPRIVATE),
  `Flags = 0`, `hDevice = 0`, `hContext = 0` as the winsys's zero-initialised
  struct. Both thunk argument structs are filled in `g17tc_params.c` (the
  Windows glue only forwards them to gdi32), so the mock KMD checks every
  field of the very structs the exe passes. The request header (`'AGXE'`,
  version 1, op 0, `payload_size`, `reserved = 0`) is run through the KMD's
  own `agxw_escape_validate` before it is sent; a refusal is recorded
  (`request_admitted_by_shared_validator`) and means the KMD would refuse it
  too.
- **Identity refused by the winsys** (not 'AGXW', version ≠ 1,
  `struct_size` ≠ 48, `contract_version` ≠ 3, `params_blob_size` ≠ 616): the
  winsys enumerates zero devices. *Detected*: each check has its own entry in
  `receipt.checks`, all five are evaluated and recorded; any failure is
  exit 13 and **no** escape is issued (the winsys would not issue one).
  `identity.bin` is still written when the query succeeded. Discovery (§1)
  already skips an adapter with a bad magic/version/size, so on hardware
  those three show up as exit 3; the contract version and params size reach
  this step.
- **Escape failed** (NTSTATUS failure, or `status` ≠ 0 in the reply header):
  exit 14 with the NTSTATUS, the reply header and `errno = -status` as the
  winsys computes it. `params.bin` is written only for a successful reply.
  The KMD answers `STATUS_DEVICE_NOT_READY` (-19) when the G17 boot did not
  publish params and `STATUS_INVALID_PARAMETER` (-22) for a size other than
  the one its identity announced.
- **A reply that never wrote the payload.** Like the winsys, the payload is
  zero-filled before the call, so an unwritten payload reads as chip 0,
  generation 0 and fails the identity match below (exit 15). *Residual*: a
  KMD that wrote zeros on purpose and announced a zero identity would pass
  the winsys's checks too; `kmd_params_rebuild` below would not match.
- **Identity and params answered from different state** (chip, generation,
  variant or revision differ): the winsys refuses the adapter. Exit 15; one
  check per field so the receipt names the field.
- **A VM window the winsys cannot use** (`vm_start`/`vm_end`/
  `vm_kernel_min_size` not page aligned, past the 42-bit J813 limit, or a
  driver range that does not end at `0x18_0000_0000`): the winsys refuses
  the adapter. Exit 16, judged by the contract's own
  `agxw_va_layout_from_params`; the accepted layout is in the receipt. Added
  when the winsys gained the check (`ab5e5ac02dc`) while this mode was being
  written: the mode follows the winsys revision it names, and a later winsys
  check is not covered until it is added here.
- **Decoder errors in the receipt** (a field read at the wrong offset or
  width). The decoder reads little-endian bytes at the offsets of the KMD's
  `struct agxw_g17_params_global`, whose offsets are `_Static_assert`ed to
  Mesa's 616-byte layout; the host test decodes `params.bin` again in Python
  with `integration/agx-wddm-g17-params/run.py`'s `FIELDS` table and compares
  every field, and compares both with a committed expectation
  (`test/get_params_expected.json`) and its SHA-256. The J813 record leaves
  the top bytes of most fields zero, so a second reply whose 616 bytes are
  all non-zero (`decode_pattern`) catches a dropped or shifted byte.
- **A winsys check the client skips or misorders.** One negative host case
  per check (13): each must fail exactly that check, with the recorded
  value, the right exit code, the checks after its group `not_reached`, and
  exactly the calls and files the winsys order implies. A mutation run of
  twelve plausible client mistakes (a skipped check, a device handle on the
  escape, an escape despite a refused identity, a short decode, payload read
  from the header, the wrong field into the layout check, …) was caught in
  full before commit.
- **A mock that agrees with the client by construction** (false pass of the
  host test). The mock KMD is built from the KMD's code, not from the client:
  the identity is initialised as `AppleAgxWddm.c` does and filled with
  `agxw_g17_params_identity_fill`; the params are `agxw_g17_params_build` of
  the J813 record that `run.py` selects from its own case generator (the
  identity words are read from `run.py`, not retyped); the escape is answered
  by a copy of `AgxwEscape`'s dispatch (shared validator, size equal to the
  identity's `params_blob_size`, params published). The expected SHA-256 is
  committed in the test and its prefix is checked against the one committed
  in `integration/agx-wddm-g17-params/README.md`.
- **Hardware-dependent bytes taken for a regression.** `gpu_revision`,
  `num_dies`, `num_clusters_total`, `num_cores_per_cluster` and `core_masks`
  are measured by the G17 boot (`agxw_g17_boot_trace` words) and need not
  equal the committed 10-core rev 0x10 record. The receipt lists those byte
  ranges and also runs `agxw_g17_params_build` (the KMD code compiled into the
  client) on identity words reconstructed from the reported measured fields:
  `kmd_params_rebuild.matches` says whether the live bytes are exactly what
  that KMD code produces for this hardware, and `differing_fields` names any
  field that is not. It is advisory: it never changes the exit code.
- **Stale files.** `identity.bin`, `params.bin` and `receipt.json` are
  deleted at start-up and written through `.tmp` + rename; the receipt
  carries the run id and the step list.
- *What the host test cannot prove*: that dxgkrnl marshals the escape buffer
  back, and what the live KMD actually answers on J813. That is this mode's
  job on hardware.
