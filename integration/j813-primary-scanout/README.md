# J813 external scanout backend 0.8.7.0

> [!NOTE]
> **Historical Nov 2026 bring-up record (superseded by PR #310 / PR #311).**
> Written for the standalone `AppleDisplay` `0.8.7.0` (`ACPI\AURA8180`) +
> separate render-only `ACPI\AURA8170` split. On `unified-windows` HEAD,
> standalone `AppleDisplay.sys` is retired and `AppleAgxWddm.sys` (`0.1.999.0`)
> links `common/display/` and `common/dcp/` directly as a single unified
> display+render adapter (`ACPI\AURAAGX0` / `ACPI\AURA8171`) with IRQ-driven
> DCP mailbox handling, shared/direct primaries, MPO3 video planes, and DWM.
> See [`common/display/README.md`](../../common/display/README.md) and
> [`drivers/AppleAgxWddm/README.md`](../../drivers/AppleAgxWddm/README.md).

This adds Map/Present/QuerySurfaceRetired/Unmap and completion delivery for the
existing v3 interface, using the sole J813 session. It is a backend candidate,
not DWM enablement. No firmware, ACPI ownership, registration, kernel GPU
allocation flags, or existing live packages are changed.

The caller retains its allocation and exact16KiB physical-page snapshot,
completes GPU writers and transfers ownership before Present. It releases all
GPU use independently before Unmap/free. v3 provides no GPU fence or cache
policy parameter: the backend cannot authenticate those caller obligations.

Map validates full-panel linear BGRA8 geometry and OS RAM containment, then
maps the supplied scattered pages into a fresh L2 window in DISP0 SID0. Two
17,039,360-byte panel surfaces occupy two separate32MiB windows. Existing DOD
front/back mappings consume two of eight windows, leaving six external slots.
A failed invalidation returns retained ownership rather than freeing pages.

Present reserves and exposes the swap ID before A408 can receive D590. Only a
matching D590 commits the new surface and retires its predecessor. A408
acceptance alone does not retire anything. Nonzero swap IDs must increase;
reuse, decrease or wrap closes presentation before another A408. Null Present restores the saved
framebuffer by the same protocol. Current and unresolved surfaces cannot be
unmapped. Stop retains unresolved pages; it is not an invented quiesce proof.
The caller must quiesce competing DOD users before acquisition; the backend
also excludes the owner's normal flip/power/brightness operations.

Completion callbacks execute outside the session mutex. A separate mutex
serializes callback delivery with synchronous unregister. Poll-only retirement
is also available. Callback reentry into interface methods is prohibited by
the existing v3 contract. Capability source is explicitly
`H17G_D590_POLLED`; VSync, physical flip timestamp and measured frame period
are not advertised.

## Repeatable offline verification

From this checkout, with existing cached tools:

```sh
python3 -B integration/j813-primary-scanout/verify.py \
  --out build/primary-scanout/verification-NEW --mutations --native
```

The output must not exist. It contains the actual session/DART/protocol replay,
full-panel producer data checked through actual SID0 PTEs, exact ownership
outcomes, four failing source mutations, actual platform callback/register
bodies exercised with real host threads, existing H17G protocol/ABI checks,
and a complete ARM64 native build. JSON records bind invoked source, selected
headers/libraries/tools and artifacts. Host pthread/Windows mutex effects,
firmware scheduling and GPU lease transfer remain models. macOS system runtime
libraries and the host OS are not a transitive toolchain attestation.

## Remaining functional integration

The current .23.1 System-class G17R adapter has no present sources or children,
and rejects primary/shared allocation flags. The .24 candidate only supports
non-primary directly representable sharing. The existing FULL adapter embeds
older T6020 display/resource code and does not link the J813 owner; its v3
consumer also rejects source4 and requires an old timing path. None is changed
by this backend.

The next real integration must route a standard WDDM primary allocation and
its pinned/cache-compatible backing through one scheduling/display owner,
retain its GPU and display leases, use the J813 resource inventory and this
backend, and retire the true old scanout before reuse. The live firmware still
publishes separate AURA8180/AURA8170 nodes. A single-adapter resource/firmware
ownership decision is required; merely opting DWM into the existing render
adapter or accepting source4 does not supply that implementation. A valid
WDDM cadence path remains separate from one-shot D590 retirement.

No hardware qualification, driver signing, installation or active display
change is performed by this verification command.
