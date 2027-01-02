# J813: adopting the live DCP session from Windows

> [!NOTE]
> **Historical J813 design note (superseded in part by PR #310 / PR #311).**
> Standalone `AppleDisplay.sys` (`ACPI\AURA8180`) has been retired into unified
> `AppleAgxWddm.sys`, and the DCP/display libraries moved from
> `drivers/AppleDcp/` and `drivers/AppleDisplay/` to `common/dcp/` and
> `common/display/`. On `unified-windows` HEAD, DCP mailbox reception is
> **IRQ-driven** (`AppleDisplayDirectInterruptRoutine` in
> `common/display/AppleDisplayDirectSessionPlatform.c`), brightness keys are
> shipped in `drivers/AppleMtpHid/AppleKeyboardFn.c`, and live-ADT dynamic
> board synthesis generalizes DCP adoption across M1–M6. The low-level H17G
> RTKit/AFK/IOMFB/DART protocol details below remain valid engineering
> reference; see [`common/display/README.md`](README.md) and
> [`common/dcp/README.md`](../dcp/README.md).

Design for stages 1 and 2 of DIRECT-DISPLAY-PLAN.md: AppleDisplay (standalone first,
later embedded in AppleAgxWddm) takes over the display coprocessor iBoot left
running, without stopping or restarting it, then drives it with the H17G IOMFB
protocol. Facts from the boot-56 probe (display-j813-probe-01/hardware-result.json)
and from Linux e50ba38 (spec: side-session notes linux-j813-dcp-startup-spec.md).

## Layers and what is reused

1. ASC transport. AppleRtkit/AppleAscCore: CPU block at disp-3 + 0x600000,
   mailbox at disp-3 + 0x608000, asc-mailbox-v4 offsets (A2I/I2A CONTROL
   0x110/0x114, SEND 0x800/0x808, RECV 0x830/0x838), identical to Linux
   drivers/soc/apple/mailbox.c and to J414s. Reused unchanged.
2. RTKit. AppleRtkit/AppleRtkitRuntimeCore in NTASI_RTKIT_BOOT_MODE_WAKE:
   CPU_CONTROL is never written; SET_IOP_PWR_STATE(INIT 0x220) wakes the live
   core, then HELLO / HELLO_ACK, EPMAP, endpoint starts, IOP and AP power ON.
   This is Linux apple_rtkit_wake(), the path dcp.c takes for J813
   (adopt_live_session; apple_rtkit_wake at dcp.c ~5421). J414s used the m1n1
   shape (writes RUN); J813 must not. Reused, new mode selection only.
3. RTKit system buffers (syslog, crashlog, ioreport, oslog as requested) and
   the dcpep 1-MiB shared memory: `common/dcp/AppleDcpRtkitTransportCore` over an
   `drivers/AppleDart/AppleDartHandoffCore` runtime on DCP stream 23. Reused; J813 needs
   its own arena (below).
4. dcpep endpoint 0x37 framing: `common/dcp/AppleDcpDcpepCore` + `AppleDcpDcpepRuntimeCore`
   (SetShmem, InitComplete, six 0x8000-byte channels, 12-byte call header).
   Expected reusable; to confirm against the Linux spec for H17.
5. IOMFB client: NEW for H17G (`common/dcp/AppleDcpIomfbV26ClientCore`): method table
   with H17G wire tags, callback handlers with Linux's replies, the start-up
   and client-open sequence, the default-framebuffer block, inherited boot
   mode. It uses the same synchronous ops interface as the J414s client
   (asi_dcp_iomfb_ops: a callback handler issues its nested calls and returns,
   and the runtime then acks, which is Linux's deferred ack). Swap, blank and
   brightness records already exist (`common/dcp/AppleDcpIomfbV26Core`).
6. Display J813 platform: resources (`common/display/AppleDisplayDirectCore`), mappings,
   IRQ-driven / polled service (`AppleDisplayDirectInterruptRoutine` in
   `common/display/AppleDisplayDirectSessionPlatform.c`), and WDDM display DDIs
   linked into `AppleAgxWddm.sys`.

## DART plan (from the boot-56 probe)

- All three streams are plain T8110 three-level (TCR 0x1, PA width 42), DVA
  window 0x100_0000_0000 + 64 GiB, one root table per stream:
  disp0 sid 0 root PA 0x103ffedc000, sid 16 root 0x103ffe9c000, DCP sid 23
  root 0x103ffeac000. All roots, tables and mapped pages are outside Windows
  RAM.
- iBoot occupies root slots 0..3 (first 128 MiB of the window) in stream 23
  and slots 0..2 in stream 0. The boot framebuffer is IOVA 0x10001f34000 in
  both 0 and 23.
- Our arena: root slots 4..11, IOVA [0x10008000000, 0x10018000000), 256 MiB,
  in stream 23 (RTKit and AFK buffers, dcpep shmem, D451 buffers), stream 16
  (D201 PIODMA maps of D451 buffers at the same DVA) and stream 0 (Windows
  surfaces), via ntasi_dart_handoff_map_pages_at / find_common_range. The handoff runtime claims only all-zero root slots and
  never rewrites a foreign entry; attach must fail if any slot in the arena is
  non-zero.
- Writing our root entries means mapping iBoot's root table pages read-write
  (MmMapIoSpaceEx PAGE_READWRITE | PAGE_NOCACHE; they are outside OS RAM),
  publishing with a barrier, then FLUSH_SID through TLB_COMMAND
  (ntasi_dart_t8110_handoff_invalidate). New leaf tables come from
  physically contiguous 16-KiB-aligned non-cached allocations.

## What the Linux start-up spec adds (side-session notes linux-j813-dcp-startup-spec.md)

- RTKit wake order: INIT, HELLO (Linux accepts versions 11..12), EPMAP
  replies, STARTEP for every advertised system endpoint below 0x20
  (1 crashlog, 2 syslog, 3 debug, 4 ioreport, 8 oslog, 0xa tracekit), IOP
  power ack, AP power ON (0x20) with its ack. Then 0x20 system (AFK rings),
  then STARTEP 0x2d (remote allocator, never answered; "without this one the
  display DART faults"), then STARTEP 0x37 and SET_SHMEM ((dva << 16) | 0x40).
- Syslog messages are echoed back as their ack; ioreport types 0x8 and 0xc are
  echoed; on t8142 Linux deliberately does not ack OSLog type 2.
- An RTKit buffer request with a non-zero IOVA names a buffer iBoot already
  mapped in stream 23: resolve it through the inherited tables (the boot-56
  probe saw 8 such runs), map it for the CPU, and send no reply.
- IOMFB: A401, then A427, the 21-step client-open sequence (A445 A411 A445
  A415 A450, nine A035 update_notify_clients, A414 A478 A457 A474 A478 A476
  A478), then A412. The D121 boot chain runs inside A401 (A385 A446 A039 A038
  A103 A445 A104 A105 A029 A468 A037 A000(value 1) A380 A465). Five methods
  use H17G wire tags (A029 A039 A038 A037 A035). A413 is never sent: the boot
  mode is inherited.
- 70 callbacks have handlers. Physical addresses go to the firmware: D411
  returns DVA = physical address for the seven register windows (disp-0..4,
  bw scratch 0x382720000, doorbell 0x3827a4000); D003 returns the scratch and
  doorbell physical addresses.
- D451 buffers live in stream 23; D201 maps the same DVA into disp0 stream 16
  (PIODMA). Framebuffers are in disp0 stream 0. So the arena must be free in
  streams 0, 16 and 23, and D451 allocations are placed where the range is
  free in both 23 and 16.
- D114 must answer the 'd' empty dictionary or the DCP NMIs about an hour
  later; D006 must carry 1.0 scale words or the DCP faults at DVA 0.
- Linux uses the mailbox receive interrupt (AIC 779); every send busy-polls
  the A2I FIFO for up to 500 ms. Timeouts: 1 s per RTKit step, 1 s for the AFK
  start ack, 3 s for A401 through A412.

## Service model

No DCP interrupt reaches Windows under Aura. A PASSIVE-level service worker
polls the I2A mailbox: tight (sub-millisecond spin with a bounded budget)
while a call or the boot handshake is outstanding, and on a timer
(about 1 ms) while presents are in flight, slower when idle. Vsync for DWM is
then timer-derived, as on J414s. Smooth DWM is expected to need Aura to own
AIC 776-779 for the guest; that is a separate Aura change.

## Hardware gates (each one-shot, armed, on time agreed with the GPU session)

- 5b: RTKit wake, endpoint map, system buffers mapped, syslog captured, no
  IOMFB traffic. Records the endpoint list and buffer requests.
- 5c: IOMFB start and client open on top of 5b, no swap.
- 5d: one blank swap and one restore present, brightness read back.
- 6: AppleDisplay owns the panel (POST ownership, presents, D3 -> blank).
Open question for 5b: whether the panel keeps scanning iBoot's framebuffer
while RTKit is adopted but IOMFB is not yet opened (Linux never stops in
between). If it does not, 5b and 5c merge.

## Failure model (platform layers)

1. CPU_CONTROL written on a live core (perturbs or restarts DCP): WAKE mode
   only; the replay fails on any CPU_CONTROL write.
2. A stale I2A message from iBoot's session mistaken for HELLO, or HELLO never
   arriving: bounded pre-HELLO budget, step-tagged timeout (existing runtime
   behaviour), no retry loop that resends INIT blindly.
3. Unsupported RTKit version in HELLO: refuse, do not ACK.
4. Endpoint map without 0x37 or the system endpoint: stop before starting
   any endpoint.
5. Buffer request the transport cannot satisfy, or a request carrying a
   firmware-provided IOVA (existing buffer): handled exactly as Linux does,
   never by guessing a size.
6. Arena slot not empty, root table PA in OS RAM, or a DART not in the probed
   state: refuse adoption before any write.
7. A PTE written but not flushed, or flushed before the write is visible:
   barrier, then FLUSH_SID with bounded BUSY polling; a flush failure keeps
   the pages owned (existing runtime rule) and stops.
8. Freeing memory the DCP may still use: nothing we gave the DCP is freed
   until it is quiesced or the machine reboots; on any failure after a buffer
   is handed over, the buffers stay allocated for the boot.
9. Polling too slowly for a firmware timeout: budgets measured per call in
   telemetry; the 5b/5c gates record the observed latencies.
10. Power-off path: set_power_state(0) is never sent on H17G; teardown is not
    attempted in the early gates (a failed adoption leaves the DCP for the
    next reboot).
12. The J414s fail-stop path stops the ASC CPU: asi_dcp_rtkit_transport_
    abort_boot() falls back to a bounded CPU stop. On J813 nothing can restart
    the DCP short of iBoot, so the J813 platform must never call it (or any
    CPU_CONTROL write); its failure path is "stop talking, keep every buffer
    allocated and mapped, leave the DCP running".
11. Two owners: AppleDisplay and BasicDisplay both believing they drive the
    panel. Until gate 6, AppleDisplay never acquires POST ownership; at gate
    6 it does so before its first present.
