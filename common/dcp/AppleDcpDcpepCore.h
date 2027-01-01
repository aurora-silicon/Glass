/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DCP_DCPEP_H
#define ASI_APPLE_DCP_DCPEP_H

/*
 * Classic Apple DCP "dcpep" full-RPC endpoint, host-testable codec.
 *
 * dcpep is RTKit application endpoint 0x37 (proxyclient/m1n1/fw/dcp/client.py:11
 * `0x37: DCPEndpoint`). Unlike the AFK/EPIC endpoints (0x20-0x2f, modeled in
 * src/apple-afk-core) and the "iboot" swap interface built on top of AFK
 * (endpoint 0x23, src/apple-dcp-iboot-core), dcpep has **no C implementation
 * in m1n1** -- it exists only in the MIT-licensed Python proxyclient tooling
 * (m1n1's proxyclient/m1n1/fw/dcp/dcpep.py, ipc.py, manager.py, client.py).
 * This module is a byte-exact port of dcpep.py's wire encoding; the worked
 * test vectors that pin it are in
 * drivers/AppleDcp/tests/AppleDcpDcpepCoreTests.c, which is the executable
 * form of that contract.
 * All source citations below are `dcpep.py:NN` unless another file is named,
 * and are paths inside the m1n1 checkout -- a sibling of this repository,
 * not vendored into it.
 *
 * ---- Two message layers ----
 *
 *  1. A 64-bit RTKit doorbell payload (the same "one message = 64-bit
 *     payload + endpoint byte" RTKit model every other endpoint uses,
 *     src/apple-rtkit-core), with a 4-bit TYPE field in bits[3:0]
 *     (`class DCPMessage(Register64): TYPE = 3, 0`, dcpep.py:11-12) selecting
 *     one of three sub-formats: SetShmem (TYPE=0, sent once at init to hand
 *     DCP the shared-memory region's DVA), InitComplete (TYPE=1, DCP->AP),
 *     and Msg (TYPE=2, every call/callback/ack after that).
 *  2. Inside the shared-memory region the SetShmem message points at
 *     (0x100000 bytes, dcpep.py:162), six fixed-offset, fixed-size (0x8000
 *     byte) channels (dcpep.py:126-131). A Msg's OFF/LEN fields address a
 *     byte range *within* whichever channel its CTX field selects
 *     (`CallContext`, dcpep.py:22-28). At that byte range sits a 12-byte call
 *     header -- `tag[4] (byte-reversed ASCII) | in_len u32 LE | out_len u32
 *     LE`, dcpep.py:64 -- followed immediately by `in_len` bytes of input
 *     argument data. `out_len` bytes are *reserved* right after the input
 *     (not written by the caller) for the callee to fill in later at the
 *     same offset (dcpep.py:65,71,105).
 *
 * ---- Inline arguments, not OOL (contrast with AFK/EPIC) ----
 *
 * AFK/EPIC commands (src/apple-afk-core's `ntasi_epic_cmd_pack`) never
 * inline their arguments: the 70-byte QE payload is a fixed-size descriptor
 * of {rxbuf DVA, txbuf DVA, rxlen, txlen} pointing at two pre-mapped,
 * per-endpoint DMA buffers reused across every command (afk.c:75-83,
 * 517-520) -- this is out-of-line (OOL) argument passing. Classic dcpep is
 * the opposite: there is no separate argument buffer or DVA descriptor at
 * all. The call header and the input bytes are written directly into the
 * fixed shared-memory call channel at a computed offset (dcpep.py:62-68,
 * `writemem(shmem + buf + off, data)`), and the reply bytes are written back
 * in place at `off + 12 + in_len` in that same channel (dcpep.py:83,
 * 109-110). `asi_dcpep_call_pack` reflects this directly: it takes the
 * argument bytes themselves (not a DVA), matching the wire format's
 * inline-only design.
 *
 * ---- What this module models beyond generic framing ----
 *
 * Most per-method argument/return *payload* structs remain firmware-version-
 * fluid -- `ipc.py` gates dozens of them on `Ver.check(...)` (V13_5 in
 * particular reshapes many calls). The J414s path is the deliberate
 * exception: the fixed macOS 13.5 A407/A408 swap-start/swap-submit payloads
 * below are ported from m1n1's V13.5 field order because they are required by
 * Asahi's 120 Hz timestamp workaround. Other method payloads remain outside
 * this codec's scope.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- Endpoint constant ---- */

#define ASI_DCPEP_ENDPOINT 0x37u /* client.py:11 */

/* ---- GENMASK helper (mirrors apple-afk-core's, kept local: this module has
 * no dependency on src/apple-afk-core, matching apple-dcp-iboot-core's
 * precedent of standing alone). ---- */
#define ASI_DCPEP_GENMASK(h, l) \
    ((((uint64_t)~0ull) - (((uint64_t)1 << (l)) - 1)) & (((uint64_t)~0ull) >> (63 - (h))))

/* ---- Message TYPE field, bits[3:0] (dcpep.py:11-12) ---- */

#define ASI_DCPEP_TYPE_MASK ASI_DCPEP_GENMASK(3, 0)

enum asi_dcpep_msg_type {
    ASI_DCPEP_TYPE_SET_SHMEM = 0,     /* dcpep.py:14-17 */
    ASI_DCPEP_TYPE_INIT_COMPLETE = 1, /* dcpep.py:19-20 */
    ASI_DCPEP_TYPE_MSG = 2,           /* dcpep.py:30-35 */
};

/* ---- SetShmem fields (TYPE=0, dcpep.py:14-17) ---- */

#define ASI_DCPEP_SETSHMEM_DVA_MASK ASI_DCPEP_GENMASK(63, 16)
#define ASI_DCPEP_SETSHMEM_DVA_SHIFT 16u
#define ASI_DCPEP_SETSHMEM_FLAG_MASK ASI_DCPEP_GENMASK(7, 4)
#define ASI_DCPEP_SETSHMEM_FLAG_SHIFT 4u
/* m1n1 commit 39f933ec documents the two operations carried by FLAG:
 * zero queries IOMFB's current shared-memory IOVA, while four installs the
 * DVA and begins the InitComplete handshake.  The endpoint initializer must
 * use SET; sending QUERY merely returns the current value and can never make
 * a fresh allocation ready. */
#define ASI_DCPEP_SETSHMEM_FLAG_QUERY 0u
#define ASI_DCPEP_SETSHMEM_FLAG_SET 4u

/* ---- Msg fields (TYPE=2, dcpep.py:30-35) ---- */

#define ASI_DCPEP_MSG_LEN_MASK ASI_DCPEP_GENMASK(63, 32)
#define ASI_DCPEP_MSG_LEN_SHIFT 32u
#define ASI_DCPEP_MSG_OFF_MASK ASI_DCPEP_GENMASK(31, 16)
#define ASI_DCPEP_MSG_OFF_SHIFT 16u
#define ASI_DCPEP_MSG_CTX_MASK ASI_DCPEP_GENMASK(11, 8)
#define ASI_DCPEP_MSG_CTX_SHIFT 8u
#define ASI_DCPEP_MSG_ACK_BIT 6u /* dcpep.py:34 */

