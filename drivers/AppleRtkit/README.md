# Apple RTKit + AFK/EPIC shared library

This directory is a **shared library, not a driver**: no `.inx`, no
`.vcxproj`, no `Build-Arm64.ps1`, no ACPI enumeration ID, and no KMDF glue.
It holds the two host-tested portable modules for the Apple coprocessor
mailbox transport that every coprocessor-backed driver in this tree builds on
— including `AppleDisplay`, which links the DCP portable runtimes from
`drivers/AppleDcp` and the RTKit/AFK modules here directly into its project,
exactly the way `AppleSpi3Diag` references `AppleSpiHid`'s shared modules.

## What's here

- **`AppleAscCore.c` / `.h`** — the real ASC CPU-control and mailbox MMIO
  transport beneath RTKit. CPU-control and mailbox apertures are deliberately
  separate, matching current device trees, with variant tables for T8015's
  `0x108/0x10c` control registers and the ASC-v4 `0x110/0x114` layout used by
  T8103 and newer ANS2/ANS3 chips. It preserves unrelated CPU-control bits,
  performs bounded service polling when the AP-to-IOP mailbox is full,
  publishes payload before endpoint with a DMA write barrier, and consumes
  IOP-to-AP payload/endpoint with a DMA read barrier. A fake MMIO backend
  verifies both variants, exact offsets, ordering, timeout behavior, CPU
  start/stop, and non-blocking receive.

- **`AppleRtkitCore.c` / `.h`** — the RTKit coprocessor mailbox message
  codec. Ported verbatim (MIT SPDX header and m1n1 provenance comments
  intact) from `~/Developer/WindowsASi/src/apple-rtkit-core/apple_rtkit.{c,h}`,
  itself a port of the MIT-licensed Aura (inherited Asahi m1n1) driver (`repos/aura/src/rtkit.c`,
  `asc.c`). RTKit is the message transport almost every Apple coprocessor
  speaks (ANS/NVMe, DCP display, SMC, SEP, ISP, SIO): a message is a 64-bit
  payload plus a one-byte endpoint (the ASC mailbox carries `msg0`=payload,
  `msg1`=endpoint). This module models the pure field packing of the
  management-endpoint (EP 0) handshake, with no MMIO/UEFI/WDK dependency:
  - **type** — `MGMT_TYPE` = bits[59:52];
  - **HELLO** version negotiation — parse the peer's `[min,max]`
    (bits[15:0]/[31:16]), choose `want = min(MAX_VERSION, peer_max)`, accept
    only if the supported window `[11,12]` overlaps the peer's, and build the
    `HELLO_ACK` carrying the chosen version in both fields;
  - **EPMAP** — parse `base` (bits[34:32]), `bitmap` (bits[31:0]), and the
    `DONE` bit, and map a set bit to endpoint `32*base + bit`;
  - mailbox endpoint validity (`ep < 0x100`, matching the recv-side check).

- **`AppleRtkitRuntimeCore.c` / `.h`** — the bounded lifecycle layered on
  `AppleAscCore`: IOP start/INIT, HELLO version negotiation, multi-message
  endpoint-map acknowledgement, all required system endpoints including
  TraceKit, crashlog / syslog / ioreport shared-buffer requests, OSLog's
  distinct byte-size/page-IOVA buffer format, IOP power-on, AP power-on, runtime
  servicing, and ordered AP-quiesce/IOP-sleep shutdown. Shared memory is
  supplied by callbacks so ANS can map it through SART in both Mu and Windows.
  The fake ASC backend verifies every emitted message, buffer address, power
  acknowledgement, timeout, and final CPU stop.

