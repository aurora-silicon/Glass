# Apple RTKit + AFK/EPIC shared library

This directory is a **shared C11 library, not a standalone Windows driver**: no
`.inx`, no `.vcxproj`, no ACPI enumeration ID, and no KMDF glue. It provides
five host-tested portable modules for Apple's ASC mailbox, RTKit management
lifecycle, and AFK/EPIC ringbuffer transport, linked directly into drivers
across the tree:

- `AppleAgxWddm` (all five modules, alongside [`../../common/dcp/`](../../common/dcp/) and [`../../common/display/`](../../common/display/))
- `AppleDisplayExt` (`AppleAfkRuntimeCore`)
- `AppleNvme` and `ApplePmp` (`AppleAscCore`, `AppleRtkitCore`, `AppleRtkitRuntimeCore`)
- `AppleSmc`, `AppleSmcGpio`, and `AppleAopAudio` (`AppleAscCore`, `AppleRtkitCore`)

## Modules (5)

- **`AppleAscCore.c` / `.h`** — the ASC CPU-control and mailbox MMIO transport
  beneath RTKit. CPU-control and mailbox apertures are separate, matching live
  device trees, with variant tables for T8015's `0x108/0x10c` control registers
  and the ASC-v4 `0x110/0x114` layout used by T8103 and newer ANS2/ANS3/DCP/PMP
  coprocessors. It preserves unrelated CPU-control bits, performs bounded
  polling when the AP-to-IOP mailbox is full, publishes payload before endpoint
  with a write barrier, and consumes IOP-to-AP payload/endpoint with a read
  barrier.

- **`AppleRtkitCore.c` / `.h`** — the pure RTKit coprocessor management-endpoint
  (EP 0) message codec (no MMIO/UEFI/WDK dependency):
  - **`MGMT_TYPE`** — bits `[59:52]`;
  - **`HELLO`** version negotiation — parses the peer's `[min, max]`
    (bits `[15:0]` / `[31:16]`), selects `want = min(MAX_VERSION, peer_max)`
    within the supported `[11, 12]` window, and encodes `HELLO_ACK`;
  - **`EPMAP`** — parses `base` (bits `[34:32]`), `bitmap` (bits `[31:0]`), and
    `DONE`, mapping set bits to endpoint `32 * base + bit`;
  - mailbox endpoint validation (`ep < 0x100`).

- **`AppleRtkitRuntimeCore.c` / `.h`** — the bounded RTKit lifecycle layered on
  `AppleAscCore`: IOP start/`INIT`, `HELLO` version negotiation, multi-message
  endpoint-map acknowledgement, system endpoints (TraceKit, crashlog, syslog,
  ioreport, and OSLog's distinct byte-size/page-IOVA format), IOP and AP
  power-on, runtime servicing, ordered AP-quiesce/IOP-sleep shutdown, and warm
  restart after SoC sleep. Shared DMA buffers are supplied via caller callbacks
  so consumers can map them through SART or DART.

- **`AppleAfkCore.c` / `.h`** — the pure AFK/EPIC framing codec for application
  endpoints `0x20`–`0x2f` (no MMIO/UEFI/WDK dependency, no dynamic allocation):
  - **Doorbell messages** — bits `[63:48]` (`RBEP_TYPE`) encode `RBEP_INIT`,
    `INIT_ACK`, `GETBUF`, `GETBUF_ACK`, `INIT_TX`, `INIT_RX`, `START`,
    `START_ACK`, `SEND`, `RECV`, `SHUTDOWN`, and `SHUTDOWN_ACK` with sizes and
    offsets in 64-byte blocks.
  - **Queue entries & EPIC framing** — 16-byte `afk_qe` header (magic `' POI'`
    = `0x20504F49`) wrapping a 16-byte `epic_hdr`, 24-byte `epic_sub_hdr`, and
    (for commands) a 30-byte `epic_cmd` out-of-line DMA descriptor (70-byte
    command payload), using explicit little-endian marshaling plus
    `_Static_assert`-verified packed wire structs safe under GCC, Clang, and
    MSVC.
  - **Ring wrap planning** — `ntasi_afk_tx_plan` / `ntasi_afk_rx_advance` ensure
    entries never straddle `bufsz`.

- **`AppleAfkRuntimeCore.c` / `.h`** — the stateful AFK ringbuffer runtime
  layered on `AppleAfkCore`. Implements the full ringbuffer bring-up and I/O
  state machine via caller-supplied buffer, send, and barrier callbacks
  (`ntasi_afk_runtime_ops`):
  - `ntasi_afk_runtime_start()` / `ntasi_afk_runtime_handle()`: drives
    `RBEP_INIT` → `INIT_ACK` → `GETBUF` (allocating and validating the 64-byte-
    aligned DVA) → `GETBUF_ACK` → `INIT_TX`/`INIT_RX` (validating non-overlap
    and deriving the ring header stride — `0x40` or `0x80` bytes via
    `stride_blocks` — from `(size - bufsz) / 3`) → `START` → `START_ACK`.
  - `ntasi_afk_runtime_tx()`, `ntasi_afk_runtime_rx_peek()`, and
    `ntasi_afk_runtime_rx_ack()`: perform shared-memory ring writes/reads,
    wrap handling, memory barriers, `rptr`/`wptr` updates, and `RBEP_SEND`
    doorbells.
  - `ntasi_afk_runtime_shutdown()` / `ntasi_afk_runtime_release()`: ordered
    `RBEP_SHUTDOWN` / `SHUTDOWN_ACK` and buffer release.

Validation is fail-closed throughout across all five modules.

## Left to platform callers

- **Platform MMIO & interrupt bindings** — mapping ASC/mailbox apertures from
  ACPI/ADT and wiring ISR/DPC or polling loops into `AppleAscCore` callbacks.
- **IOMMU / DMA buffer backing** — allocating shared buffers and mapping their
  DVAs through DART or SART (`ntasi_rtkit_runtime_ops` / `ntasi_afk_runtime_ops`).
- **Higher-level coprocessor services** — DCP EPIC services, iBoot/DPTX/IOMFB,
  and display session management live in
  [`../../common/dcp/README.md`](../../common/dcp/README.md) and
  [`../../common/display/README.md`](../../common/display/README.md) and are
  linked into `AppleAgxWddm`.

## Host tests

This directory contains **4** test suites under `tests/`:

- `tests/AppleAscCoreTests.c`
- `tests/AppleRtkitCoreTests.c`
- `tests/AppleAfkCoreTests.c`
- `tests/AppleRtkitRuntimeCoreTests.c`

Run them with strict warnings (`-std=c11 -Wall -Wextra -Wpedantic -Wconversion
-Werror`) and Clang ASan/UBSan:

```sh
tools/driver test rtkit
# or directly:
drivers/AppleRtkit/tests/run-host-tests.sh
```

`AppleAfkRuntimeCore` is additionally exercised end-to-end by the DCP and
display host suites (`tools/driver test dcp`, `tools/driver test display`, and
`tools/driver test display-ext`).

## Provenance and license

MIT-licensed, derived from Aura (inherited Asahi m1n1 `src/asc.c`,
`src/rtkit.c`, `src/afk.c`, `src/afk.h`) and cross-checked against Linux's
Apple RTKit/AFK drivers. Source files carry detailed provenance and MIT SPDX
headers.