/* ---- CallContext, the Msg.CTX enum (dcpep.py:22-28). Values 1 and 5 are
 * intentionally unused gaps in the source enum -- not a typo here. ---- */
enum asi_dcpep_ctx {
    ASI_DCPEP_CTX_CB = 0,
    ASI_DCPEP_CTX_CMD = 2,
    ASI_DCPEP_CTX_ASYNC = 3,
    ASI_DCPEP_CTX_OOBCB = 4,
    ASI_DCPEP_CTX_OOBCMD = 6,
    ASI_DCPEP_CTX_OOBASYNC = 7,
};

/* ---- Shared-memory region and channel geometry (dcpep.py:126-131, 162) ---- */

#define ASI_DCPEP_SHMEM_SIZE 0x100000u  /* ioalloc'd once at init, dcpep.py:162 */
#define ASI_DCPEP_CHANNEL_SIZE 0x8000u  /* every channel is this size */

#define ASI_DCPEP_CH_CMD_BASE 0x00000u
#define ASI_DCPEP_CH_OOBCMD_BASE 0x08000u
#define ASI_DCPEP_CH_ASYNC_BASE 0x40000u
#define ASI_DCPEP_CH_OOBASYNC_BASE 0x48000u
#define ASI_DCPEP_CH_CB_BASE 0x60000u
#define ASI_DCPEP_CH_OOBCB_BASE 0x68000u

/* ---- 12-byte call/callback header (dcpep.py:64, 101) ---- */

#define ASI_DCPEP_CALL_HDR_SIZE 12u
#define ASI_DCPEP_STRIDE_ALIGN 0x40u /* align_up(data_size, 0x40), dcpep.py:73 */

/*
 * PACKING PORTABILITY -- read before moving any struct across this line.
 *
 * asi_dcpep_call_hdr below is a dcpep wire-ABI layout and must be
 * byte-exact. GCC/Clang express that with `__attribute__((packed))`; MSVC's
 * cl.exe cannot parse that syntax at all (it previously blocked the entire
 * `gpu/agxkmd` Windows kernel driver build the same way -- see
 * src/agx-initdata-core/agx_initdata.h for that precedent and the fix this
 * mirrors), which matters here because a Windows DCP display driver built
 * with cl.exe would include this header.
 *
 * So: the attribute becomes ASI_DCPEP_PACKED (empty under MSVC), and MSVC
 * instead gets a `#pragma pack(push, 1)` region covering the struct.
 *
 * WHY A REGION AND NOT THE WHOLE FILE: this header also contains
 * `struct asi_dcpep_method` (further down, the pinned-method lookup table
 * entry), which is deliberately NOT packed -- it holds a `const char *name`
 * pointer and a `bool`, not wire bytes. Checked with
 * `grep -n "^struct \|ASI_DCPEP_PACKED\|^};" apple_dcp_dcpep.h`:
 * asi_dcpep_call_hdr is the ONLY PACKED struct in this file, so the region
 * below scopes to exactly that one struct rather than spanning to
 * asi_dcpep_method.
 *
 * This is verified, not asserted: the struct in the region carries a
 * `_Static_assert(sizeof(...) == N)` and per-field `offsetof` checks below,
 * so if MSVC's packing ever disagreed with the GCC/Clang layout the build
 * would fail rather than emit a driver with a silently wrong dcpep header.
 */
#if defined(_MSC_VER)
#  define ASI_DCPEP_PACKED
#  pragma pack(push, 1)
#else
#  define ASI_DCPEP_PACKED __attribute__((packed))
#endif

/* Wire layout of the 12-byte call header. Exists so its sizeof()/offsetof()
 * can be _Static_assert'd against dcpep.py's `struct.pack("<II", in_len,
 * out_len)` layout at compile time (mirrors apple_afk.h/apple_dcp_iboot.h's
 * approach); the pack/parse functions below still marshal explicit
 * little-endian bytes rather than relying on memcpy of this struct, so
 * output does not depend on host endianness or struct-layout ABI. */
struct asi_dcpep_call_hdr {
    uint8_t tag[4];    /* ASCII tag, byte-reversed on the wire */
    uint32_t in_len;
    uint32_t out_len;
} ASI_DCPEP_PACKED;

_Static_assert(sizeof(struct asi_dcpep_call_hdr) == ASI_DCPEP_CALL_HDR_SIZE,
               "dcpep call header size 12 (dcpep.py:64)");
_Static_assert(offsetof(struct asi_dcpep_call_hdr, tag) == 0, "call_hdr.tag offset");
_Static_assert(offsetof(struct asi_dcpep_call_hdr, in_len) == 4, "call_hdr.in_len offset");
_Static_assert(offsetof(struct asi_dcpep_call_hdr, out_len) == 8, "call_hdr.out_len offset");

/* ASI_DCPEP_PACK_POP -- end of the byte-exact wire-ABI region opened
 * above. asi_dcpep_method (below, a name/pointer lookup-table entry) is NOT
 * packed and must stay outside the pragma region. */
#if defined(_MSC_VER)
#  pragma pack(pop)
#endif

/* ---- Status codes ---- */

enum asi_dcpep_status {
    ASI_DCPEP_OK = 0,
    ASI_DCPEP_ERR_ARGUMENT = -1,  /* NULL pointer, or a malformed tag/ctx value */
    ASI_DCPEP_ERR_RANGE = -2,     /* offset/length outside the supplied buffer */
    ASI_DCPEP_ERR_TYPE = -3,      /* wrong Msg TYPE, or a ctx/ack combo the Rx
                                      * dispatcher (dcpep.py:133-153) rejects */
    ASI_DCPEP_ERR_NOT_FOUND = -4, /* tag not in asi_dcpep_pinned_methods */
};

/* ---- Message word pack/parse (64-bit RTKit payload, endpoint 0x37) ---- */

/* TYPE field, bits[3:0]. Always defined for any 64-bit value. */
uint8_t asi_dcpep_msg_type(uint64_t msg);

/* AP->DCP once at init: SetShmem(DVA=dva, FLAG=4).  FLAG=0 is the distinct
 * query operation and provably does not install the supplied DVA. */
uint64_t asi_dcpep_msg_set_shmem(uint64_t dva);

/* Parse a SetShmem message. Rejects (ASI_DCPEP_ERR_TYPE) anything whose
 * TYPE isn't ASI_DCPEP_TYPE_SET_SHMEM. */
int asi_dcpep_msg_set_shmem_parse(uint64_t msg, uint64_t *dva, uint8_t *flag);

/* DCP->AP: InitComplete, no payload fields (dcpep.py:19-20, 165-166). */
uint64_t asi_dcpep_msg_init_complete(void);
bool asi_dcpep_msg_is_init_complete(uint64_t msg);

