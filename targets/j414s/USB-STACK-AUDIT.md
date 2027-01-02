# J414s USB-C / USB3 / USB4 stack audit

> [!NOTE]
> **Historical pre-bring-up audit (`2026-08-02`).** This document is retained as
> a point-in-time record of the first left-port USB3 acceptance gate before
> hardware bring-up. It predates the shipped `AppleTypeC`, `AppleUsb4`, and
> `AppleUsb4Net` runtime drivers, the `abg usb4` ladder/preflight commands and
> `--usb4-left` boot option, and the retirement/removal of `AppleUsbDwc3`. For
> current runtime USB-C/USB4 status, see [`drivers/AppleTypeC/`](../../drivers/AppleTypeC/),
> [`drivers/AppleUsb4/`](../../drivers/AppleUsb4/), and
> [`auroradbg/docs/REFERENCE.md`](../../auroradbg/docs/REFERENCE.md).

Last host-only review: 2026-08-02. No ABG, VDM, serial, hypervisor, webcam,
shutdown, reboot, deployment, or other target-hardware command was run during
this review.

## First acceptance gate

The first future hardware test is immutable in scope:

- physical port: **left USB-C only**;
- transport: USB3, using the newly connected high-bandwidth USB4 cable;
- Mu profile: `ans-gpu-wireless-no-xhc2`;
- XHC2/right controller: hidden and never armed;
- deferred PIPE mask: `0x2` (port index 1 only);
- required FD SHA-256:
  `f557377305be67e86763cb6b6d299e534d95694f6d7572a0fd0c593b8ff16a4b`;
- command, only after explicit hardware handoff:
  `abg boot windows --no-xhc2 --usb3-left --timeout 900`.

ABG now path- and hash-pins this exact candidate through `target.json` before
the launcher can run. Dual-port, right-port, USB4, Thunderbolt, and DP work do
not satisfy this gate.

### Current offline integrity result

**READY for the explicitly authorized future hardware test.** The native build
and independently verified manifest record the correct profile,
`NTASI_ENABLE_XHC2=0`, PIPE mask `0x2`, and reset/DART handoff ABI. The FD,
manifest, target pin, and ABG launcher validation all agree on the candidate
above.

## End-to-end ownership

| Phase | Owner | Audited contract |
| --- | --- | --- |
| iBoot / CD321x | Apple firmware | Establishes the PD contract and PHY baseline. m1n1 reads live status and preserves an attached Source/DFP contract; it only changes static role preferences while detached. |
| ABG preload | `auroradbg` | For the explicit left-only request, reads measured orientation, arms port index 1, and requests deferred PIPE switching. A `-no-xhc2` profile forces right USB3 off even if an API caller asks for it. The preload is post-`hv.init`, pre-`hv.start`. |
| m1n1 | `m1n1/src/usb.c`, `src/atcphy.c`, `src/tps6598x.c` | Moves USB2 to host mode, parks SuperSpeed on the dummy backend, and hands DWC3 to Mu with AON reset asserted and PIPE clamp enabled. An armed ATC PHY reapply failure or a reset/clamp readback mismatch is fatal and prevents guest entry. |
| Mu DART | `AppleDartIoMmuDxe` plus USB bring-up verification | Programs both USB DART instances before DWC3 can DMA. The current acceptance ABI uses all-stream bypass, then verifies every TCR before release. This matches Asahi register layout and bypass values, but not its normal translated-IOMMU isolation. |
| Mu DWC3 / xHCI | `AppleUsbTypeCBringupDxe` | Verifies reset+clamp and dummy mux, verifies both DARTs, releases clamp then reset immediately before generic DWC3 initialization, applies Apple CIO timers/SUSPHY policy, performs the deferred USB3 PIPE switch, and only then registers non-discoverable xHCI. Failure parks the PIPE and reasserts reset. |
| ACPI / Windows | Mu DSDT, inbox USBXHCI, optional affinity INF | XHC1 is published. The no-XHC2 profile makes XHC2 `_STA` return zero. The production path is the generic non-discoverable xHCI controller and Windows inbox USBXHCI; `AppleUsbDwc3` and `AppleTypeC` are not runtime dependencies for this acceptance test. |
| Storage observation | Windows / ABG diagnostics | Preboot firmware advertises BOT/CBI rather than UASP. Windows may bind UASP after xHCI enumeration; ABG diagnostics can inspect that only after a separately authorized hardware run. |

