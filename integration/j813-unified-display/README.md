# Unified J813 resource/embedded-owner milestone (FULL closed)

> [!NOTE]
> **Historical Nov 2026 bring-up record (superseded on `unified-windows`).**
> Standalone `AppleDisplay` (`0.8.7V2` / `ACPI\AURA8180`) and legacy
> `ACPI\AURA8170` are retired, and unified FULL mode is **open and shipping**
> on `unified-windows` HEAD (`AppleAgxWddm.sys` `0.1.999.0`, `AgxwStartMode=2`,
> `ACPI\AURAAGX0` / `ACPI\AURA8171` + M1–M6 SoCs, consolidated resource parsers
> in `core/agxw_unified_resources.{h,c}`, linked `common/display/` and
> `common/dcp/`, Pure Dynamic UMA, and native Mesa `AuroraD3D11.dll` +
> `AuroraD3D12.dll`). See
> [`drivers/AppleAgxWddm/README.md`](../../drivers/AppleAgxWddm/README.md).

This integrates frozen .25 internal target lifecycle with AppleDisplay0.8.7V2
in a separate source tree. It is **not an accelerated-desktop driver package**.
No original .23/.24/.25/0.8.6/0.8.7 candidate or firmware was modified.

The isolated Mu tree `j813-unified-display-mu/mu`, based on45087b59, adds
`NTASI_J813_UNIFIED_DISPLAY` / `PcdAppleJ813UnifiedDisplay` (defaultFALSE) and
GPUF.asl/AURA8171. Requested unified selection excludes legacy GPU0/AURA8170
and DCP0/AURA8180 even if the new table fails validation. GPUF grants the exact
nine GPU ranges followed by the seven existing DCP ranges, with no IRQ and no
framebuffer resource. It validates exact J813 identity, dcp/disp0 presence and
all boot-reserved GPU regions before patching the actual AML. Only AML/owning
publisher execution is tested here; a complete Mu image has not been built or
booted.

The new KMD preflight intercepts AURA8171 only when the existing FULL start mode
is explicitly requested. It queries device resources once, accepts exactly16
memory descriptors, validates range/cache/order/overlap and system-RAM
exclusion, and supplies normalized display ranges to the actual embedded J813
setter. Positive admission records `AgxwJ813UnifiedAdmissionV1` and returns
`STATUS_NOT_SUPPORTED`; the record's blocked mask7 denotes primary backing,
GPU/display ownership and cadence. It consumes no arm, touches no MMIO,
acquires no POST display, starts no firmware, publishes no adapter, and does
not relax any G17 primary/shared restrictions. No new INF binding is supplied;
the inherited build INF is not a deployment candidate for AURA8171.

The embedded J813 path now reuses the validated snapshot and the existing
probe/arm/session owner, without a second DXGK resource query or a J414/T6020
fallback. Its selection is boot-scoped and cannot be recycled by a failed
start. It does not change the frozen APPLE_DISPLAY_DEVICE crash layout. It is
compiled but cannot run past the explicit FULL preflight closure in this
milestone. H17G D590 remains exact old-surface retirement, never VSync.

Build integration exposed two static `skip_value` symbols in independent DCP
parsers. H17G's private helper is uniquely named; the linked-stack gate retains
source-backed recursion bounds (17/9/4 frames including rejecting leaves),
4KiB individual-frame and8KiB direct-chain limits. No parser semantics change.

## Repeatable artifacts

```
python3 -B integration/j813-unified-display/run.py \
  --mu /path/to/aurora-silicon/j813-worktrees/j813-mu-unified \
  --out build/unified-display/e2e-NEW
```

Since 2026-11-17 `--mu` names the merged tree (codex/j813-mu-quiet-unified).
There the unified device is chosen by the host's `/chosen` property
`aura,windows-unified-display-v1` (exactly 4 bytes, little-endian 1, latched),
and `PcdAppleJ813UnifiedDisplay` is only the allow gate. The workflow compiles
AuraJ813UnifiedDisplay.c with a modeled `dt_get`/`dt_prop` and keeps the PCD
true. Cases `legacy` (marker absent), `marker-length` and `marker-value` (one
warning) must publish AURA8170+AURA8180 and withhold AURA8171; every other case
sets the marker and must publish only AURA8171.

```
python3 -B integration/j813-unified-display/build.py \
  --out build/unified-display/native-NEW
```

Create-only outputs. Existing cached tools only. The workflow compiles actual
Mu admission functions, actual GPU/DISP/GPUF ASL into AML, the actual new KMD
preflight, resource validator and embedded setter. Only Windows/UEFI API
effects are modeled. Sixteen cases cover exclusive selection, malformed ADT,
reserved RAM/overlap/wrap/size, actual translated-descriptor count/type/flags,
wrong/reordered DCP grants and duplicate embedded ownership. All successful
resource paths still refuse StartDevice and publish no capability. Native
recorder binds each actual source before/after, selected includes and LLVM
implementation/libraries, WDK import libraries, full commands/logs and final
ARM64 SYS. It is not transitive system-runtime attestation.

## Concrete next production boundary

`AgxwSubmitCommandVirtualInner` dispatches G17 before the legacy submission
resolution/retained-shadow path. `AgxwG17rPublish` checks internal job objects
and queues, then submits the client payload. It does not acquire the legacy
`AGXW_SUBMISSION_SHADOW_REFERENCE`/`GpuWriteOwned` records for client backing.
The legacy display worker's `AgxwDisplayAllocationGpuWritePendingLocked` only
checks those bits for DirectScanout allocations; its first-frame path can
force an unwritten primary after a pass budget. Neither is safe evidence for
G17 publication. .25 internal queue retirement does not close this gap.

A complete producer implementation must bind standard runtime primary/open
allocation ownership to actual per-VM GPU mappings; retain allocation/backing
and paging generations before every relevant GPU writer; transfer only after
real queue/fence retirement; block subsequent CPU/GPU writes while scanout
owns it; and return ownership only after exact D590 old-surface retirement.
Uncertain GPU/DCP completion retains backing and prevents reuse. Shared
primary paging/cache/fragmented backing and device/process loss need the same
contract. Reuse the existing allocation reference/transaction machinery where
its actual source contracts apply; do not call legacy dirty-bit helpers
without routing G17 submissions through their ownership protocol.

Only then can the J813 full display DDIs consume standard primaries and report
one source/child. The old J414 timing/sample-shaped DOD signal and periodic
FULL notification loop do not establish physical J813 VSync. A truthful
cadence implementation/qualification remains a separate required gate.

## G17 backend routing checkpoint

The admitted adapter retains the exact nine GPU plus seven display resources.
G17 startup consumes the cached GPU half without re-querying the unified PDO. GPU
DDIs select a real G17 session independently from FULL's display mode. Historical
render-only and G14 mode selection is unchanged. The existing workflow compiles
actual resource consumers and checks cached-versus-live resource divergence,
foreign profile, absent session, retained/repeated admission, and malformed GPU
windows. Windows and firmware effects remain modeled.

StartDevice stays closed. Unified G17 stop and POST release explicitly refuse
rather than using G14 rollback or returning success without DisplayInfo. Actual
single-owner startup, producer integration and display cadence remain required.