/* Pack/parse a Msg word (dcpep.py:30-35). `ctx` is an asi_dcpep_ctx value
 * (or any 4-bit value on the wire -- asi_dcpep_msg does not itself
 * validate `ctx` against the enum, matching that CTX is an unconstrained
 * bitfield on the wire; validate separately with asi_dcpep_rx_classify if
 * the value came from an untrusted peer). */
uint64_t asi_dcpep_msg(uint8_t ctx, bool ack, uint16_t off, uint32_t len);

/* Rejects (ASI_DCPEP_ERR_TYPE) anything whose TYPE isn't
 * ASI_DCPEP_TYPE_MSG. */
int asi_dcpep_msg_parse(uint64_t msg, uint8_t *ctx, bool *ack, uint16_t *off, uint32_t *len);

/* ---- Channel geometry / index math ---- */

/* Base offset + size (always ASI_DCPEP_CHANNEL_SIZE) of the channel a
 * given CallContext names for the AP's *own* traffic on that context (i.e.
 * the DCPCallChannel/DCPCallbackChannel each CallContext value was
 * constructed with, dcpep.py:126-131). NOTE: this is NOT always the buffer
 * to read from when classifying an *inbound* message -- see
 * asi_dcpep_route_channel_base and the OOBCMD/OOBCB gotcha documented
 * there. Rejects (ASI_DCPEP_ERR_ARGUMENT) any ctx with no channel (the
 * gaps at 1 and 5, or ctx > 7). */
int asi_dcpep_channel_base(uint8_t ctx, uint32_t *base, uint32_t *size);

/* shmem_dva + channel_base(ctx) + off. Returns ASI_DCPEP_ERR_ARGUMENT for
 * an invalid ctx (see asi_dcpep_channel_base); does not itself bounds-check
 * off against the channel size (use asi_dcpep_channel_offset_valid). */
int asi_dcpep_channel_addr(uint64_t shmem_dva, uint8_t ctx, uint32_t off, uint64_t *addr);

/* off + data_size <= ASI_DCPEP_CHANNEL_SIZE (dcpep.py:66's
 * `assert (self.off + data_size) <= self.bufsize`). Overflow-safe. */
bool asi_dcpep_channel_offset_valid(uint32_t off, uint32_t data_size);

/* ---- Rx dispatch classification (mirrors DCPEndpoint.Rx, dcpep.py:133-153) ----
 *
 * dcpep's incoming-message routing is NOT a simple "ctx selects one of six
 * channels" table: an ACK (completion notice) for an AP-initiated CMD call
 * arrives with CTX equal to *either* CMD or CB; an ACK for OOBCMD arrives
 * with CTX equal to *either* OOBCMD or OOBCB; and, most surprisingly, a
 * brand-new unsolicited callback signalled with CTX==OOBCMD (ACK=0) is read
 * from the **OOBCB** channel buffer (0x68000), not the OOBCMD buffer
 * (0x8000) that ctx value's own channel_base would suggest (dcpep.py:145-146
 * `elif msg.CTX == CallContext.OOBCMD: self.ch_oobcb.cb(msg)` -- `ch_oobcb`
 * is the DCPCallbackChannel built with buf=0x68000, dcpep.py:130). This is
 * reproduced exactly, not simplified or "corrected".
 */
enum asi_dcpep_rx_route {
    ASI_DCPEP_RX_ACK_CMD,    /* ack for the AP's own CMD call (ctx CMD or CB, ack=1) */
    ASI_DCPEP_RX_ACK_OOBCMD, /* ack for the AP's own OOBCMD call (ctx OOBCMD or OOBCB, ack=1) */
    ASI_DCPEP_RX_CB,         /* new callback, read from the CB channel (ctx CB, ack=0) */
    ASI_DCPEP_RX_OOBCB,      /* new callback, read from the OOBCB channel (ctx OOBCMD, ack=0) */
    ASI_DCPEP_RX_ASYNC,      /* new callback, read from the ASYNC channel (ctx ASYNC, ack=0) */
    ASI_DCPEP_RX_OOBASYNC,   /* new callback, read from the OOBASYNC channel (ctx OOBASYNC, ack=0) */
};

/* Classify an incoming Msg's (ctx, ack) pair. Rejects (ASI_DCPEP_ERR_TYPE)
 * any combination outside the table above (dcpep.py:141, 152 `raise
 * Exception(f"Unknown RX ... channel {msg.CTX}")`). */
int asi_dcpep_rx_classify(uint8_t ctx, bool ack, enum asi_dcpep_rx_route *route);

/* The channel buffer base a given route actually reads from -- see the
 * OOBCMD/OOBCB note above. Only defined for the four non-ACK routes (a
 * completion ACK touches no channel buffer, it only flips a pending-call
 * flag: dcpep.py:56-60); returns ASI_DCPEP_ERR_ARGUMENT for
 * ASI_DCPEP_RX_ACK_CMD/ASI_DCPEP_RX_ACK_OOBCMD. */
int asi_dcpep_route_channel_base(enum asi_dcpep_rx_route route, uint32_t *base, uint32_t *size);

/* ---- Tag encode/decode (the A###/D### method-tag namespace) ---- */

/* Reverse a 4-byte ASCII tag ("A000" -> bytes 30 30 30 41), matching
 * `tag.encode("ascii")[::-1]` (dcpep.py:64). */
void asi_dcpep_tag_encode(const char tag[4], uint8_t out[4]);

/* Inverse of asi_dcpep_tag_encode, matching `data[:4][::-1].decode("ascii")`
 * (dcpep.py:100). tag_out is NOT NUL-terminated (exactly 4 bytes written). */
void asi_dcpep_tag_decode(const uint8_t in[4], char tag_out[4]);

/* AP->DCP call vs DCP->AP callback, by convention the first tag character
 * ('A'/'D'). manager.py's dispatcher uses exactly this test to reject
 * callback tags from the AP-call name lookup (manager.py:53
 * `tag.startswith("D")`). */
bool asi_dcpep_tag_is_call(const char tag[4]);
bool asi_dcpep_tag_is_callback(const char tag[4]);

/* Parse/format the "A###"/"D###" convention (kind = 'A' or 'D', num =
 * 0..999) every tag in ipc.py follows (e.g. A000, A407, D208). This is a
 * *naming* convention observed in ipc.py's method tables, not a constraint
 * dcpep.py's wire format itself enforces -- dcpep.py treats a tag as an
 * arbitrary 4-byte ASCII string (dcpep.py:64, 100). Rejects
 * (ASI_DCPEP_ERR_ARGUMENT) a tag/kind/num outside that convention. */
int asi_dcpep_tag_parse_num(const char tag[4], char *kind, uint16_t *num);
int asi_dcpep_tag_format(char kind, uint16_t num, char tag_out[4]);

/* ---- 12-byte call header pack/parse ---- */

