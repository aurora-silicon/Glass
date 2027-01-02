# G17 compute submits: failure modes

Written before the code (repo AGENTS.md). Scope: running one Honeykrisp
`DRM_ASAHI_CMD_COMPUTE` on J813 (T8142, G17G, firmware 25G76) through the WDDM
KMD exactly as the public Linux M5 backend does at aurora-silicon/linux
`e50ba38b24140fc0751b811ea093c8f843bcec76`:

- `m5/drm.rs:272-303`: the compute admission;
- `m5/command.rs:1086-1199`: `translate_compute_command`;
- `m5/compute.rs`: the 40-register program and the 4 KiB descriptor;
- `m5/resources/application_compute.rs`: queue 12 install, the per-generation
  descriptor, the SKSM entry, the kick, publication and completion;
- `m5/resources.rs:496-588`: the outer record and the retired-graphics gate;
- `m5/live_boot.rs:447-513`: install-then-dispatch sequencing.

The portable port is `core/agxw_agx3_compute.{h,c}` *(formerly
`core/agxw_g17_compute.{h,c}`)*. The differential harness
is `integration/agx-wddm-g17-compute`. Kernel-mode wiring (`km/`, `job.c`) is
not part of it; the rows marked **KM** say what that wiring must do, and
section N (0.19.20.0) lists how the wiring can fail. Each row
gives what goes wrong, the consequence, what Linux does, and the check.
"Harness" means the differential E2E proves it byte-for-byte against the
unchanged Linux Rust. "Hardware" means only a boot can prove it.

## What Honeykrisp actually sends (from the early answer)

On M5 a J813 compute submit is one `DRM_ASAHI_CMD_COMPUTE` header (8 bytes)
plus a 128-byte `drm_asahi_cmd_compute`. That is Mesa's struct up to
`ts_end_copies`, with no SET_COMPUTE_ATTACHMENTS:
`asahi_append_compute_attachments` returns early unless the chip is G17P or
G18G. The payload is 152 bytes (exact prior) or 200 bytes (native ray query)
only when those features are advertised. Each dispatch record is 44 bytes:
a 40-byte direct launch plus a 4-byte barrier. One `0x40000000` terminator
closes each stream. A stream holding exactly one dispatch is
`end - base = 48`, the only shape Linux admits. hk appends later transfers
into the same open stream and merges adjacent CDM streams at
`vkEndCommandBuffer`. So multi-region copies, multi-level clears,
depth/stencil clear-only passes, back-to-back transfers and vkd3d-proton's
startup fill batch arrive as 92, 136, ... byte streams. Linux refuses those
with ENOTSUPP, and so must we (F12).

## A. Framing and payload parse

The layout is `asahi_drm.h` (Mesa `include/drm-uapi/asahi_drm.h`), which Linux
e50ba38 itself parses in `g18/uapi/command.rs:476-514`. m5/command.rs instead
parses an older 88-byte layout. This is the same deliberate difference as the
render port (`integration/agx-wddm-g17-translate`, E1).

| # | Failure | Consequence | Linux | Port / check |
|---|---|---|---|---|
| F1 | Header type other than COMPUTE (1) accepted on the compute route. | A render payload is parsed as compute. The control stream base is taken from `vdm_ctrl_stream_base`. | `UapiCommandParser` dispatches on type. | **KM**: route type 0 to render and type 1 to compute; refuse others (keep `AGXW_G17_REASON_CMD_TYPE`). |
| F2 | More than one hardware command, or SET_*_ATTACHMENTS / SET_COMPUTE_RESOURCES (type 6) before it. | Attachments are silently dropped, or a resource list is ignored. | `next_hardware` loop: attachments update state; type 6 is `CommandType` (EINVAL); a second hardware command is ENOTSUPP. | **KM**: one header, `size == CmdbufSize - 8`, as the render path does. The KMD must not advertise FEATURE_COMPUTE_RESOURCES (Mesa would then prepend type 6). An empty attachment list is what M5 Mesa produces. |
| F3 | Header barriers other than NONE/0. | It waits on a command that is not in this submit. | `BarrierFuture` (EINVAL) for the first command. | **KM**: `agxw_g17_single_command_barriers`, already used by render. |
| F4 | Payload shorter than 200 bytes not zero-extended, or tail bytes after 200 (or 264 with the suffix) not refused. | Garbage fields; truncation of a valid zero field is hidden. | g18 parser: zero-extend to 264; refuse any nonzero byte at `[unused_tail..]`. | `agxw_g17_parse_compute_command`. Harness: every length 0..300 and a nonzero byte at every offset, for each flag state. |
| F5 | `ts_end_copies` (0x40..0x80) or the G17P words (0x98..200: aux allocation, reserved, intersection pool/count/program/control) accepted. | A copy or ray-query feature is silently ignored. | `PayloadTail`. | Same parse. Harness sweeps them. |
| F6 | Flag bit 19 (`COMPUTE_G18_RESOURCES`) with a payload shorter than 264 bytes. | The suffix is read past the buffer. | `PayloadTruncated`; with it, the 16 suffix words at 200 are parsed and then refused by translate (`FlagsUnsupported`) or by admission (flags != 0). | Same. Harness. |
| F7 | Parsing at the m5 offsets (scs_layout/prior at 0x40/0x48/0x50, G18 suffix behind bit 2). | Mesa's `ts_end_copies[0..2]` would be read as scs/prior. Bit 2 is `DRM_ASAHI_COMPUTE_AS_BUILD` in asahi_drm.h. | m5 does that; g18 does not. | Ported as g18. Harness: the reference with the g18 parser swapped in must equal the C. Every difference from unchanged m5 must fall in a named payload class (nonzero 0x40..0x58, scs 0x80..0x88, prior 0x88..0x98, flag bit 2, flag bit 19). |
| F8 | Nonzero `prior_vdm` / `prior_cdm` (0x88/0x90) admitted. | An exact-prior dependency the KMD never enforces: ordering is silently lost. | m5 ignores them (wrong layout); the KMD advertises no EXACT_PRIOR_BARRIERS. | `PRIOR_REFUSED` (ENOTSUPP) after parse, before admission, as in render. C-only rule, documented class. |
| F9 | `scs_layout` (0x80) nonzero refused or used. | Mesa writes it only for native ray-query streams (200-byte form). | Passed through to `TranslatedComputeCommand::scs_layout`; the M5 descriptor ignores it. | Passed through, as Linux. Harness. |
| F10 | Fields read with the wrong width, endianness or offset (helper `binary/config/data` at 0x20/0x24/0x28; timestamps at 0x30..0x40). | Wrong admission decisions. | `get_u32/get_u64` LE. | Byte-by-byte LE reads. Harness compares every parsed field. |

## B. Admission (`drm.rs:272-298`)