Port numbering is intentionally explicit: left DWC3/ATC port index 1 maps to
bit `0x2`; right/XHC2 port index 2 maps to bit `0x4`. The first acceptance
contract permits only `0x2`.

## Reset, power, PHY, and DART parity

- The m1n1-to-Mu boundary is quiescent: dummy PIPE, DWC3 reset asserted, clamp
  enabled. Mu proves the DART state before it releases the controller.
- Mu uses the Asahi DART generation split: t8110-style `PARAMS4` NSID field,
  TCR base `0x1000`, bypass bits 1 and 2; older t8020/t6000-style TCR base
  `0x100`, bypass bits 8 and 12.
- ATC PIPE switching follows the audited ordering: overrides and lock,
  PHY-status handshake, nonselected/native state, clock off, data mux change,
  clock on, override cleanup, unlock.
- DWC3 core init follows the normal Synopsys reset/host sequence while retaining
  Apple CIO link-timer and PHY-suspend settings.
- The remaining security difference is deliberate and visible: Mu uses DART
  bypass during this bootstrap. Translation tables and per-stream confinement
  are a later hardening milestone, not a hidden claim of this candidate.

## Active Asahi USB4 / Thunderbolt / DP research

The active host-router work is Asahi's
[`sven/tbt-wip`](https://github.com/AsahiLinux/linux/tree/sven/tbt-wip),
currently at `5265e38457df79188be2e13870192a1d488831ac`. Its Apple driver models an
ACIO/Host-Router Cortex-M3, RTKit boot, power domains, Apple NHI rings and
interrupts, an internal DART, USB3/PCIe/DP adapters, and out-of-band Type-C
cable notification. The head implementation currently matches
`apple,t8103-usb4-acio`; it is evidence and architecture for J414s, not a
drop-in t6020 runtime driver. Relevant primary changes are the
[Apple USB4/Thunderbolt driver](https://github.com/AsahiLinux/linux/commit/5265e38457df79188be2e13870192a1d488831ac),
[CD321x-to-Thunderbolt switch hook](https://github.com/AsahiLinux/linux/commit/827a9bfedbc78d7ad56c0c286382fe15d70d4f95),
and [t8103 ACIO/NHI device-tree description](https://github.com/AsahiLinux/linux/commit/f0daf084ff8f5717ec92bff380c816f9fb991475).

The corresponding m1n1 `tbt` head is
[`3e781e2d`](https://github.com/AsahiLinux/m1n1/commit/3e781e2d2582c0c05d70a243d5fb40ad9e253d81),
whose current delta is an ACIO alias correction. The old `dp-altmode-WIP`
branch remains useful historical evidence but is not the newest integration
line.

Appropriate host-only support has been added to `AppleTypeCCore`:

- CD321x status/data register vocabulary;
- fail-closed USB, DP, Thunderbolt, and USB4 transport decoding;
- DP pin-assignment decoding;
- Apple Host Router cable-information encoding with a full-width Enter Mode
  VDO.

That last width is intentional. The active WIP stores `enter_vdo` in a 16-bit
member while testing bit 24 for active-cable state. Aurora does not preserve
that truncation as an ABI without hardware evidence.

No runtime ACIO power transition, RTKit boot, NHI/DART setup, USB4 tunnel,
Thunderbolt enumeration, DP crossbar programming, or Windows device
publication was enabled. Before any such port can leave host-only status it
needs t6020/J414s register and power-domain evidence, ACPI resource design,
IOMMU isolation, recovery/teardown semantics, and a separate explicitly
authorized hardware plan. It remains secondary to left USB3 acceptance.

## Offline evidence completed

- m1n1 USB guest-handoff contract tests: 4 passed;
- m1n1 TPS6598x policy tests: normal and sanitized passed;
- m1n1 ATC PHY core tests: normal and sanitized passed;
- Mu USB3 deferred-handoff/profile tests: 18 passed;
- ABG USB handoff/boot/Mu/CLI/Windows-storage tests: 58 passed, including the
  acceptance pin and replacement-hash rejection;
- AppleTypeC host tests: normal and sanitized passed;
- AppleUsbDwc3 host tests: normal and sanitized passed;
- Windows INF binding tests: 9 passed.
- full m1n1 host build: passed (pre-existing unrelated compiler warnings only).

The exact future command is documentation only until explicit handoff. The
current hash mismatch is expected to make offline validation fail closed.