int asi_dcpep_call_hdr_pack(const char tag[4], uint32_t in_len, uint32_t out_len,
                               uint8_t out[ASI_DCPEP_CALL_HDR_SIZE]);
int asi_dcpep_call_hdr_parse(const uint8_t in[ASI_DCPEP_CALL_HDR_SIZE], char tag_out[4],
                                uint32_t *in_len, uint32_t *out_len);

/* 12 + in_len + out_len (dcpep.py:65) -- the value carried in a Msg's LEN
 * field for this call, NOT the number of bytes actually written to shared
 * memory (the trailing out_len region is reserved, not written). */
uint32_t asi_dcpep_call_data_size(uint32_t in_len, uint32_t out_len);

/* align_up(asi_dcpep_call_data_size(in_len, out_len), 0x40) (dcpep.py:73)
 * -- how far a channel's stacking `off` cursor advances past this call. */
uint32_t asi_dcpep_call_stride(uint32_t in_len, uint32_t out_len);

/* off + 12 + in_len (dcpep.py:71 for an AP-initiated call, dcpep.py:105 for
 * an inbound DCP callback) -- where the out_len-byte reply/output lands. */
uint32_t asi_dcpep_call_out_off(uint32_t off, uint32_t in_len);

/*
 * Pack an AP->DCP call's on-wire bytes: the 12-byte header followed by
 * `in_len` bytes copied from `in` (mirrors dcpep.py:62-68's `data = tag[::-1]
 * + pack("<II", in_len, out_len) + inbuf`; `writemem` then writes exactly
 * those `12 + in_len` bytes -- the `out_len` reservation is not written).
 * Writes `12 + in_len` bytes to `out` (out_cap must be at least that) and
 * sets `*data_size` to `asi_dcpep_call_data_size(in_len, out_len)` -- the
 * value to put in the Msg word's LEN field and to feed to
 * asi_dcpep_call_stride. Rejects (ASI_DCPEP_ERR_ARGUMENT) NULL
 * tag/out/data_size, or NULL `in` with in_len > 0; rejects
 * (ASI_DCPEP_ERR_RANGE) out_cap too small.
 */
int asi_dcpep_call_pack(const char tag[4], const void *in, uint32_t in_len, uint32_t out_len,
                           uint8_t *out, size_t out_cap, uint32_t *data_size);

/*
 * Parse an inbound DCP->AP callback's header + locate its input/output byte
 * ranges (mirrors dcpep.py:98-105's `cb()`). `chan_buf`/`chan_buf_len` is the
 * callback channel's own buffer (index 0 == that channel's base, i.e. already
 * relative to whichever base asi_dcpep_route_channel_base returned);
 * `off`/`len` are the incoming Msg word's OFF/LEN fields. Unlike dcpep.py
 * (which silently truncates via Python slicing if `len` undershoots
 * `12 + in_len`), this rejects (ASI_DCPEP_ERR_RANGE) that case explicitly,
 * and rejects `off + len` overrunning `chan_buf_len`. `*in_data_off` is the
 * byte offset (within chan_buf) of the `in_len` input bytes;
 * `*out_off = asi_dcpep_call_out_off(off, *in_len)` is where the reply
 * must be written.
 */
int asi_dcpep_cb_parse(const uint8_t *chan_buf, size_t chan_buf_len, uint32_t off, uint32_t len,
                          char tag_out[4], uint32_t *in_len, uint32_t *out_len, size_t *in_data_off,
                          uint32_t *out_off);

/* ---- J414s / macOS 13.5 A408 swap payload ----
 *
 * Asahi's 120 Hz workaround is not an iBoot timing flag.  On J414s the DCP
 * accepts the 120 Hz timing only when the three timestamp fields in the
 * dcpep A408 `swap_submit_dcp` record are non-zero.  m1n1's V13_5 IPC layout
 * is used here because the target M2 Pro firmware is in that layout family.
 * The payload is kept separate from the framing functions above so a future
 * firmware revision can add a new versioned packer without changing the
 * endpoint ABI.
 */
#define ASI_DCPEP_SWAP_SURFACE_COUNT 4u
#define ASI_DCPEP_SWAP_SURFACE2_COUNT 5u
#define ASI_DCPEP_SWAP_REC_V13_5_SIZE 0x468u
#define ASI_DCPEP_IOSURFACE_V13_5_SIZE 0x22Cu
#define ASI_DCPEP_SWAP_START_V13_5_INPUT_SIZE 24u
#define ASI_DCPEP_SWAP_START_V13_5_OUTPUT_SIZE 24u
#define ASI_DCPEP_SWAP_SUBMIT_V13_5_INPUT_SIZE 0x1884u
#define ASI_DCPEP_SWAP_SUBMIT_V13_5_OUTPUT_SIZE 12u
#define ASI_DCPEP_SWAP_TS1_OFFSET 0x00u
#define ASI_DCPEP_SWAP_TS2_OFFSET 0x08u
#define ASI_DCPEP_SWAP_TS3_OFFSET 0x30u
#define ASI_DCPEP_SWAP_BL_VALUE_OFFSET 0x2EFu
#define ASI_DCPEP_SWAP_BL_POWER_OFFSET 0x2F3u
#define ASI_DCPEP_BACKLIGHT_DEFAULT_DAC UINT32_C(0x58F058D0)
#define ASI_DCPEP_BACKLIGHT_POWER_ON 0x40u

/* ---- V13_5 (A408) brightness, EDR and 10-bit surface colour ----
 *
 * The macOS 13.5 swap record carries brightness and EDR headroom as IEEE 754
 * binary64 nits gated by a five-byte flag array, at fixed offsets inside the
 * same 0x468-byte record the slots above live in (Linux
 * drivers/gpu/drm/apple/iomfb_template.h, DCP_FW_VERSION(13,3,0) branch -- the
 * template family this firmware reports as 13.5 -- whose static_asserts pin
 * bl_flags@0x2e7, bl_nits@0x2ec, bl_limit@0x2f4, edr_scale@0x2fc and
 * edr_headroom@0x363).
 *
 * Those bytes are also the historical m1n1 "unknown / backlight DAC / power"
 * triple, and the two readings agree byte for byte: bl_flags[0] is the low byte
 * of that u64 1, the DAC u32 at 0x2ef is bl_nits' mantissa bits 24..55, and
 * the 0x40 "power on" byte at 0x2f3 is bl_nits' own top exponent byte for any
 * 2..32767 nit value.  That is why the SDR path keeps writing the legacy bytes
 * verbatim instead of re-encoding: the panel already sees the identical
 * record.  The static asserts below keep the two views from drifting apart.
 *
 * Content colour is signalled per surface, not per record: the IOSurface
 * descriptor's fourcc/xfer_func/colorspace bytes tell DCP whether the pixels
 * are 8-bit BGRA SDR or 10-bit X2R10G10B10 and whether their transfer function
 * is SDR (13) or PQ/ST 2084 (16) in BT.2020 (9) primaries.  EDR -- "HDR is on
 * now, here is the headroom" -- is the separate brightness-side publication
 * that rides on the record bytes below.
 */