| # | Failure | Consequence | Linux | Port / check |
|---|---|---|---|---|
| F11 | Any flag admitted. Mesa may set USES_MATRIX (16), NO_QUERY_ACCESS (17) or AS_BUILD (2); WIDE_VISIBILITY (1) and ADD3_PROOF (0) also exist. | Firmware runs a mode the descriptor does not encode. | `flags != 0` is ENOTSUPP. | `agxw_g17_admit_compute`. **KM**: do not advertise COMPUTE_NO_QUERY_ACCESS, COMPUTE_MATRIX or BOUNDED_AS_BUILD, or Mesa sets those bits and every submit is refused. |
| F12 | Stream longer than 48 bytes admitted. | Firmware accepts it, links it into the job list and never retires it. The ioctl times out after about 40 s, and the GPU session is faulted until reboot. | `saturating_sub(end, base) > 48` is ENOTSUPP. | Same check, same saturating arithmetic: `end < base` passes admission and fails translate with `AddressAlignment` (EINVAL). Harness: 0..4096-byte streams, 48/49/52/92/136, and `end < base`. |
| F13 | Sampler heap or count nonzero admitted. | The descriptor has no sampler registers, so the samplers are unbound. | ENOTSUPP (admission). `M5ApplicationCompute::new` refuses them again. | Both checks ported. |
| F14 | A timestamp with nonzero handle **or** offset admitted. | The stamp is never written; the client waits forever. | ENOTSUPP if any of the four words is nonzero. | Same. Harness: each word alone. |
| F15 | Check order changed (admission after translate). | Statuses change: ENOTSUPP vs EINVAL. Mesa treats ENOTSUPP as "drop the batch, session survives". | Parse (EINVAL), then admission (ENOTSUPP), then translate (EINVAL). | Same order. The C status keeps the stage. Harness compares statuses. |

## C. Translation (`command.rs:1114-1199`)

| # | Failure | Consequence | Linux | Port / check |
|---|---|---|---|---|
| F16 | Window not validated first. | A bad queue USC base is ignored. | `queue.validate()` first: `QueueUscAlignment`, then `QueueUscRange`. | Reuses `agxw_g17_queue_usc_window_validate`. Harness: misaligned base, base below `user_start`, `base + 2^32 > user_end`, overflow. |
| F17 | Unknown flags other than ADD3 not refused. | As F11. | `FlagsUnknownBits`. | Same mask. |
| F18 | Nonzero G18 suffix words not refused. | G18 resources are silently ignored. | `FlagsUnsupported` (after the flag check). | Same order. |
| F19 | Alignment rules off by one. | A misaligned CDM pointer leads to a firmware fault. | base & 3, end & 3, end <= base: `AddressAlignment`. | Same; harness walks each. |
| F20 | Stream coverage checked for write, or not at all, or with the wrong size. | The GPU fetches from unmapped memory: fault, then the 40 s hang. | `require_range(base, end - base, Read)`; size 0 or overflow is `AddressRange`. | Same. Harness logs every `covers()` call (address, size, access) and requires the same sequence. |
| F21 | Sampler validation order (count > 1024; heap/count pairing; heap & 7; range = count * 8, read). | Wrong status, or a sampler table outside the VM. | `validate_sampler`. | Ported (translate.c keeps its copy static). Reachable only in the translate op, because admission refuses samplers first. |
| F22 | Helper program nonzero not refused. | Scratch is never provisioned and the helper faults. | `HelperProgram` (EINVAL). | Same. |
| F23 | ADD3 proof path (flag bit 0): 3 attachments, each >= 256 bytes, coverage read/read/write in that order. | Wrong buffers. | Ported because translate allows it. Admission refuses the flag at submit. | Translate op only. The harness covers counts 0..4, sizes 255/256, each access. |
| F24 | Attachments checked for read instead of write, or the list ignored. | Shader writes land in memory the VM does not grant writable. | `validate_attachments`: every entry needs `require_range(.., Write)`. | Same. On M5 the list is empty (F2). |
| F25 | Terminator computed as `end` or `end - 8`. | Descriptor `+0xee0` names the wrong word: the CDM runs past the end or stops early. | `control_stream_end - 4`. | Same. Harness compares the output struct. |
| F26 | Output written on refusal. | A caller acts on half a translation. | `Err` returns no value. | The C writes `out` only on success. Harness pre-fills the output with a pattern. |
| F27 | `usc_exec_base` not taken from the window. | Wrong telemetry only: the M5 descriptor does not use it. | `queue.base`. | Same. |

## D. Address coverage beyond the stream

| # | Failure | Consequence | Linux | Port / check |
|---|---|---|---|---|
| F28 | `covers()` admits the driver arena. | A stream or attachment names driver state (USC blocks, compute storage, parameter buffer); a read leaks it, a write corrupts the job. | `user_range_contains`: address >= DRIVER_BASE, end <= USER_END, outside the VM's reserved range; then PTE checks. | **KM**: reuse job.c `translate_covers`: [DRIVER_BASE, USER_END), never [KERNEL_START, KERNEL_END). It is static today, so a job.c hook is needed. |
| F29 | Only the stream bytes are checked; the program/shader VAs inside the launch, the uniform ranges, indirect grids and every buffer the shader touches are not. | A bad VA faults on the GPU: firmware fault report (EIO) or no retirement (ETIMEDOUT). Either way the session is faulted. | Same: Linux validates nothing inside the stream. | Matches Linux. GPU faults must become device-lost (F49). Not provable offline. |
| F30 | A shader writes driver objects mapped in the client VM. | Job corruption. | The same exposure exists for render. | Not changed here. Noted for the paging/VM owners. |
| F31 | Read-only stream pages refused. | Mesa maps the stream BO GPU read-only (`PROT_GPU_SHARED_RO` in the Linux compute reference). | Read access is enough. | Access = Read. |

## E. Stream content ("opcodes")

Linux checks no word of the stream. A legal 48-byte window can still hold:
(a) Mesa's launch(40) + barrier(4) + terminate(4);
(b) a flush-only stream, barrier + terminate, 8 bytes and no dispatch;
(c) an indirect launch whose grid comes from memory (24+4+4 or 36+4+4 bytes);
(d) a STREAM_LINK (block type 1) that jumps to an unbounded stream elsewhere;
(e) garbage, or no `0x40000000` at `end - 4`.

| # | Failure | Consequence | Linux | Port / check |
|---|---|---|---|---|
| F32 | (d) Link escapes the 48-byte bound. | The F12 hang returns through a short window. | Not checked. | Matches Linux. Optional hardening, not Linux behaviour and not in this port: KM reads the window through the VM and admits only block types 0 (launch), 3 (barrier) and a final terminate. |
| F33 | (b) Zero-dispatch stream. | No native evidence for a dispatch-less queue-12 job. | Admitted by length. | Matches Linux. Hardware question. |
| F34 | (e) No terminator at `end - 4`. | Unknown; the CDM may continue. | Not checked. | Matches Linux. Same optional hardening as F32. |

## F. Workgroup and grid limits

| # | Failure | Consequence | Linux | Port / check |
|---|---|---|---|---|
| F35 | Huge grid (32-bit sizes), or local size above Mesa's advertised `maxComputeWorkGroupInvocations`. | One legal dispatch runs for seconds: the 10 s nominal poll (about 40 s observed) expires and the session faults. | No limit and no allowance flag (AS_BUILD refused). | Matches Linux. **KM**: the compute completion budget must stay below TDR and keep Linux's install (1 s) and dispatch (10 s) budgets. Not provable offline. |
| F36 | Zero grid. | hk emits no record for it (`!grid.count[i]` returns early). | n/a | n/a |