- **`AppleAfkCore.c` / `.h`** — the AFK/EPIC coprocessor framing codec that
  rides on top of the RTKit mailbox (application endpoints `0x20`-`0x2f`).
  Ported verbatim from
  `~/Developer/WindowsASi/src/apple-afk-core/apple_afk.{c,h}`, itself a port
  of the MIT-licensed Aura (inherited Asahi m1n1) driver (`repos/aura/src/afk.c`, `afk.h`), pinned
  against `common/dcp/README.md` SS2.2-2.4, SS5.1, SS5.4 in the
  WindowsASi tree. This is the transport DCP display and other coprocessor
  endpoints speak once the RTKit handshake above has brought the mailbox up.
  Two layers, both pure field packing with no MMIO/UEFI/WDK dependency and no
  dynamic allocation:
  - **Doorbell messages** — the 64-bit RTKit payload reserves bits[63:48] as
    an AFK message type (`RBEP_TYPE`). `RBEP_INIT`/`GETBUF`/`GETBUF_ACK`/
    `INIT_TX`/`INIT_RX`/`START`/`SEND`/`SHUTDOWN` bring up a pair of
    ringbuffers (TX = AP->DCP, RX = DCP->AP) inside a single GETBUF-allocated
    shared buffer, everything sized/offset in 64-byte blocks. The ring header
    lives at the start of that buffer: `bufsz`@0x00, `rptr`@0x40, `wptr`@0x80,
    ring data starting at 0xC0.
  - **Queue entries + EPIC framing** — once the rings are up, every entry
    starts with a 16-byte `afk_qe` header (magic `' POI'` = `0x20504F49`)
    wrapping a 16-byte `epic_hdr` + 24-byte `epic_sub_hdr`; commands
    additionally carry a 30-byte `epic_cmd` out-of-line descriptor pointing at
    pre-mapped tx/rx DMA buffers instead of inlining arguments — the full
    command QE payload is 16+24+30 = **70 bytes**.
  - **Ring index/wrap math** — entries never straddle the ring end: if a
    payload would overflow past `bufsz` from the current `wptr`, the 16-byte
    header is rewritten at offset 0 and the entry restarts there; the `rptr`
    consumer-side advance wraps the same way.

  All multi-byte wire values are marshaled as explicit little-endian bytes,
  so the codec's output does not depend on host endianness or compiler
  struct-layout ABI. The wire structs (`ntasi_afk_rb_hdr`, `ntasi_afk_qe`,
  `ntasi_epic_hdr`, `ntasi_epic_sub_hdr`, `ntasi_epic_cmd`,
  `ntasi_epic_cmd_msg`) exist so their `sizeof`/`offsetof` can be
  `_Static_assert`-pinned against the source layouts at compile time; the
  three PACKED structs use `__attribute__((packed))` under GCC/Clang and a
  `#pragma pack` region under MSVC (`cl.exe` cannot parse the attribute
  syntax), so this header is safe to include from the ARM64 KMDF build too.

Validation is fail-closed throughout: `ntasi_afk_getbuf_parse`/
`ntasi_afk_initrb_parse` reject any doorbell whose `RBEP_TYPE` doesn't match
the expected message; `ntasi_afk_qe_parse` rejects a bad `QE_MAGIC`;
`ntasi_epic_cmd_parse` rejects a payload whose header version/category isn't
the exact shape `afk_epic_command` builds. None of these silently accept
malformed input.

## Left to a live transport

Both modules are pure field packing; neither implements, and neither's tests
exercise, anything that requires live hardware or shared memory:

- **The platform binding for the ASC mailbox** — `AppleAscCore` now implements
  the MMIO transport itself, but Mu still needs ADT discovery/MMIO callbacks
  and Windows still needs ACPI resource mapping plus ISR/DPC integration.
- **The actual ring handshake** — `GETBUF` only arrives from running DCP
  firmware; allocating the buffer and mapping its DVA into the DART, sending
  `GETBUF_ACK`, and waiting for `INIT_TX`/`INIT_RX`/`START_ACK` all require a
  booted coprocessor.
- **Shared-memory ring I/O** — `ntasi_afk_tx_plan`/`ntasi_afk_rx_advance`
  compute *where* to write/read; actually writing the `afk_qe` + EPIC bytes
  into the ring buffer and updating `rptr`/`wptr` in shared memory (with the
  appropriate memory barriers) is transport work.
- **DART mapping** — `epic_cmd.rxbuf`/`txbuf` are DVAs; producing a valid DVA
  for a given physical/virtual buffer is `AppleDart`'s job plus a live IOMMU,
  not this codec.
- **Service discovery, std-service AP-calls, and the iboot/dptx/dcpep
  layers** — those live in the portable `drivers/AppleDcp` library and are
  composed by `AppleDisplay`; they are out of scope here.

Because this directory has no `.vcxproj`, **there is no KMDF build to verify
or claim unverified** — it is a pure host-tested C library. Its DCP-facing
consumers are linked into the cross-built `AppleDisplay.sys`; see
`../AppleDisplay/README.md` and `../AppleDcp/README.md`.

## Running the host tests

```sh
tests/run-host-tests.sh
```

The runner uses strict warnings (`-std=c11 -Wall -Wextra -Wpedantic
-Wconversion -Werror`) for both suites and repeats them under Clang
ASan/UBSan when Clang is available, mirroring `AppleSpiHid/tests/run-host-tests.sh`.

## Provenance and license

`AppleRtkitCore.{c,h}` and `AppleAfkCore.{c,h}` are MIT, ported from the
MIT-licensed Aura (inherited Asahi m1n1) drivers (`repos/aura/src/rtkit.c`, `asc.c`, `afk.c`,
`afk.h`) via the WindowsASi host-tested seams at
`~/Developer/WindowsASi/src/apple-rtkit-core/` and
`~/Developer/WindowsASi/src/apple-afk-core/`. All new glue in this directory
(this README, `.gitignore`, `tests/run-host-tests.sh`, and the two
`tests/Apple*CoreTests.c` files, which are otherwise unmodified copies of
the seams' own `test_apple_rtkit.c`/`test_apple_afk.c`) is MIT.