#define ASI_DCPEP_SWAP_BL_FLAGS_OFFSET 0x2E7u     /* u8 bl_flags[5] */
#define ASI_DCPEP_SWAP_BL_NITS_OFFSET 0x2ECu      /* binary64 driven nits */
#define ASI_DCPEP_SWAP_BL_LIMIT_OFFSET 0x2F4u     /* binary64 nits */
#define ASI_DCPEP_SWAP_EDR_SCALE_OFFSET 0x2FCu    /* binary64 unity/headroom */
#define ASI_DCPEP_SWAP_EDR_HEADROOM_OFFSET 0x363u /* binary64 headroom */

/* A bl_flags index must be 1 for the field it guards to be read.  Index 3 is
 * unused by anything this codec writes and stays clear. */
#define ASI_DCPEP_SWAP_BL_FLAG_NITS 0u
#define ASI_DCPEP_SWAP_BL_FLAG_LIMIT 1u
#define ASI_DCPEP_SWAP_BL_FLAG_EDR_SCALE 2u
#define ASI_DCPEP_SWAP_BL_FLAG_EDR_HEADROOM 4u

_Static_assert(ASI_DCPEP_SWAP_BL_FLAGS_OFFSET + 5u ==
                   ASI_DCPEP_SWAP_BL_NITS_OFFSET,
               "bl_flags is immediately followed by bl_nits");
_Static_assert(ASI_DCPEP_SWAP_BL_NITS_OFFSET + 8u ==
                   ASI_DCPEP_SWAP_BL_LIMIT_OFFSET,
               "bl_limit follows bl_nits");
_Static_assert(ASI_DCPEP_SWAP_BL_LIMIT_OFFSET + 8u ==
                   ASI_DCPEP_SWAP_EDR_SCALE_OFFSET,
               "edr_scale follows bl_limit");
_Static_assert(ASI_DCPEP_SWAP_EDR_HEADROOM_OFFSET + 8u <=
                   ASI_DCPEP_SWAP_REC_V13_5_SIZE,
               "edr_headroom is inside the V13_5 swap record");
/* The legacy triple is not a different encoding, only a coarser view of
 * bl_nits: DAC at mantissa bits 24..55, power as the exponent's top byte. */
_Static_assert(ASI_DCPEP_SWAP_BL_VALUE_OFFSET ==
                       ASI_DCPEP_SWAP_BL_NITS_OFFSET + 3u &&
                   ASI_DCPEP_SWAP_BL_POWER_OFFSET ==
                       ASI_DCPEP_SWAP_BL_NITS_OFFSET + 7u,
               "the m1n1 DAC/power bytes are the high bytes of bl_nits");

/* IOSurface descriptor bytes: format fourcc at +0x0b, xfer_func at +0x13,
 * colorspace at +0x14.  Values are Linux's iomfb_plane.h wire values, mirrored
 * in-tree by AppleDcpIomfbV26Core.h's H17G enums.  The BGRA/SDR pair is the
 * measured J416s default every shipped present already sends, so it keeps its
 * exact bytes. */
#define ASI_DCPEP_IOSURFACE_FORMAT_ARGB "ARGB" /* fourcc ('A','R','G','B'): 8-bit BGRA */
#define ASI_DCPEP_IOSURFACE_FORMAT_L10R "r01l" /* fourcc ('r','0','1','l'): X2R10G10B10 */
#define ASI_DCPEP_XFER_FUNC_SDR 13u
#define ASI_DCPEP_XFER_FUNC_PQ 16u    /* SMPTE ST 2084 */
#define ASI_DCPEP_COLORSPACE_SRGB 1u  /* J416s SDR default, preserved as measured */
#define ASI_DCPEP_COLORSPACE_BT2020 9u
#define ASI_DCPEP_COLORSPACE_P3_D65 12u

/* EDR headroom is published in thousandths, 1000 == unity, and the SDR
 * picture keeps its luminance while EDR content spends the headroom above it:
 * the panel is driven at sdr_nits * headroom / 1000.  16000 (16x) is the
 * policy ceiling, 10000 nits the most this codec will ask for. */
#define ASI_DCPEP_EDR_UNITY_X1000 1000u
#define ASI_DCPEP_EDR_HEADROOM_MAX_X1000 16000u
#define ASI_DCPEP_EDR_MAX_NITS 10000u
/* Overshoot ceiling published while headroom exists: 1.3x the driven nits. */
#define ASI_DCPEP_EDR_LIMIT_NUM 13u
#define ASI_DCPEP_EDR_LIMIT_DEN 10u

/* Exact IEEE 754 binary64 nearest numerator/denominator for the small
 * positive integers this record carries (nit values and thousandth ratios), by
 * integer long division: the kernel path never uses floating point.  Returns 0
 * for a zero numerator or denominator. */
uint64_t asi_dcpep_binary64_ratio(uint32_t numerator, uint32_t denominator);

/* Write the EDR publication for a PQ present into an already-built V13_5 swap
 * record: bl_nits = sdr_nits * edr_headroom_x1000 / 1000, the 1.3x overshoot
 * ceiling beside it, edr_scale = 1000 / headroom and edr_headroom =
 * headroom / 1000.  The limit flag stays clear at unity headroom, where there
 * is nothing above the SDR picture to license.  Rejects
 * (ASI_DCPEP_ERR_ARGUMENT) a NULL record, (ASI_DCPEP_ERR_RANGE) a zero or
 * above-ceiling driven nits, headroom below unity or above
 * ASI_DCPEP_EDR_HEADROOM_MAX_X1000. */
int asi_dcpep_swap_rec_set_edr(
    uint8_t swap_record[ASI_DCPEP_SWAP_REC_V13_5_SIZE], uint32_t sdr_nits,
    uint32_t edr_headroom_x1000);

/* swap_enabled/swap_completed are a per-slot bitmask, not a magic constant.
 *
 * Asahi (iomfb_template.c:1302-1333) uses IOMFB_SET_BACKGROUND|0x7 with
 * bg_color 0xFF000000 EXACTLY ONCE, as the startup clear of all four surfaces
 * ("The boot framebuffer in surface 0 sticks around").  A steady-state flip
 * instead sets BIT(slot) for the one live slot.  Sending the startup-clear
 * pattern on every present names slots 0/1/2 as enabled while supplying only
 * one surface and marking the other two null -- DCP acks the A408 and then
 * never completes the swap, which is exactly the submitted=1 completed=0
 * signature we measured on 0.1.316.
 *
 * The slot is not free either.  Asahi computes l = MAX_BLEND_SURFACES - zpos
 * with MAX_BLEND_SURFACES == 2, so a single unblended plane lands in slot 2,
 * and the comment above it is explicit: "Despite having 4 surfaces, we can
 * only blend two. Surface 0 is also unusable on some machines, so ignore it." */