## G. Descriptor encoding (`compute.rs`, `application_compute.rs::encode_descriptor`)

| # | Failure | Consequence | Linux | Port / check |
|---|---|---|---|---|
| F37 | Register order or values wrong. The duplicates are easy to collapse: `0x0a731`, `0x1a440` (…4201 then …4209) and `0x0a599` (control_538 << 32 \| 0x400020, then the fixed 0x60…) appear twice. The primary and secondary arrays use **different** operand offsets for the same register numbers: 0x10099 is +0xf405 in the primary and +5 in the secondary; 0xa5c1 is +5 and +0xf405. | Wrong firmware state: a hang or bad output. | `build_m5_compute_registers` and the `secondary` table. | Harness: compute.rs compiled unchanged and compared on random and edge parameters; mutants swap the pairs. |
| F38 | `control_538 == 0` must select 0x60; the shift drops high bits. Mode is 0x14c08a60 or 0x10c08860, \| 0x80. | | As written. | Harness edges: 0, 1, 2^32, u64::MAX. |
| F39 | Checked adds wrap in C. | A descriptor with wrapped addresses. | `AddressOverflow`, nothing written. | Checked in C. Harness: operand/preempt bases near 2^64. |
| F40 | `cdm_terminator < cdm_base` admitted. | | `CdmTerminatorBeforeStream`. | Same. Unreachable after translate (`end >= base + 4`); harness calls the encoder directly. |
| F41 | Unaligned 8-byte stores at 0xf7c, 0xf84, 0xfb2, 0xfcb, or a byte at 0xfba/0xfd3, written as aligned words. | Neighbouring fields are clobbered. | Byte slices. | Byte stores. Harness compares all 4096 bytes. |
| F42 | Register counts `[37, 39, 39, 40]` at 0x18 as u16, context id at 0x0c as u32, `dispatch_identity >> 32` at 0xf20 but `& 0xffffffff` as u64 at 0xf68. | | As written. | Harness. |
| F43 | `encode_descriptor` order: Linux zeroes `0x4000..0x40c8`, writes SIGNALS at 0x4000 and 0x50 at 0x4010, **then** encodes the prefix, every generation. Skipping the zeroing leaves a stale completed count that satisfies the next generation's completion before it ran. | False completion: the next generation overwrites a live descriptor. | As written. A failed prefix encode leaves the scheduler words written. | Same order and partial-write behaviour. Harness compares the whole 64 KiB object. |
| F44 | Fixed inputs wrong: dispatch identity 0x1_00000001, 0x54b / 0xf5, flags 60a/60b false, preempt = storage + 0x20000, robustness = storage + 0x24000, private pool id = USC HARDWARE_ID 1, shared control = job USC control (JOB_HIGH + 0x1c000) enabled, owner 1, queue 12, ordinal 0, `submission_index = generation`, `event_machine_stamp = generation * 0x100`, stamps SIGNALS + 0x40/0x80, status SIGNALS + 0xc0/0xc8, zero page DESC + 0x8000, low alias DESC_LOW. | | As written. | Harness compares against the unchanged `application_compute.rs` with shimmed objects. |
| F45 | Generation outside 1..=0xffffff encoded. | Stamp collision or overflow. | EINVAL. | Same. Harness: 0, 1, 0xffffff, 0x1000000. |

## H. Queue 12 install (generation 1) and order

Linux order:
1. Owner refusals (ENOTSUPP), then queue-12 registration vacancy (EBUSY).
2. Descriptor (64 KiB, FW_PRIV_RW at DESC) and entry ring (128 KiB, FW_PRIV_RW at ENTRY), each with a GPU_SHARED_RW lower alias (DESC_LOW, ENTRY_LOW) that must translate to the same pages (EFAULT).
3. Signals (16 KiB, FW_SHARED_RW) with word 0 = 1.
4. The descriptor for generation 1.
5. Graph (64 KiB, FW_PRIV_RW) and list (16 KiB, FW_SHARED_RW), with list +8 = LIST.
6. The SKSM entry for stamp 1, the install and dispatch channel configs, and kick 1.
7. Graph contents: channel-state reset at `12 * 0xc0`; words +0x28/+0x2c/+0x40 = 2; +0x36..+0x38 = 0xff; POINTERS+0x50 = 0xffffffff; POINTERS+0x60 = 0x500; control bytes; the configs at CONFIG = 0xa800, +0x100 and +0x200; item pointers [CONFIG, DESC, CONFIG+0x100, CONFIG+0x200]; POINTERS+0x40 = 1.

Then:
8. Outer install record (inner head 1), doorbell, and a poll of up to 1 s for counters [1,1,1] plus `installed()`.
9. Dispatch: POINTERS+0x40 = 4, outer record with inner head 4, doorbell, and a poll of up to 10 s for completion.