#define ASI_DCPEP_SWAP_SET_BACKGROUND UINT32_C(0x80000000)
#define ASI_DCPEP_SWAP_STARTUP_CLEAR_MASK UINT32_C(0x7)
#define ASI_DCPEP_SWAP_MAX_BLEND_SURFACES 2u
/* zpos 0 -> MAX_BLEND_SURFACES - 0. */
#define ASI_DCPEP_SWAP_PRIMARY_SLOT ASI_DCPEP_SWAP_MAX_BLEND_SURFACES

/* Asahi's apple_plane_atomic_check rejects smaller blended destinations
 * because DCP can crash on them, and rejects pitches not aligned to 64 bytes.
 * The WDDM cursor uses a padded 128x128 linear surface so edge clipping still
 * submits at least a 32x32 plane. */
#define ASI_DCPEP_BLEND_MIN_WIDTH 32u
#define ASI_DCPEP_BLEND_MIN_HEIGHT 32u
#define ASI_DCPEP_BLEND_PITCH_ALIGNMENT 64u
#define ASI_DCPEP_CURSOR_SURFACE_MAX_WIDTH 128u
#define ASI_DCPEP_CURSOR_SURFACE_MAX_HEIGHT 128u

struct asi_dcpep_swap_submit_v13_5 {
    uint32_t swap_id;
    uint32_t surface_id;
    /* Which of the four surface slots carries the scanout.  Slot 0 is
     * unusable on some machines; use ASI_DCPEP_SWAP_PRIMARY_SLOT. */
    uint32_t surface_slot;
    /* Set on the first swap after takeover only.  Adds the background clear
     * to swap_enabled so the inherited surface 0 framebuffer stops sticking. */
    bool clear_surfaces;
    bool below_notch;
    uint64_t surface_iova;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    bool use_timestamps;
    uint64_t timestamp;
    /* A408 is also the firmware's backlight transaction.  False preserves
     * the historical m1n1 99-nit value byte-for-byte; true carries the
     * caller's cached brightness, including DAC zero at minimum luminance. */
    bool use_backlight;
    uint32_t backlight_dac;
    uint8_t backlight_power;
    /* Optional zpos-1 blend surface. The full-screen primary is zpos 0 in
     * slot 2; DCP maps zpos 1 to slot 1. Slot 0 stays unused because upstream
     * documents it as broken on some machines. */
    bool cursor_visible;
    bool cursor_clear;
    uint32_t cursor_surface_id;
    uint64_t cursor_iova;
    uint32_t cursor_width;
    uint32_t cursor_height;
    uint32_t cursor_stride;
    uint32_t cursor_src_x;
    uint32_t cursor_src_y;
    uint32_t cursor_dst_x;
    uint32_t cursor_dst_y;
    uint32_t cursor_rect_width;
    uint32_t cursor_rect_height;
    /* ---- 10-bit and HDR, opt-in and off by default ----
     *
     * A caller that leaves these four fields zero keeps the shipped 8-bit BGRA
     * SDR wire byte for byte.  Set them through
     * asi_dcpep_swap_submit_set_color rather than one at a time: the
     * combinations below are only valid together. */
    /* Primary surface is X2R10G10B10 (fourcc 'l10r') instead of 8-bit BGRA.
     * The cursor surface always stays 8-bit BGRA: Windows composites it over
     * either content encoding. */
    bool l10r;
    /* Publish PQ (SMPTE ST 2084) in BT.2020 primaries plus EDR headroom.
     * Requires l10r -- 8-bit BGRA cannot carry PQ, so asking for it is a
     * caller bug rather than something to round down silently. */
    bool pq;
    /* SDR desktop profile, independent of pixel depth. PQ always uses BT.2020. */
    bool sdr_p3;
    bool reset_edr; /* First powered SDR swap after extended range. */
    /* SDR brightness in integer nits, 1..ASI_DCPEP_EDR_MAX_NITS, never a DAC
     * value.  Read only when `pq` is set; the panel is then driven at
     * sdr_nits * edr_headroom_x1000 / 1000 so the SDR picture keeps the
     * luminance the user asked for. */
    uint32_t sdr_nits;
    /* EDR headroom in thousandths (1000 is unity, 16000 the policy ceiling).
     * Read only when `pq` is set, and required when it is. */
    uint32_t edr_headroom_x1000;
};

/* Validate the opt-in colour request on its own.  Returns ASI_DCPEP_OK for an
 * all-default (SDR BGRA) request and for SDR 10-bit; rejects
 * (ASI_DCPEP_ERR_ARGUMENT) PQ without a 10-bit surface, PQ without an SDR nits
 * figure, or EDR figures without PQ, and (ASI_DCPEP_ERR_RANGE) headroom
 * outside [1000, 16000] or driven nits outside 1..ASI_DCPEP_EDR_MAX_NITS.
 * asi_dcpep_swap_submit_v13_5_validate runs the same check, so a caller that
 * forgets it still cannot emit an inconsistent record. */
int asi_dcpep_swap_submit_color_check(bool l10r, bool pq, uint32_t sdr_nits,
                                      uint32_t edr_headroom_x1000);

/* Stamp the whole colour request in one step, after checking it with
 * asi_dcpep_swap_submit_color_check.  Nothing is written on failure, so a
 * rejected request leaves the config exactly as it was: call this every
 * present -- (false, false, 0, 0) for SDR, non-internal displays and any
 * fallback -- and present that same SDR path if it fails. */
int asi_dcpep_swap_submit_set_color(struct asi_dcpep_swap_submit_v13_5 *config,
                                    bool l10r, bool pq, uint32_t sdr_nits,
                                    uint32_t edr_headroom_x1000);

/* Validate all geometry/timestamp/backlight/colour invariants without writing
 * the fixed-size payload.  Present uses this before reserving a swap id so a
 * local argument error cannot be misclassified as an uncertain transport. */
int asi_dcpep_swap_submit_v13_5_validate(
    const struct asi_dcpep_swap_submit_v13_5 *config);

/* A407's inline InOutPtr(uint) + InOutPtr(IOUserClient) payload. */
int asi_dcpep_swap_start_v13_5_pack(
    uint32_t requested_swap_id,
    uint8_t out[ASI_DCPEP_SWAP_START_V13_5_INPUT_SIZE]);
int asi_dcpep_swap_start_v13_5_response_parse(
    const uint8_t *response, size_t response_size, uint32_t *swap_id,
    uint32_t *ret);

/* True for any valid non-zero panel geometry running at an exact 120 Hz
 * ProMotion fixed-rate mode (used as the fallback policy gate before setting
 * A408 per-swap timestamps when no TimingElements catalog mode is active). */
bool asi_dcpep_uses_timestamps(uint32_t width, uint32_t height,
                               uint32_t refresh_hz);
bool asi_dcpep_j414s_uses_timestamps(uint32_t width, uint32_t height,
                                       uint32_t refresh_hz);

/* Set ts1, ts2 and ts3 in an already-built V13_5 swap record.  The values are
 * intentionally opaque to DCP; Asahi observed that any non-zero value works.
 */
int asi_dcpep_swap_rec_set_timestamps(
    uint8_t swap_record[ASI_DCPEP_SWAP_REC_V13_5_SIZE], uint64_t timestamp);

/* Pack the V13_5 A408 method input (not the 12-byte dcpep call header).
 * The output is exactly ASI_DCPEP_SWAP_SUBMIT_V13_5_INPUT_SIZE bytes and
 * the corresponding A408 call reserves the fixed 12-byte response above. */
int asi_dcpep_swap_submit_v13_5_pack(
    const struct asi_dcpep_swap_submit_v13_5 *config,
    uint8_t out[ASI_DCPEP_SWAP_SUBMIT_V13_5_INPUT_SIZE]);

/* Decode the V13_5 A408 output: bool, opaque uint32, and return status. */
int asi_dcpep_swap_submit_v13_5_response_parse(
    const uint8_t *response, size_t response_size, uint8_t *out_bool,
    uint32_t *opaque_out, uint32_t *ret);

/* ---- D589 swap_complete_ap_gated: the present-completion / VBlank signal ----
 *
 * This is the ONLY signal on this hardware that says a submitted swap has
 * reached the panel.  There is no display-controller vblank interrupt: the
 * T6020 `dcp@389c00000` device-tree node carries no `interrupts` property at
 * all, only `mboxes = <&dcp_mbox>` (Asahi linux
 * arch/arm64/boot/dts/apple/t602x-die0.dtsi), and Asahi's DRM driver
 * registers no `enable_vblank`/`disable_vblank` and never calls
 * drm_vblank_init (drivers/gpu/drm/apple/apple_drv.c:213-223).  Its comment
 * at drivers/gpu/drm/apple/iomfb.c:231 states it directly: the driver
 * "waits for vblank (a DCP callback)".  Callback slot 589 is bound to the
 * swap-complete handler at drivers/gpu/drm/apple/iomfb_v13_3.c:96
 * (`[589] = trampoline_swap_complete`), whose handler
 * (iomfb_template.c:119-131) timestamps with ktime_get() and raises the DRM
 * page-flip/vblank event.  m1n1 names the same tag at
 * proxyclient/m1n1/fw/dcp/ipc.py:860.
 *
 * The signal is one-shot per submitted swap, never periodic: if no swap is in
 * flight the callback never arrives, which is why Asahi has to fake a vblank
 * on a 5 ms workqueue (dcp.c:213-220, scheduled from iomfb_template.c:1038
 * and :1384) and again on swap failure (iomfb_template.c:1137-1143).
 *
 * ---- UNRESOLVED SOURCE CONFLICT: the payload layout ----
 *
 * m1n1 and Asahi disagree about this callback's argument layout, and neither
 * is a capture of J414s V13.5 firmware, so this codec does NOT pick a winner.
 *
 *   m1n1 (proxyclient/m1n1/fw/dcp/ipc.py:426-430, 860), applying the V13_5
 *   gate:  swap_id uint(4) | unkBool bool(1) | swap_data InPtr(Bytes(0x12))
 *   inline value (18) | swap_info SwapInfoBlob (0x6c4 + 0x10 at V >= V13_5 =
 *   0x6d4) | unkUint uint(4) | one trailing InPtr null marker (1)
 *   = 0x6F0 bytes.
 *
 *   Asahi (drivers/gpu/drm/apple/iomfb_template.h:117-127) on its
 *   DCP_FW_VER >= 13.2 branch:  u32 swap_id | u8 unkbool | u64 swap_data |
 *   u8 swap_info[0x6c5] | u32 unkint | u8 swap_info_null
 *   = 0x6D7 bytes.
 *
 * They agree on exactly two things, and those two are the only fields the
 * present-completion path needs: `swap_id` is a little-endian u32 at offset
 * 0, and `unk_bool` is a byte at offset 4.  Everything past offset 5 differs
 * (8-byte vs 18-byte swap_data, 0x6c5 vs 0x6d4 swap_info), so this parser
 * decodes offsets 0 and 4 unconditionally, reports which candidate layout the
 * observed `in_len` matches (if either), and leaves the remainder opaque.
 * A live J414s dcpep trace is what resolves this; until then, guessing would
 * be the dishonest option.
 */

#define ASI_DCPEP_CB_SWAP_COMPLETE_TAG "D589"
#define ASI_DCPEP_CB_SWAP_COMPLETE_ID 589u
#define ASI_DCPEP_CB_SWAP_COMPLETE_INTENT_TAG "D591"
#define ASI_DCPEP_CB_SWAP_COMPLETE_INTENT_ID 591u

/* Fields both sources agree on. */
#define ASI_DCPEP_SWAP_COMPLETE_SWAP_ID_OFFSET 0u
#define ASI_DCPEP_SWAP_COMPLETE_UNK_BOOL_OFFSET 4u
#define ASI_DCPEP_SWAP_COMPLETE_COMMON_PREFIX_SIZE 5u

/* m1n1 V13_5 component sizes (ipc.py:426-430, 860). */
#define ASI_DCPEP_SWAP_COMPLETE_DATA_M1N1_SIZE 0x12u  /* SwapCompleteData */
#define ASI_DCPEP_SWAP_INFO_BLOB_BASE_SIZE 0x6c4u     /* SwapInfoBlob.unk */
#define ASI_DCPEP_SWAP_INFO_BLOB_V13_5_EXTRA 0x10u    /* Ver("V >= V13_5") */
#define ASI_DCPEP_SWAP_INFO_BLOB_V13_5_SIZE \
    (ASI_DCPEP_SWAP_INFO_BLOB_BASE_SIZE + ASI_DCPEP_SWAP_INFO_BLOB_V13_5_EXTRA)
#define ASI_DCPEP_SWAP_COMPLETE_M1N1_V13_5_INPUT_SIZE 0x6F0u

/* Asahi >= 13.2 component sizes (iomfb_template.h:117-127). */
#define ASI_DCPEP_SWAP_COMPLETE_DATA_ASAHI_SIZE 8u
#define ASI_DCPEP_SWAP_INFO_ASAHI_V13_2_SIZE 0x6c5u
#define ASI_DCPEP_SWAP_COMPLETE_ASAHI_V13_3_INPUT_SIZE 0x6D7u

/* The two candidate totals are derived, not transcribed: if either upstream
 * component size is ever corrected here, the arithmetic below fails the build
 * rather than silently accepting a stale total. */
_Static_assert(ASI_DCPEP_SWAP_COMPLETE_COMMON_PREFIX_SIZE +
                       ASI_DCPEP_SWAP_COMPLETE_DATA_M1N1_SIZE +
                       ASI_DCPEP_SWAP_INFO_BLOB_V13_5_SIZE + 4u + 1u ==
                   ASI_DCPEP_SWAP_COMPLETE_M1N1_V13_5_INPUT_SIZE,
               "m1n1 V13_5 D589 input size (ipc.py:426-430, 860)");