| # | Failure | Consequence | Linux | Port / check |
|---|---|---|---|---|
| F46 | Install and dispatch configs crossed. Install has `install_queue`, `update_scheduler`, owner 0 and no event. The dispatch config has an event at the USC control (timestamp 1, index HARDWARE_ID 1), `update_context` and owner 1. | Firmware rejects the queue or never wakes it. | As written. | Harness compares the graph (64 KiB, sparse). |
| F47 | CONFIG computed as ITEMS + 0x500 (not × 8), or CONTROL overlap. | Records overwrite the pointer ring. | `ITEMS + 0x500 * 8`, asserted `<= CONTROL - 0x300`. | Harness; one mutant. |
| F48 | Compute submitted before any render retired, or a second compute owner created. | The USC owner, context and VM handoff do not exist yet. | `application_generation == 0`: ENOTSUPP. Graphics not retired: EBUSY. Owner exists, or `outer_head + 2 > 256`: ENOTSUPP. Generation >= 0xffffff: EBUSY. | `agxw_g17_compute_session_admit` ports the scalar gates. **KM**: the retired-graphics test (outer/inner heads, pair complete) is job.c's. |
| F49 | Install or dispatch timeout, firmware fault report, or a crashed role not treated as fatal. | A wedged queue 12 keeps accepting work. | `faulted = true`, VM status recorded, graphics quarantined, CPUs stopped: unusable until reboot. | **KM**: device lost (as render's job fault), never retry. Not provable offline. |
| F50 | Kernel VAs not mapped, or mapped with the wrong protection: GRAPH 0xfffffc20c0080000, LIST 0xfffffc20c0090000, ENTRY 0xfffffc20003d0000 / low 0x7000630000, DESC 0xfffffc20c0400000 / low 0x7000380000, SIGNALS 0xfffffc20c0410000. | Firmware fault at install. | `MappedObject::new_wc_at` and `map_alias_at`. | **KM** (job.c allocator and kernel mapper). Must not collide with the render job's QUEUE_HIGH/JOB_HIGH/ENTRY_HIGH objects; the port asserts the constants. Hardware. |

## I. Later generations

| # | Failure | Consequence | Linux | Port / check |
|---|---|---|---|---|
| F51 | Generation g staged before g-1 retired (counters != head(g-1) x 3, or not installed). | A live descriptor is overwritten. | EBUSY, nothing written. | Same; the checks read the graph bytes and the registration. Harness. |
| F52 | SKSM slot reused before its first use is proven empty (g < 256), or a pointer slot before the ring wraps (absolute < 0x500). | A stale record is re-executed. | EBUSY if any byte is nonzero. | Same. Harness: pre-dirtied slots at both bounds. |
| F53 | Pointer index wrong: `1 + (g-1)*3 + i`, mod 0x500, three items [DESC, CONFIG+0x100, CONFIG+0x200]. | Firmware reads garbage. | As written. | Harness: g = 2..0x1000 and the wrap points. |
| F54 | Kick not re-encoded for g (stamp g, count 1). | The dispatch never kicks. | `prepare_kick(g)`. | Harness. |
| F55 | Graphics stamp bit 12 not cleared before publishing. | A stale queue-12 notification completes the next generation early. | `graphics_stamp_flags &= !(1 << 12)`. | **KM** owns the stamp flags (boot.h). Documented hook. |

## J. Completion

| # | Failure | Consequence | Linux | Port / check |
|---|---|---|---|---|
| F56 | Completion inferred from counters alone, from render's 0xc00 bits, or with the wrong stamp (must be `g * 0x100`, list = LIST, queue 12). | False completion: the fence signals before the GPU wrote. | `counters == head(g) x 3 && complete_at(LIST, 12, g * 0x100)`, with submitted = signals[0], completed = scheduler+0xc, linked = scheduler+0x94, list[0..2], stamp = signals+0x40. | `agxw_g17_compute_read_completion` plus `agxw_g17_compute_complete`. Harness against the unchanged completion.rs. |

## K. Interaction with the retained render job and handoff

| # | Failure | Consequence | Linux | Port / check |
|---|---|---|---|---|
| F57 | Outer ring shared: every compute record advances the same outer head that render's `outer == [outer_head; 3]` checks. | The next render's completion gate never matches (or matches early). | One `application_outer_head` for both. | **KM**: job.c `outer_head` must advance for compute records too (hook: an outer-record publisher shared by render and compute). |
| F58 | Compute overlaps an in-flight render generation, or vice versa. | Linux never overlaps: one ioctl at a time under the runtime lock, each waiting for retirement. | Serialized. | **KM**: one generation in flight per job across both types, in the same pending queue and fence order. |
| F59 | Handoff to another VM without aliasing or scrubbing the compute storage. | The new VM sees the old client's operands, or faults on them. | `hand_off_application` before compute. | job.c already lists `compute` among aliased and scrubbed objects. Queue-12 kernel objects are boot-lifetime and name the same context. Verify on hardware. |
| F60 | Compute storage too small. | 128 KiB operands, preempt page at +0x20000 (+0x1480..+0x14a0 used), robustness page at +0x24000. | 0x28000 bytes. | job.c `COMPUTE_STORAGE_BYTES 0x28000`: matches. |

## L. Fences and refusals (KMD-only)

| # | Failure | Consequence | Port / check |
|---|---|---|---|
| F61 | A refused compute (ENOTSUPP) leaves its fence unsignalled. | Mesa waits forever. Linux signals the output fence with the error (`OutputPublication`). | **KM**: the render refusal path's fence handling applies unchanged. |
| F62 | ENOTSUPP and EINVAL collapsed. | Mesa cannot tell "drop the batch" from "bug". | The C keeps the stage (PRIOR/PROFILE/STREAM = ENOTSUPP; everything else EINVAL). **KM** maps them to STATUS_NOT_SUPPORTED and STATUS_INVALID_PARAMETER. |

## M. C representation pitfalls

| # | Failure | Check |
|---|---|---|
| F63 | `saturating_sub` written as plain subtraction. | Harness `end < base` cases. |
| F64 | `u16::try_from(head)` in the outer record. | Head < 0x500, so it always fits; ported as a check anyway. |
| F65 | `generation * 0x100` in u32. | Generation is capped at 0xffffff, so no overflow. |
| F66 | Struct padding serialized, uninitialised fields, NULL buffers with nonzero length. | The C refuses NULL with length (C-only); replay runs under ASan/UBSan. |
| F67 | Imports or stack use outside kernel limits. | Strict `-ffreestanding` build with the import set limited to memset/memcpy; clang-cl `/W4 /WX` for aarch64 and x86-64 Windows; aarch64 Windows frames < 4 KiB. |

## What this port does not prove

- That firmware 25G76 runs anything but the 48-byte one-dispatch shape (F12, F32-F34).
- That the queue-12 objects at those kernel VAs coexist with the KMD's render job: kernel mapper, protections, aliases (F50).
- Fault handling and timing budgets on hardware (F35, F49).
- Whether Honeykrisp's multi-dispatch streams can ever be admitted. That needs native evidence or a Mesa-side split (seal the stream after each dispatch on M5, as hk already does for G18G with `g18_dispatch_sealed`).

## N. Kernel-mode wiring (0.19.20.0)

Written before the code (repo AGENTS.md), for the rows above marked **KM**:
`km/AppleAgxWddmUnifiedRender.c` *(formerly `km/AppleAgxWddmG17Render.c`)*
(`AgxwG17RenderSubmitLocked`, `AgxwG17rPublish`,
the pending queue, the refusal evidence) and `core/agxw_agx3_job.c`
(`agxw_g17_job_check_compute`, `agxw_g17_job_submit_compute`, the compute
phases of `agxw_g17_job_service`). "E2E" names the case in
`integration/agx-wddm-g17-compute-km` that proves the row through the
production job core against the job suite's firmware model, extended with
queue 12. "Hardware" means only a boot can prove it.

Status classes. ENOTSUPP (Mesa drops the batch, the session survives) becomes
job result `AGXW_G17_JOB_ERR_UNSUPPORTED` and `STATUS_NOT_SUPPORTED`. EINVAL
(and EBUSY) become `AGXW_G17_JOB_ERR_TRANSLATE` / `ERR_BUSY` and
`STATUS_INVALID_PARAMETER`. Evidence: every compute refusal fills
`struct agxw_g17_job_refusal` with `job_check = AGXW_G17_JOB_CHECK_COMPUTE`
(6) and a compute step in `detail.step` (8 parse, 9 prior, 10 admission,
11 translate, 12 stream words, 13 session, 14 framing, 15 no render). The
REFUSAL line shows the step in `where[3:0]` and the status the check
returned; the persisted record keeps the covers() range, `command[0..4]` =
stream base, stream end, flags | sampler count << 32, the refused word's
offset (or the header's barriers), the refused word, and `retained[0..3]` =
the last retired render generation, the last retired compute generation, the
outer head and whether queue 12 has an owner.

### N1. Framing and routing (miniport)

| # | Failure | Consequence | Check | E2E |
|---|---|---|---|---|
| F68 | COMPUTE (type 1) still refused as in 0.19.19.0. | Every copy, fill, clear and the WSI present copy fails; no GPU desktop. | Type 0 routes to render, type 1 to compute; every other type keeps `AGXW_G17_REASON_CMD_TYPE` (F1, F2). | `render_then_compute_*`, `type_attachments_refused` |
| F69 | Compute framing looser than render's: `size` 0, above 1024, or not `CmdbufSize - 8`. | A second command or a truncated payload is parsed. | The render framing, unchanged; refused with `CMD_HEADER` plus compute evidence (step 14, status 0x6001). | `framing_size_refused` |
| F70 | Header barriers: 0 refused (Mesa's split streams wait on the previous one with 0) or NONE refused; or 1..0xfffe admitted. | Mesa's split batches fail, or a wait on a command that is not in the submit (Linux `BarrierFuture`). | `agxw_g17_single_command_barriers` (m5/command.rs:514-522: refuse only a barrier above the count so far, which is 0 for a submit's only command). A refusal is `CMD_HEADER` plus evidence (step 14, status `BARRIER_FUTURE`). | `barrier_zero`, `barrier_none`, `barrier_vdm_1_refused`, `barrier_cdm_1_refused`, `barrier_cdm_fffe_refused` |
| F71 | Compute before any render job (`Vm->Job == NULL`) opens a job, or is dropped silently. | The job sizes its objects from the first render command; a compute has none. Linux needs a retired render (`live_boot.rs:449`, ENOTSUPP). | Refused before anything is opened: its own reason `AGXW_G17_REASON_COMPUTE_NO_RENDER`, `STATUS_NOT_SUPPORTED`, and evidence (step 15, status 0x7000) through the refusal ledger. | `compute_before_render` |
| F72 | A compute behind a render that is still in flight (job open, generation 1 not retired) is refused as "no render". | Spurious refusals during the first frame. | Only `Job == NULL` is "no render"; otherwise the compute queues and publishes after the render retired. The job core's session gate refuses one published too early (step 13). | `compute_queued_behind_render` |
| F73 | The pending queue keeps only the payload; a queued compute is published as a render. | The compute bytes go through the render translator: refused at publication, which is terminal. | The pending slot keeps the header (`cmd_type`); `AgxwG17rPublish` routes on it. | `compute_render_compute_order` |
| F74 | Render and compute run concurrently, or fences retire out of order. | Linux serializes (one ioctl, wait for retirement). Overlap would race the shared outer ring. | One generation in flight per job across both types (`inflight_generation`); the queue publishes in fence order. | `compute_render_compute_order` |
| F75 | Compute check only at publication. A 92-byte stream queued behind a render is then refused from the service path. | A refusal there is terminal (adapter lost): every multi-dispatch copy would lose the GPU. | The full compute check (`agxw_g17_job_check_compute`) runs at `SubmitCommandVirtual`, before the queue; ENOTSUPP/EINVAL go straight back to dxgkrnl. Publication repeats it (the client may rewrite the stream); a refusal there stays terminal, as for render. | `stream_92_refused`, `stream_92_refused_while_render_inflight` |
| F76 | ENOTSUPP and EINVAL collapsed (F62). | Mesa cannot tell "drop the batch" from "bug". | PRIOR, PROFILE, STREAM, stream words, session, no-render: `STATUS_NOT_SUPPORTED`. Parse, translate, unreadable stream, framing: `STATUS_INVALID_PARAMETER`. | every refusal case checks the status |
| F77 | A compute refusal leaves no evidence, or only a render-shaped one. | Hardware refusals cannot be diagnosed. | Every compute refusal journals `COMPUTE_REFUSED` (or `COMPUTE_NO_RENDER`, `CMD_HEADER`) then a REFUSAL line, and the boot's first refusal is the persisted record (0.19.18.0 path, ledger shared with render). | `every_refusal_journaled` |
| F78 | Compute evidence read with render labels (`retained[]` as width/height). | Misleading receipts. | `job_check` 6 marks compute; the decoder (`decode-ddi-journal.py`) labels the compute steps, statuses and words. | decoder check |
| F79 | Caps: COMPUTE_RESOURCES, NO_QUERY_ACCESS, COMPUTE_MATRIX, BOUNDED_AS_BUILD or EXACT_PRIOR_BARRIERS advertised. | Mesa sets flags or prepends type 6, and every compute is refused (F11). | `agxw_agx3_params.c` unchanged: SOFT_FAULTS only. | params suite |

### N2. Stream words (a deliberate tightening over Linux)

Linux reads no word inside the stream (F32-F34). A 48-byte window can still
hold a STREAM_LINK (block type 1) that jumps to an unbounded stream, an
indirect launch (24 bytes) followed by records the CDM parses after it
(a link included), garbage, or no terminator. Firmware then runs past the
window: the F12 hang (about 40 s, session faulted until reboot). The KMD
reads the words through the job's VM and admits exactly two shapes:

- 48 bytes, one direct launch plus its barrier and the terminator (Mesa's
  `agx3_g17p_native_compute_launch_pack` + `agx3_cdm_barrier_pack` on M5):
  word 0 bits 31:27 zero (block type Launch, mode Direct; the indirect forms
  set bit 27 or 28); word 3 bit 30 set and bits 31, 29:8 clear (the program
  pointer's control word); words 7-9 (local size) in 1..0x7ff; word 10 a
  G17G barrier, `(w & ~0x1c1e) == 0x60000160` (flags 0..15, optional memory
  flush); word 11 `0x40000000`.
- 8 bytes, flush only: a G17G barrier or the SSTT flush-invalidate
  `0x60024102`, then `0x40000000`. Linux admits it by length.

| # | Failure | Consequence | Check | E2E |
|---|---|---|---|---|
| F80 | A link word anywhere in the window. | Escape to an unbounded stream: hang, session faulted. | Not one of the two shapes: ENOTSUPP (step 12, status 0x4100 + the word index), nothing published. | `stream_link_word_refused`, `stream_indirect_then_link_refused` |
| F81 | Unknown opcodes (block types 4-7), a barrier with `Returns` (bit 27) or other bits, a missing terminator. | Unknown firmware behaviour. | Same. | `stream_unknown_opcode_refused`, `stream_no_terminator_refused` |
| F82 | Indirect launches (32- and 44-byte streams) admitted because Linux admits them by length. | A 24-byte record leaves 16 bytes the CDM parses as more records. | Refused: neither shape (step 12, status 0x4000). Deliberate: `vkCmdDispatchIndirect` is not admitted until a native capture shows the firmware's view. | `stream_indirect_refused` |
| F83 | The words cannot be read (translation gone between translate and read; no `read_physical` op). | Admitting unchecked words. | EINVAL class (step 12, status 0x4200); nothing published. | `stream_unreadable_refused` |
| F84 | The words read through a mismatched cache alias, so stale. | A false refusal (or, with stale bytes that happen to form a valid record, a false admission). | Miniport: a bounded cached MDL alias of the VM-translated PFNs, `KeFlushIoBuffers` first, as the DMA-buffer fetch (`AgxwSubmitReadPhysical`) does. | Hardware |
| F85 | TOCTOU: the client rewrites the stream after the check. | The check is bypassed. | Not closable without copying the stream into KMD memory (the descriptor would then name a KMD page in the client VM). The check stops Mesa bugs, not a hostile client; the 10 s budget and device lost stay the backstop, as on Linux. | none (documented) |

### N3. Job core (`agxw_agx3_job.c`)

| # | Failure | Consequence | Check | E2E |
|---|---|---|---|---|
| F86 | Coverage checked against the whole VM. | A stream in the driver arena (F28). | `translate_covers` (static in job.c, used directly; the miniport reaches it through `agxw_g17_job_check_compute`): [DRIVER_BASE, USER_END) minus [KERNEL_START, KERNEL_END), then the VM walk. The refused range lands in the evidence. | `stream_in_driver_range_refused` |
| F87 | The session gate skipped or fed render-only state. | Compute before a retired render, a second owner, the outer ring wrapping during install (F48). | `agxw_g17_compute_session_admit(published, crashed, last retired render generation, compute generation, owner, outer_head)`: ENOTSUPP / EBUSY with evidence (step 13, 0x5000 \| errno). | `session_gate_*` (generation 0 refused) |
| F88 | The retired-graphics test skipped. | A compute overlaps a render whose records the firmware has not consumed. | `retired(j, j->generation)` (the render submit's own test): ERR_BUSY, nothing written. | `compute_busy_while_render_unretired` |
| F89 | `install_check` after allocating, or skipped. | Objects allocated for a queue the firmware already owns. | Before any allocation: ENOTSUPP / EBUSY (step 13, 0x5100 \| errno). | `install_registration_busy` |
| F90 | An allocation failure faults, or a mapping failure is retried. | A lost device for a transient allocation, or a second map over leaves the firmware may have seen. | Allocate all five objects first; an allocation failure is ERR_ALLOCATION with nothing mapped (what was allocated is kept and reused). From the first kernel mapping on, any failure faults. | `install_allocation_refused_then_ok` |
| F91 | Wrong VA, size or protection; alias not on the same pages; no TLB invalidate after the lower aliases. | Firmware fault at install (F50). | `map_kernel` (absent leaves only, every leaf verified): DESC FW_PRIV_RW + DESC_LOW GPU_SHARED_RW, ENTRY FW_PRIV_RW + ENTRY_LOW, SIGNALS FW_SHARED_RW, GRAPH FW_PRIV_RW, LIST FW_SHARED_RW; `same_backing` for both aliases; `agxw_g17_boot_invalidate` after. | model checks every leaf at the install doorbell; Hardware |
| F92 | Queue 12's registration read from 10/11's slots or a stale view. | Install never seen as complete, or a busy queue taken. | REGISTRATION + 12 * 0x28 and SCHEDULER_POINTERS + 12 * 8 through the read-only gfx-data view. | model writes them at install completion |
| F93 | Owner wrong. | Descriptor names the wrong storage, context or USC control. | `{j->compute.va, j->context, JOB_HIGH + 0x1c000}`. | model compares all five objects with the port's encoding for that owner |
| F94 | Install record while counters are not [0, 0, 1]. | Firmware sees a half-built queue. | `agxw_g17_compute_install_record_ready` (EBUSY): fault. | install doorbell check |
| F95 | The compute outer record does not advance `j->outer_head`. | Render's completion compares the consumers with a stale head: the next render never retires (timeout) or retires early. | `publish_compute_record`: one record at `outer_head` (all three consumers there first), producer `outer_head + 1`, `j->outer_head` and `trace.outer_head` advanced. | `compute_render_compute_order` (model consumes the cursor and checks every record) |
| F96 | Outer record bytes wrong. | Firmware kicks the wrong queue. | `agxw_g17_compute_outer_record` (install: head 1; dispatch g: head 1 + 3g). | model compares each record |
| F97 | Bit 12 of the stamp flags not cleared before a dispatch. | A stale queue-12 notification completes the next generation early (F55). | `boot->signalled[0] &= ~(1 << 12)` before the dispatch publish; bits 10/11 (render) kept. | `stale_bit12_does_not_retire` |
| F98 | Install retired on the counters alone. | Dispatch published to a queue the firmware has not registered. | Outer consumers at `outer_head`, counters [1, 1, 1] and `agxw_g17_compute_installed`. | install completion |
| F99 | Dispatch retired on the counters alone, or on render's 0xc00. | Fence signalled before the GPU wrote (F56). | Outer consumers at `outer_head` and `agxw_g17_compute_complete(g)`. | `render_then_compute_fill` checks the written bytes after retirement |
| F100 | No time budget, or render's. | A hang never faults; or a slow dispatch faults at 1 s. | Install 1 s, dispatch 10 s from its publication, on the 24 MHz counter (1 ms per service call without one). Timeout, a poll error (recovery report, crash) or any fault: `fault()` (both CPUs stopped, everything kept), ERR_TIMEOUT / ERR_FIRMWARE, the fence faulted, adapter lost. TdrDelay (2 s) normally fires first; either way the device is lost. | `compute_timeout_device_lost`, `compute_install_timeout_device_lost`, `compute_recovery_device_lost` |
| F101 | Generation g staged before g - 1 retired. | Live descriptor overwritten (F51). | Read-only pre-check (counters at head(g - 1), installed): ERR_BUSY with nothing written; then `agxw_g17_compute_stage_next`, whose failure after that faults. | `compute_render_compute_order` (generation 2) |
| F102 | Compute generations numbered with render's, or stored in the render generation records. | Wrong stamps (g * 0x100); render's 64 records consumed. | `j->compute_generation`, separate; compute never touches `generations[]` (the generation-ring change stays render-only). | `compute_render_compute_order` |
| F103 | Render after compute broken. | Render's `retired()` needs the outer consumers at `outer_head`, its inner heads and 0xc00. | Compute moves only `outer_head` (and bit 12). | `compute_render_compute_order` |
| F104 | Hand-off or scrub while a compute is in flight. | Compute storage scrubbed under the GPU. | `inflight_generation` is set for compute too, so `agxw_g17_job_handoff_ready` is 0. Queue-12 objects are boot-lifetime and not user objects; the compute storage is already scrubbed and aliased. | covered by the existing hand-off cases |
| F105 | Stall diagnostics read compute as render. | A compute stall journals render counters. | `agxw_g17_job_stall_progress`: phase 3 (the 2-bit field) and the compute generation while a compute is in flight. | `compute_timeout_device_lost` checks the progress |
| F106 | A compute failure's evidence is lost. | No diagnosis on hardware. | `trace.failed_stage` (compute stages 22-26) and `trace.detail` (outer, counters, completion words) are persisted with the job trace; the render post-mortem is unchanged. Only hardware shows what queue 12 really left. | `compute_timeout_device_lost`; Hardware |

### N4. Per-generation tib journal line (coordinator, 0.19.20.0)

| # | Failure | Consequence | Check | E2E |
|---|---|---|---|---|
| F107 | The WDDM path persists no generation record, so the tib each generation encoded is invisible on hardware. | Stage 1 regressions cannot be tied to a generation. | After each published render generation whose tib differs from the job's previous one (generation 1 always): one `AGXW_G17_REASON_TIB` line, detail = generation << 32 \| old tib << 16 (0xffff: none) \| new tib. | `tib_journal_lines` |

### N5. Not provable offline

- Queue 12 on firmware 25G76 beside the KMD's render job: the kernel VAs, the
  protections, the aliases, the registration words (F91, F92).
- That the install and dispatch complete within 1 s and 10 s, and what a
  dispatch fault looks like (F100, F106).
- That the cached alias reads what Mesa wrote (F84).
- That the 8-byte flush-only stream runs (F33, F82 indirect stays refused).

### N6. A TDR while a compute is outstanding (0.19.21.0, written before the case)

dxgkrnl declares a timeout at TdrDelay (2 s by default), counted from when it
handed the packet to the driver. The job core's own compute budgets are 1 s
for the install and 10 s for a dispatch, each from that phase's doorbell
(F100). So a dispatch that runs longer than about 2 s ends in
`DxgkDdiResetFromTimeout`, never in the job core's 10 s timeout. An install
can be reset too, when its packet's TDR clock started while a long render ran
ahead of it in the pending queue.

The G17 reset path is `AgxwG17RenderTimeout`. It takes no lock, because it
may run synchronously inside `DxgkCbNotifyInterrupt`. It sets
`TimeoutPending` and journals RESET (and, for the restart, RESTART) /
TIMEOUT with the outstanding fence count. The next service pass
(`AgxwG17rServiceLocked`) stops both firmware CPUs (`agxw_g17_boot_fault`,
detail 'TDR'), drops every outstanding fence and loses the adapter.

Until 0.19.21.0 no host case drove that path with a compute in flight.
F100's cases end in the job core's own budgets. render-start's A9 case
(`replay.c` `a9_*`) stops at the stall lines of a render. The compute-km
mirror had no reset at all.

| # | Failure | Consequence | Check | E2E |
|---|---|---|---|---|
| F108 | A TDR during a queue-12 dispatch is handled only partly: the pass faults the boot but still services the slot, or the compute's fence and the work queued behind it (a render, a second compute) are reported or published. | dxgkrnl is told about a fence it already reset. The queued work runs on firmware that the pass then stops. | The pass checks `TimeoutPending` before any slot. It calls `agxw_g17_boot_fault` (detail 'TDR'), then `AgxwG17rDropOutstanding` (QUEUED and PUBLISHED fences become DROPPED: popped, never reported), then `AgxwG17rLose`. No doorbell follows the reset, and every later submit is `LOST`. The job core is not called again: its `inflight_generation` still names the compute and `faulted` stays 0. | `tdr_during_compute_dispatch` |
| F109 | The dispatch was only slow, and the firmware completes it after the reset (stamp, counters, bit 12). | The same late report. | Nothing services the job after the pass. The job core cannot retire it on a faulted boot either: `service_compute` fails on `agxw_g17_boot_poll` (the boot is no longer usable) before it reads the completion, and render and compute submits return ERR_STATE. | `tdr_during_compute_dispatch`: the model completes the dispatch after the reset, and a stray `agxw_g17_job_service` must fault, not retire |
| F110 | A path other than the poll services the slot between `ResetFromTimeout` and the next pass: DestroyDevice's `AgxwG17rWaitIdleLocked`. | The compute retires and its fence is reported after the reset. The render queued behind it is published to firmware that the pass then stops. | Every path that services a slot first consumes a pending TDR: the same fault, drop and loss as the pass, so it does not service. | `tdr_then_destroy_before_poll` |
| F111 | A TDR during the queue-12 install. | As F108, with queue 12 half installed. | As F108: the adapter is lost through the reset, not through the 1 s install budget. Queue 12 is never used again (its boot-lifetime objects stay mapped and the firmware is stopped). | `tdr_during_compute_install` |
| F112 | A compute hang leaves no compute-shaped evidence before the TDR. | A TDR during compute on hardware cannot be told from a render hang. | The A9 probe's STALL lines at 700 and 1500 ms, both before TdrDelay, carry phase 3 and the compute stage (`agxw_g17_job_stall_progress`, F105). RESET carries the outstanding count. | `tdr_during_compute_dispatch` decodes both STALL lines |

Not provable offline: dxgkrnl's real ordering. Can DestroyDevice run between
the restart and the next poll (F110)? Does a DMA_COMPLETED for a fence older
than the reset get ignored or bugcheck? The km parts are mirrored in
`integration/agx-wddm-g17-compute-km/e2e.c`, not built.

## O. The generation ring (0.19.21.0, written before the code)

Step 5's ring (design note j813-g17-step5-frame-params-design.md section 4,
"E4"; checkpoint-3 plan KMD gap 3, "port Linux ring reuse up to 0xffffff").
Until 0.19.20.0 a job keeps one record per render generation in
`generations[AGXW_G17_JOB_GENERATIONS]` (64) and refuses the 65th submit
(`agxw_g17_job_submit`, and `agxw_g17_job_handoff_ready` refuses a hand-off
at the cap). One graph exists per boot (item 90), so every device and process
of a boot shares those 64 generations. A compositor that draws every frame
would be refused after about a second.

The records are KMD memory only. The firmware never reads them. What the
firmware does see is already a set of rings, ported from Linux but never run
past generation 64 on the host or on hardware, because the cap stopped every
run first:

- the SKSM entry slot `generation & 255` (render queues 10/11 and queue 12),
  checked for zero only while `generation < 256`;
- the pointer items `1 + 3(g - 1) + i` modulo 0x500, checked for zero only
  while the index is below 0x500. The inner head `(1 + 3g) % 0x500` first
  wraps at generation 427;
- the shared outer ring of 256 records. A render takes 2 records and a
  compute 1 (2 for the install), so the outer ring wraps at a generation that
  depends on the mix.

Linux numbers render and compute generations 1..0xffffff
(`MAX_GRAPHICS_GENERATION`) and stops there. It has no per-generation record
cap.

The change: render generation g's record lives in slot `(g - 1) % 64`.
`generation_count` becomes the number of valid slots, `min(newest begun, 64)`.
The 64 cap goes from submit and from `handoff_ready`. The 0xffffff cap stays.
Compute keeps no records (F102). The persisted `AgxwG17JobGenerations` keeps
its layout and length (`generation_count` records from slot 0). It becomes a
ring, read by generation.

"E2E" names a case in `integration/agx-wddm-g17-ring`. That suite runs the
production job core against the job suite's firmware model, with the
miniport mirrored as in compute-km. The cases go past generation 64 several
times, with render and compute mixed. "Hardware" means only a boot can
prove it.

### O1. Reuse against the firmware

| # | Failure | Consequence | Check | E2E |
|---|---|---|---|---|
| F113 | A slot is reused while its generation is still outstanding on the firmware. | Its record is overwritten while service still writes into it, so polls, counters and status of two generations mix. | Generation g begins only after `retired(j, g - 1)` with nothing in flight (the existing submit gate), so g - 64 retired 63 generations earlier. The slot is chosen from g itself, never from a counter. | `ring_long_mixed`: the model faults any doorbell before the previous generation completed, and each record is checked when its generation retires |
| F114 | The firmware rings that were never run past 64 break when they wrap: an SKSM slot reused at g >= 256 refused as busy (or a pre-dirtied slot admitted below 256); the pointer ring at absolute index 0x500; the inner head compared without the modulo; the outer ring at 256. | Busy refusals (terminal from the pending queue), a timeout, or the firmware reading a stale record. | As Linux: zero checks only below 256 / 0x500, heads modulo 0x500, outer index modulo 256, for queues 10/11 and 12. The model computes the heads with `agxw_g17_graphics_pointer_head` (until now it used `1 + 3g` and so could not see a wrap). | `ring_long_mixed` (render past generations 256, 427 and 512; compute past 427; several outer wraps); Hardware |
| F115 | The model wraps where the firmware does not, or the reverse (POINTERS +0x60 = 0x500 is the ring length the KMD gives the firmware; the consumer words are assumed to wrap with it, as Linux's completion check assumes). | Offline pass, hardware hang at generation 427. | Linux's `graphics_pointer_head` is the reference. No boot on either OS has passed generation 64. The first boot that does records the generations used. | Hardware |

### O2. Records, readers and evidence

| # | Failure | Consequence | Check | E2E |
|---|---|---|---|---|
| F116 | Service, failure or retirement writes the record of the wrong generation: `inflight(j)` from `generation_count - 1`, which stays at 63 after the first wrap. | Generation 65's polls, counters and status land in generation 64's slot. Generation 65's own record is never finished. | `inflight(j)` is slot `(inflight_generation - 1) % 64`, the same slot begin chose. Every record carries its generation, and a record whose generation differs from the one being serviced is never written. | `ring_long_mixed` (each record at retirement: generation, status 0, polls, draw < done counter, tib) |
| F117 | A reused slot keeps fields of its previous occupant (done_counter, polls, split fields, GPC words, tib). | A reader takes an unfinished generation for a finished one, or reads a field from 64 generations earlier. | `begin_generation` zeroes the slot before filling it (as today). | `ring_tdr_across_wrap`: the in-flight generation in a reused slot shows done_counter 0 and nothing of g - 64 |
| F118 | A reader of the persisted window assumes index i holds generation i + 1, or orders by index. | Generation 65's fault is reported as generation 1's, and the window looks out of order. | The value keeps its layout. Each record names its generation, and slot `(g - 1) % 64` is a pure function of it. The decoder (`decode-ddi-journal.py --registry`) decodes `AgxwG17JobGenerations`, orders by generation, checks the slot rule for every record, reports the window [oldest, newest], and marks a record with status 0 and no done counter as unfinished. | `ring_long_mixed`, `ring_fault_after_wrap`, `ring_tdr_across_wrap` (decoder verdicts) |
| F119 | The per-generation TIB line (F107) names a slot, or disagrees with the record after a wrap. | Stage 1 regressions are tied to the wrong generation. | The line carries the generation number (detail bits 63:32). While a generation is in the window, its record's tib_blocks equals the line's. | `ring_long_mixed` (tib 0 and 4 alternate across wraps; every TIB line is matched against the decoded window) |
| F120 | The compute evidence (F78, `retained[]`) or a render refusal's record is wrong past 64 generations or across an outer-ring wrap. A refusal consumes a slot. | Misleading receipts, or a refused submit that eats a record. | The evidence carries generation numbers (the last retired render generation, the compute generation) and the outer head modulo 256, never a slot. A refusal writes no record: `generation_count`, the window and every slot are byte-identical across it. | `ring_long_mixed`: a tib-8 render refusal and a 92-byte compute refusal after several wraps; the persisted record names render generation > 64 |
| F121 | Compute generations take render slots (F102), or a compute retirement ends the render's newest record. | Render records lost, and the window has fewer render generations than it should. | Compute never calls begin, inflight or end. The slots move only with render generations. | `ring_long_mixed` (the window holds only render generations; a render record is unchanged by the computes after it) |
| F122 | The BINDING line (A12) packs the job generation and the generations used in 20 bits each. | Past 1,048,575 generations (about 4.9 h at 60 frames/s) both wrap modulo 2^20, and a reader mis-attributes the device's binding. | Not changed here (it is a journal format change). SERVICE/OK, JOB_SUBMIT, TIB and the refusal record carry 32 bits. Open. | none (documented) |

### O3. Counters

| # | Failure | Consequence | Check | E2E |
|---|---|---|---|---|
| F123 | The 24-bit generation runs out (0xffffff, Linux's limit): a 0x1000000th generation is encoded, its stamp `g * 0x100` overflows u32, or the refusal is not clean. | Stamp collision with generation 0, or a fault. | Render: submit refuses at `generation >= 0xffffff` with ERR_STATE before any write (the session stays). Compute: session admit EBUSY. At 60 single-generation frames per second this takes 77.7 h, and a compositor with several generations per frame gets there sooner. The only way on is a reboot (one graph per boot). Open: how the firmware handles a stamp that wraps is unknown, so no wrap is attempted. | `ring_generation_cap` (white-box fast-forward of the job and the model to generation 0xfffffd, then three generations and the refusal) |
| F124 | `generation_count` or a record index overflows, or `generation_count` stops being the number of valid slots. | Persisting reads past the array, or persists stale slots. | `generation_count = min(g, 64)`, set at begin. The record count is bounded by the generation. The persisted size stays `generation_count * sizeof(record)`, at most 64 records. | `ring_long_mixed`, `ring_generation_cap` |

### O4. Faults, TDR and hand-off across a wrap

| # | Failure | Consequence | Check | E2E |
|---|---|---|---|---|
| F125 | A GPU fault in a generation past 64 is recorded in the wrong slot, or not at all. | The persisted window names the wrong generation as faulted. | `inflight_failed` ends `inflight(j)`, slot `(g - 1) % 64`, with the job result. | `ring_fault_after_wrap` (a recovery report at generation 131: slot 2 holds 131, ERR_FIRMWARE; slots 3..63 hold 67..127; device lost) |
| F126 | A TDR during the first generation that reuses a slot (N6 with a render): the in-flight record is left half-written or looks finished. | A hardware TDR receipt shows generation 129 as completed. | The in-flight record stays as begun (status 0, done counter 0). N6 applies: the TDR pass loses the adapter, and nothing is reported or published after the reset. | `ring_tdr_across_wrap` (generation 129 hangs; TDR at 2 s) |
| F127 | A hand-off after the cap generation: `handoff_ready` still refuses at 64 records, or the rebind and scrub touch the records. | The next device's open is refused (BUSY, item 90) once a boot has drawn 64 generations: a second app, or a DWM restart, never draws. | The cap goes from `handoff_ready` too. The scrub and rebind leave the records, and the next device's first generation continues both the numbering and the slots. | `ring_handoff_after_wrap` (device A draws 70 generations, scrub, rebind, device B draws 70 more) |
| F128 | The job suite's "cap" case and its mutant still expect the refusal at 65. | A suite red for the intended change. | The case becomes "ring": generation 65 retires into slot 0, slot 1 still holds generation 2, the post-mortem field after the array is untouched, and the session is hand-off ready. Its mutant becomes an unwrapped slot index. | job suite `ring` |

### O5. Not provable offline

- The firmware 25G76 rings past generation 64: SKSM slot reuse at 256, the
  pointer ring at 427, outer records after many wraps (F114, F115).
- Behaviour at the 24-bit limit beyond the clean refusal (F123).
- That a WDDM client survives the reboot that F123 eventually needs.