_Static_assert(ASI_DCPEP_SWAP_COMPLETE_COMMON_PREFIX_SIZE +
                       ASI_DCPEP_SWAP_COMPLETE_DATA_ASAHI_SIZE +
                       ASI_DCPEP_SWAP_INFO_ASAHI_V13_2_SIZE + 4u + 1u ==
                   ASI_DCPEP_SWAP_COMPLETE_ASAHI_V13_3_INPUT_SIZE,
               "Asahi >= 13.2 D589 input size (iomfb_template.h:117-127)");
_Static_assert(ASI_DCPEP_SWAP_COMPLETE_M1N1_V13_5_INPUT_SIZE !=
                   ASI_DCPEP_SWAP_COMPLETE_ASAHI_V13_3_INPUT_SIZE,
               "the two candidate layouts must stay distinguishable by length");

enum asi_dcpep_swap_complete_layout {
    /* in_len matched neither candidate: swap_id/unk_bool are still valid. */
    ASI_DCPEP_SWAP_COMPLETE_LAYOUT_UNKNOWN = 0,
    ASI_DCPEP_SWAP_COMPLETE_LAYOUT_M1N1_V13_5 = 1,
    ASI_DCPEP_SWAP_COMPLETE_LAYOUT_ASAHI_V13_3 = 2,
};

struct asi_dcpep_swap_complete {
    uint32_t swap_id;  /* offset 0, both layouts */
    uint8_t unk_bool;  /* offset 4, both layouts */
    /* Which candidate the observed length matched, and that length. Record
     * both: the observed length from a live capture is what settles the
     * conflict documented above. */
    uint8_t layout;      /* enum asi_dcpep_swap_complete_layout */
    uint32_t input_size; /* the in_len the callback header actually carried */
};

/*
 * Decode a D589 callback's input region. Requires only
 * ASI_DCPEP_SWAP_COMPLETE_COMMON_PREFIX_SIZE bytes, because that prefix is
 * all both upstream layouts agree on and all the present-completion path
 * needs. Rejects (ASI_DCPEP_ERR_RANGE) a shorter region.
 */
int asi_dcpep_swap_complete_parse(const uint8_t *input, size_t input_size,
                                  struct asi_dcpep_swap_complete *out);

/* ---- D592 abort_swap_ap_gated: "this swap will never complete" ----
 *
 * The counterpart edge to D589, and the one a Windows present pipeline needs
 * most: a present that silently never completes stalls the compositor queue
 * and eventually TDRs, so "dead" must be an observable outcome rather than a
 * timeout. Unlike D589 there is NO source conflict here -- m1n1
 * (proxyclient/m1n1/fw/dcp/ipc.py:863) and Asahi
 * (drivers/gpu/drm/apple/iomfb_template.c:1057-1061, whose handler takes a
 * bare `u32 *swap_id`) agree the whole argument is one little-endian u32.
 * Asahi currently only traces it; nothing upstream acts on it.
 *
 * D592 is not the only way a swap dies. Asahi's hotplug handler
 * (iomfb_template.c:1034-1039) notes that after an unplug "swap will not
 * complete until the next set_digital_out_mode" and fakes a vblank, and a
 * non-zero A408 return means no completion will ever follow
 * (iomfb_template.c:1137-1143). A consumer must treat all three as the same
 * outcome.
 */
#define ASI_DCPEP_CB_SWAP_ABORT_TAG "D592"
#define ASI_DCPEP_CB_SWAP_ABORT_ID 592u
#define ASI_DCPEP_SWAP_ABORT_INPUT_SIZE 4u

int asi_dcpep_swap_abort_parse(const uint8_t *input, size_t input_size,
                               uint32_t *swap_id);

/* ---- Inbound callback plan ----
 *
 * Everything a bounded synchronous dcpep runtime must work out before it can
 * service a DCP-initiated callback, derived in one pure step from the shared
 * region and the inbound 64-bit Msg word so it can be host-tested without a
 * mailbox. Mirrors Asahi's dcpep_handle_cb (drivers/gpu/drm/apple/iomfb.c:
 * 262-291) plus its dcp_ack (iomfb.c:218-224): locate the channel, parse the
 * 12-byte header, zero the reply region, run the handler, then acknowledge on
 * the context the callback arrived on.
 *
 * All offsets are relative to the base of the shared region, so a caller can
 * use them directly against the pointer it handed asi_dcpep_cb_plan_build.
 */
struct asi_dcpep_cb_plan {
    enum asi_dcpep_rx_route route;
    uint8_t ack_ctx;          /* the CTX value to echo back in the ack */
    uint64_t ack_message;     /* the ready-to-send 64-bit ack Msg word */
    uint32_t channel_base;    /* shared-region offset of the channel used */
    char tag[4];              /* NOT NUL-terminated */
    uint32_t in_len;
    uint32_t out_len;
    uint32_t in_offset;       /* shared-region offset of the input bytes */
    uint32_t out_offset;      /* shared-region offset of the reply region */
};

/*
 * Build the plan for an inbound dcpep Msg word that is a new callback (ACK
 * clear). Rejects (ASI_DCPEP_ERR_TYPE) a non-Msg word or an ACK -- an ACK is
 * the caller's own completion and touches no channel buffer. Rejects
 * (ASI_DCPEP_ERR_RANGE) any header whose input or reply region would leave
 * the selected channel or the supplied shared region.
 *
 * `shmem_size` must cover the whole 1 MiB dcpep region; the function does not
 * read `shmem` beyond the parsed header.
 */
int asi_dcpep_cb_plan_build(const uint8_t *shmem, size_t shmem_size,
                            uint64_t message, struct asi_dcpep_cb_plan *out);

/* ---- Pinned methods ----
 *
 * The only per-method facts common/dcp/README.md pins with a source
 * citation (SS2.6): these tags exist, their direction (A=call/
 * D=callback), and their name. The J414s V13.5 A407/A408 payloads and the
 * D589 common prefix are modeled above; the remaining method payloads are
 * explicitly out of scope -- see the header comment and README.md "UNKNOWN".
 */
struct asi_dcpep_method {
    const char tag[5]; /* NUL-terminated for convenience */
    const char *name;
    bool is_call; /* true: A### (AP->DCP); false: D### (DCP->AP) */
};

#define ASI_DCPEP_PINNED_METHODS_COUNT 7u
extern const struct asi_dcpep_method asi_dcpep_pinned_methods[ASI_DCPEP_PINNED_METHODS_COUNT];

/* Linear lookup by tag. Returns ASI_DCPEP_ERR_NOT_FOUND if `tag` isn't one
 * of asi_dcpep_pinned_methods. */
int asi_dcpep_lookup_pinned(const char tag[4], const struct asi_dcpep_method **out);

#endif
