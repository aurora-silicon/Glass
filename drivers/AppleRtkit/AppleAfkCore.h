/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_AFK_H
#define NTASI_APPLE_AFK_H

/*
 * Apple AFK/EPIC coprocessor framing codec, host-testable seam.
 *
 * Ported from the MIT-licensed m1n1 driver (repos/m1n1/src/afk.c, afk.h) and
 * pinned against common/dcp/README.md (SS2.2-2.4, SS5.1, SS5.4). AFK
 * ("Apple Framework Kit"?) is the framed ringbuffer transport DCP display and
 * other coprocessors speak on top of the RTKit mailbox (application
 * endpoints 0x20..0x2f; see src/apple-rtkit-core for the generic mailbox
 * codec). This is the "cleanest first seam" the DCP contract calls out: pure
 * field packing/unpacking, no MMIO/UEFI/WDK dependency, no dynamic
 * allocation. Shared-memory access, the ring handshake, and DART mapping stay
 * in the (live, untested-here) transport -- see README.md.
 *
 * Two layers are modeled:
 *
 *  1. Doorbell messages: the same 64-bit-payload-plus-endpoint-byte RTKit
 *     message, but AFK reserves bits[63:48] as a sub-protocol "type" field
 *     (RBEP_TYPE, afk.c:135) with its own message set (afk.c:117-130) used to
 *     bring up a pair of ringbuffers (TX = AP->DCP, RX = DCP->AP) in a
 *     GETBUF-allocated shared buffer.
 *  2. Once the rings are up, each ring entry is a 16-byte afk_qe header
 *     (afk.c:42-48) wrapping an EPIC message: a 16-byte epic_hdr + 24-byte
 *     epic_sub_hdr (afk.c:50-68), and for commands a 30-byte epic_cmd OOL
 *     descriptor (afk.c:75-83) that points at pre-mapped tx/rx DMA buffers
 *     rather than inlining arguments.
 *
 * All multi-byte wire fields are little-endian, matching the AArch64/x86
 * hosts this runs on; the pack/parse helpers marshal explicit LE bytes so the
 * codec does not depend on host struct layout or endianness.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* GENMASK(h,l): contiguous bit field, bits l..h inclusive (mirrors m1n1
 * types.h:54 GENMASK, used to build afk.c's RBEP_TYPE, GETBUF_x and INITRB_x
 * field masks). */
#define NTASI_AFK_GENMASK(h, l) \
    ((((uint64_t)~0ull) - (((uint64_t)1 << (l)) - 1)) & \
     (((uint64_t)~0ull) >> (63 - (h))))

/* Doorbell size/offset unit: everything RBEP_* measures in blocks is 64
 * bytes (afk.c:132 `#define BLOCK_SHIFT 6`). */
#define NTASI_AFK_BLOCK_SHIFT 6u
#define NTASI_AFK_BLOCK_SIZE  (1u << NTASI_AFK_BLOCK_SHIFT) /* 64 */

/* Doorbell field masks (afk.c:135-145). */
#define NTASI_AFK_RBEP_TYPE_MASK      NTASI_AFK_GENMASK(63, 48)
#define NTASI_AFK_RBEP_TYPE_SHIFT     48u
#define NTASI_AFK_GETBUF_SIZE_MASK    NTASI_AFK_GENMASK(31, 16)
#define NTASI_AFK_GETBUF_SIZE_SHIFT   16u
#define NTASI_AFK_GETBUF_TAG_MASK     NTASI_AFK_GENMASK(15, 0)
#define NTASI_AFK_GETBUF_ACK_DVA_MASK NTASI_AFK_GENMASK(47, 0)
#define NTASI_AFK_INITRB_OFFSET_MASK  NTASI_AFK_GENMASK(47, 32)
#define NTASI_AFK_INITRB_OFFSET_SHIFT 32u
#define NTASI_AFK_INITRB_SIZE_MASK    NTASI_AFK_GENMASK(31, 16)
#define NTASI_AFK_INITRB_SIZE_SHIFT   16u
#define NTASI_AFK_INITRB_TAG_MASK     NTASI_AFK_GENMASK(15, 0)
#define NTASI_AFK_SEND_WPTR_MASK      NTASI_AFK_GENMASK(31, 0)

/* Doorbell message types, RBEP_TYPE field values (enum RBEP_MSG, afk.c:117-130). */
enum ntasi_afk_rbep {
    NTASI_AFK_RBEP_INIT = 0x80,          /* AP->DCP, no payload (afk.c:642) */
    NTASI_AFK_RBEP_INIT_ACK = 0xa0,      /* DCP->AP, no payload */
    NTASI_AFK_RBEP_GETBUF = 0x89,        /* DCP->AP, SIZE/TAG (afk.c:201-202) */
    NTASI_AFK_RBEP_GETBUF_ACK = 0xa1,    /* AP->DCP, DVA (afk.c:207-208) */
    NTASI_AFK_RBEP_INIT_TX = 0x8a,       /* DCP->AP, OFFSET/SIZE/TAG (afk.c:217-219) */
    NTASI_AFK_RBEP_INIT_RX = 0x8b,       /* DCP->AP, same fields (afk.c:127) */
    NTASI_AFK_RBEP_START = 0xa3,         /* AP->DCP, no payload (afk.c:234-236) */
    NTASI_AFK_RBEP_START_ACK = 0x86,     /* DCP->AP, no payload (afk.c:254-255) */
    NTASI_AFK_RBEP_SEND = 0xa2,          /* AP->DCP, WPTR (afk.c:340-343) */
    NTASI_AFK_RBEP_RECV = 0x85,          /* DCP->AP, no payload (afk.c:243-253) */
    NTASI_AFK_RBEP_SHUTDOWN = 0xc0,      /* AP->DCP, no payload (afk.c:666) */
    NTASI_AFK_RBEP_SHUTDOWN_ACK = 0xc1,  /* DCP->AP, no payload (afk.c:258-259) */
};

/* afk_qe.type values, enum EPICType (afk.c:28-33). */
enum ntasi_epic_type {
    NTASI_EPIC_TYPE_NOTIFY = 0,
    NTASI_EPIC_TYPE_COMMAND = 3,
    NTASI_EPIC_TYPE_REPLY = 4,
    NTASI_EPIC_TYPE_NOTIFY_ACK = 8,
};

/* epic_sub_hdr.category values, enum EPICCategory (afk.c:35-40). */
enum ntasi_epic_category {
    NTASI_EPIC_CAT_REPORT = 0x00,
    NTASI_EPIC_CAT_NOTIFY = 0x10,
    NTASI_EPIC_CAT_REPLY = 0x20,
    NTASI_EPIC_CAT_COMMAND = 0x30,
};

/* afk_qe.magic, QE_MAGIC = ' POI' = 0x20504F49 (afk.c:133; multi-char
 * constant, byte order in memory is "IOP ", afk.c:277). */
#define NTASI_AFK_QE_MAGIC 0x20504F49u

/*
 * Ring header layout inside the GETBUF-allocated buffer (struct afk_rb_hdr,
 * afk.c:11-19). All fields are u32, so on any conforming C implementation
 * this struct's natural layout already matches the wire offsets below (no
 * PACKED attribute needed -- mirrors that the source struct is unpacked too).
 * `rb->buf = hdr + 1` (afk.c:158) puts ring data right after the header, so
 * NTASI_AFK_RB_HDR_SIZE doubles as the data start offset.
 */
struct ntasi_afk_rb_hdr {
    uint32_t bufsz;      /* off 0x00: payload bytes, excludes this header */
    uint32_t unk;
    uint32_t _pad1[14];
    uint32_t rptr;        /* off 0x40 */
    uint32_t _pad2[15];
    uint32_t wptr;        /* off 0x80 */
    uint32_t _pad3[15];
};
#define NTASI_AFK_RB_HDR_BUFSZ_OFF 0x00u
#define NTASI_AFK_RB_HDR_RPTR_OFF  0x40u
#define NTASI_AFK_RB_HDR_WPTR_OFF  0x80u
#define NTASI_AFK_RB_HDR_DATA_OFF  0xC0u /* == sizeof(struct ntasi_afk_rb_hdr) */

_Static_assert(sizeof(struct ntasi_afk_rb_hdr) == NTASI_AFK_RB_HDR_DATA_OFF,
               "afk_rb_hdr size must be 0xC0 (afk.c:11-19)");
_Static_assert(offsetof(struct ntasi_afk_rb_hdr, bufsz) == NTASI_AFK_RB_HDR_BUFSZ_OFF,
               "afk_rb_hdr.bufsz offset");
_Static_assert(offsetof(struct ntasi_afk_rb_hdr, rptr) == NTASI_AFK_RB_HDR_RPTR_OFF,
               "afk_rb_hdr.rptr offset 0x40 (afk.c:15)");
_Static_assert(offsetof(struct ntasi_afk_rb_hdr, wptr) == NTASI_AFK_RB_HDR_WPTR_OFF,
               "afk_rb_hdr.wptr offset 0x80 (afk.c:17)");

/*
 * Queue entry header (struct afk_qe, afk.c:42-48). Not PACKED in the source
 * either -- four uniform u32 fields already lay out at 0/4/8/12 on any
 * conforming implementation.
 */
struct ntasi_afk_qe {
    uint32_t magic;
    uint32_t size;
    uint32_t channel;
    uint32_t type;
};
#define NTASI_AFK_QE_SIZE 16u

_Static_assert(sizeof(struct ntasi_afk_qe) == NTASI_AFK_QE_SIZE, "afk_qe size 16 (afk.c:42-48)");
_Static_assert(offsetof(struct ntasi_afk_qe, magic) == 0, "afk_qe.magic offset");
_Static_assert(offsetof(struct ntasi_afk_qe, size) == 4, "afk_qe.size offset");
_Static_assert(offsetof(struct ntasi_afk_qe, channel) == 8, "afk_qe.channel offset");
_Static_assert(offsetof(struct ntasi_afk_qe, type) == 12, "afk_qe.type offset");

/*
 * PACKED wire structs below need byte-exact (non-aligned) layout the way
 * m1n1's `PACKED` (types.h:32, __attribute__((packed))) forces: epic_hdr's
 * u16 seq sits at odd offset 1, epic_cmd's u64 rxbuf sits at offset 4, etc.
 * Their _Static_assert checks below are the compile-time proof this seam's
 * layout matches afk.c's; the runtime pack/parse helpers still marshal
 * explicit little-endian bytes (below) rather than relying on memcpy of
 * these structs, so the codec stays endianness-portable.
 *
 * PACKING PORTABILITY -- read before moving any struct across this line.
 *
 * Every struct from here down to the matching NTASI_AFK_PACK_POP marker is
 * an AFK/EPIC wire-ABI layout and must be byte-exact. GCC/Clang express that
 * with `__attribute__((packed))`; MSVC's cl.exe cannot parse that syntax at
 * all (the identical incompatibility once blocked the entire `gpu/agxkmd`
 * Windows kernel driver build -- see src/agx-initdata-core/agx_initdata.h for
 * that precedent and the fix this mirrors), which matters here because any
 * Windows driver built over an AFK/EPIC endpoint (DCP display, and others)
 * would include this header.
 *
 * So: the attribute becomes NTASI_AFK_PACKED (empty under MSVC), and MSVC
 * instead gets a `#pragma pack(push, 1)` region covering the same structs.
 *
 * WHY A REGION AND NOT THE WHOLE FILE: this header also contains structs
 * that are deliberately NOT packed -- `ntasi_afk_rb_hdr` and `ntasi_afk_qe`
 * (both above this line; both source structs are u32-uniform and unpacked in
 * m1n1 too, per their own comments) and the `ntasi_afk_txslot_t` typedef
 * (further down; pure host-side planning output, not a wire struct). A
 * file-wide pragma would silently repack all three and change their layout
 * with no diagnostic. Checked with `grep -n "^struct \|^} NTASI_AFK_PACKED\|
 * ^};\|typedef struct" apple_afk.h`: the four PACKED structs
 * (ntasi_epic_hdr, ntasi_epic_sub_hdr, ntasi_epic_cmd, ntasi_epic_cmd_msg)
 * are textually contiguous with no unpacked struct interleaved between them,
 * so one scoped region (opened here, closed at NTASI_AFK_PACK_POP right
 * after ntasi_epic_cmd_msg) covers exactly those four and nothing else.
 *
 * This is verified, not asserted: every struct in the region carries a
 * `_Static_assert(sizeof(...) == N)` plus per-field `offsetof` checks below,
 * so if MSVC's packing ever disagreed with the GCC/Clang layout the build
 * would fail rather than emit a driver with silently wrong AFK/EPIC structs.
 */
#if defined(_MSC_VER)
#  define NTASI_AFK_PACKED
#  pragma pack(push, 1)
#else
#  define NTASI_AFK_PACKED __attribute__((packed))
#endif

/* struct epic_hdr, afk.c:50-56. Values in commands: version=2, seq
 * per-endpoint monotonic, unk=0, timestamp=0 (afk.c:510-511). */
struct ntasi_epic_hdr {
    uint8_t version;
    uint16_t seq;
    uint8_t _pad;
    uint32_t unk;
    uint64_t timestamp;
} NTASI_AFK_PACKED;
#define NTASI_EPIC_HDR_SIZE 16u

_Static_assert(sizeof(struct ntasi_epic_hdr) == NTASI_EPIC_HDR_SIZE, "epic_hdr size 16 (afk.c:50-56)");
_Static_assert(offsetof(struct ntasi_epic_hdr, version) == 0, "epic_hdr.version offset");
_Static_assert(offsetof(struct ntasi_epic_hdr, seq) == 1, "epic_hdr.seq offset");
_Static_assert(offsetof(struct ntasi_epic_hdr, unk) == 4, "epic_hdr.unk offset");
_Static_assert(offsetof(struct ntasi_epic_hdr, timestamp) == 8, "epic_hdr.timestamp offset");

/* struct epic_sub_hdr, afk.c:58-68. Values in commands: length=sizeof(cmd),
 * version=4, category=CAT_COMMAND, seq=0, flags=0, inline_len=0
 * (afk.c:512-516); std-service replies additionally set seq/flags=0x08/
 * inline_len (afk.c:474-480). */
struct ntasi_epic_sub_hdr {
    uint32_t length;
    uint8_t version;
    uint8_t category;
    uint16_t type;
    uint64_t timestamp;
    uint16_t seq;
    uint8_t unk;
    uint8_t flags;
    uint32_t inline_len;
} NTASI_AFK_PACKED;
#define NTASI_EPIC_SUB_HDR_SIZE 24u

_Static_assert(sizeof(struct ntasi_epic_sub_hdr) == NTASI_EPIC_SUB_HDR_SIZE,
               "epic_sub_hdr size 24 (afk.c:58-68)");
_Static_assert(offsetof(struct ntasi_epic_sub_hdr, length) == 0, "epic_sub_hdr.length offset");
_Static_assert(offsetof(struct ntasi_epic_sub_hdr, version) == 4, "epic_sub_hdr.version offset");
_Static_assert(offsetof(struct ntasi_epic_sub_hdr, category) == 5, "epic_sub_hdr.category offset");
_Static_assert(offsetof(struct ntasi_epic_sub_hdr, type) == 6, "epic_sub_hdr.type offset");
_Static_assert(offsetof(struct ntasi_epic_sub_hdr, timestamp) == 8, "epic_sub_hdr.timestamp offset");
_Static_assert(offsetof(struct ntasi_epic_sub_hdr, seq) == 16, "epic_sub_hdr.seq offset");
_Static_assert(offsetof(struct ntasi_epic_sub_hdr, unk) == 18, "epic_sub_hdr.unk offset");
_Static_assert(offsetof(struct ntasi_epic_sub_hdr, flags) == 19, "epic_sub_hdr.flags offset");
_Static_assert(offsetof(struct ntasi_epic_sub_hdr, inline_len) == 20, "epic_sub_hdr.inline_len offset");

/* struct epic_cmd, afk.c:75-83: the OOL argument descriptor. Not inline
 * arguments -- rxbuf/txbuf are DVAs of pre-mapped per-endpoint DMA buffers
 * (afk.c:517-520), reused for every command. */
struct ntasi_epic_cmd {
    uint32_t retcode;
    uint64_t rxbuf;
    uint64_t txbuf;
    uint32_t rxlen;
    uint32_t txlen;
    uint8_t rxcookie;
    uint8_t txcookie;
} NTASI_AFK_PACKED;
#define NTASI_EPIC_CMD_SIZE 30u

_Static_assert(sizeof(struct ntasi_epic_cmd) == NTASI_EPIC_CMD_SIZE, "epic_cmd size 30 (afk.c:75-83)");
_Static_assert(offsetof(struct ntasi_epic_cmd, retcode) == 0, "epic_cmd.retcode offset");
_Static_assert(offsetof(struct ntasi_epic_cmd, rxbuf) == 4, "epic_cmd.rxbuf offset");
_Static_assert(offsetof(struct ntasi_epic_cmd, txbuf) == 12, "epic_cmd.txbuf offset");
_Static_assert(offsetof(struct ntasi_epic_cmd, rxlen) == 20, "epic_cmd.rxlen offset");
_Static_assert(offsetof(struct ntasi_epic_cmd, txlen) == 24, "epic_cmd.txlen offset");
_Static_assert(offsetof(struct ntasi_epic_cmd, rxcookie) == 28, "epic_cmd.rxcookie offset");
_Static_assert(offsetof(struct ntasi_epic_cmd, txcookie) == 29, "epic_cmd.txcookie offset");

/* The full 70-byte QE payload for an EPIC command: epic_hdr + epic_sub_hdr +
 * epic_cmd (afk.c:499-503, "struct { epic_hdr hdr; epic_sub_hdr sub;
 * epic_cmd cmd; } PACKED msg"). */
struct ntasi_epic_cmd_msg {
    struct ntasi_epic_hdr hdr;
    struct ntasi_epic_sub_hdr sub;
    struct ntasi_epic_cmd cmd;
} NTASI_AFK_PACKED;
#define NTASI_EPIC_CMD_MSG_SIZE 70u

_Static_assert(sizeof(struct ntasi_epic_cmd_msg) == NTASI_EPIC_CMD_MSG_SIZE,
               "epic command QE payload is 16+24+30=70 bytes (afk.c:499-503)");
_Static_assert(offsetof(struct ntasi_epic_cmd_msg, hdr) == 0, "epic_cmd_msg.hdr offset");
_Static_assert(offsetof(struct ntasi_epic_cmd_msg, sub) == 16, "epic_cmd_msg.sub offset");
_Static_assert(offsetof(struct ntasi_epic_cmd_msg, cmd) == 40, "epic_cmd_msg.cmd offset");

/* NTASI_AFK_PACK_POP -- end of the byte-exact AFK/EPIC wire-ABI region opened
 * above. Structs below here (e.g. the ntasi_afk_txslot_t typedef further
 * down) are NOT packed and must stay outside the pragma region. */
#if defined(_MSC_VER)
#  pragma pack(pop)
#endif

/* Status codes for the validating parse/pack helpers below. */
enum ntasi_afk_status {
    NTASI_AFK_OK = 0,
    NTASI_AFK_ERR_ARGUMENT = -1, /* NULL pointer or invalid geometry input */
    NTASI_AFK_ERR_TYPE = -2,     /* doorbell RBEP_TYPE or EPIC category/version mismatch */
    NTASI_AFK_ERR_MAGIC = -3,    /* afk_qe.magic != QE_MAGIC */
    NTASI_AFK_ERR_RANGE = -4,    /* offset/length outside the supplied buffer */
    NTASI_AFK_ERR_FULL = -5,     /* TX ring has no room (afk_epic_tx "buffer_full", afk.c:352-354) */
};

/* ---- Doorbell messages (64-bit RTKit payload for endpoints 0x20..0x2f) ---- */

/* RBEP_TYPE field, bits[63:48] (afk.c:135, 194). Truncated to a byte: every
 * defined RBEP_MSG value fits one byte (afk.c:117-130). */
uint8_t ntasi_afk_rbep_type(uint64_t msg);

/* AP->DCP: RBEP_INIT, no payload (afk.c:642). */
uint64_t ntasi_afk_msg_init(void);

/* AP->DCP: RBEP_START, sent once both rings are ready (afk.c:234-236). */
uint64_t ntasi_afk_msg_start(void);

/* AP->DCP: RBEP_SHUTDOWN, no payload (afk.c:666). */
uint64_t ntasi_afk_msg_shutdown(void);

/* AP->DCP: RBEP_GETBUF_ACK, DVA in bits[47:0] (afk.c:207-208). */
uint64_t ntasi_afk_msg_getbuf_ack(uint64_t dva);

/* AP->DCP: RBEP_SEND, new TX wptr in bits[31:0] (afk.c:340-343). */
uint64_t ntasi_afk_msg_send(uint32_t wptr);

/*
 * DCP->AP: RBEP_GETBUF. Rejects (NTASI_AFK_ERR_TYPE) any message whose
 * RBEP_TYPE isn't RBEP_GETBUF. size_bytes = GETBUF_SIZE << BLOCK_SHIFT
 * (afk.c:201-202).
 */
int ntasi_afk_getbuf_parse(uint64_t msg, uint32_t *size_bytes, uint16_t *tag);

/*
 * DCP->AP: RBEP_INIT_TX or RBEP_INIT_RX (same field layout, afk.c:127,
 * 215-219). Rejects any other RBEP_TYPE. base_bytes/size_bytes are both
 * INITRB_OFFSET/INITRB_SIZE << BLOCK_SHIFT. Use ntasi_afk_rbep_type() first
 * to tell TX from RX.
 */
int ntasi_afk_initrb_parse(uint64_t msg, uint32_t *base_bytes, uint32_t *size_bytes, uint16_t *tag);

/* Ring-buffer size sanity check performed on every INIT_TX/INIT_RX
 * (afk_rb_init, afk.c:153): hdr_bufsz + sizeof(afk_rb_hdr) must equal the
 * INITRB_SIZE the doorbell announced. */
bool ntasi_afk_rb_size_valid(uint32_t hdr_bufsz, uint32_t initrb_size_bytes);

/* ---- Queue entry (afk_qe) pack/parse ---- */

/* Pack a 16-byte afk_qe header (LE fields, magic/size/channel/type order per
 * struct afk_qe, afk.c:42-48). Always succeeds; returns NTASI_AFK_QE_SIZE. */
size_t ntasi_afk_qe_pack(uint32_t channel, uint32_t type, uint32_t size,
                          uint8_t out[NTASI_AFK_QE_SIZE]);

/* Parse and validate a 16-byte afk_qe header. Rejects a bad magic
 * (NTASI_AFK_ERR_MAGIC), mirroring afk_epic_rx's check (afk.c:277-280). */
int ntasi_afk_qe_parse(const uint8_t in[NTASI_AFK_QE_SIZE], uint32_t *size, uint32_t *channel,
                        uint32_t *type);

/* ---- Ring index / wrap math (pure; shared-memory I/O stays in the transport) ---- */

/* Where afk_epic_tx (afk.c:297-355) would place the next entry, and the
 * ring's wptr afterward. */
typedef struct {
    uint32_t hdr_off;  /* offset the 16-byte afk_qe header is written at */
    uint32_t data_off;  /* offset the payload bytes are written at (hdr_off + 16) */
    uint32_t new_wptr; /* wptr value to publish and to embed in RBEP_SEND */
    bool wrapped;       /* true if the entry did not fit above wptr and the
                          * header was rewritten at offset 0 (afk.c:323-327) */
} ntasi_afk_txslot_t;

/*
 * Mirrors afk_epic_tx's placement/fullness logic exactly (afk.c:297-333):
 * advance = ALIGN_UP(16 + payload_len, 64); reject (NTASI_AFK_ERR_FULL) if
 * the entry would collide with rptr; if the entry would overflow past bufsz
 * from the current wptr, rewrite the header at offset 0 and restart there
 * (entries never straddle the ring end). Returns NTASI_AFK_OK and fills
 * *out, or an error without writing *out.
 */
int ntasi_afk_tx_plan(uint32_t rptr, uint32_t wptr, uint32_t bufsz, uint32_t payload_len,
                       ntasi_afk_txslot_t *out);

/*
 * Mirrors afk_epic_rx_ack's rptr advance (afk.c:357-374): rptr = ALIGN_UP(
 * rptr + entry_size, 64), wrapping to 0 when it reaches bufsz. `entry_size`
 * is 16 (the afk_qe header) plus the entry's payload size, precomputed by
 * the caller (i.e. pass 16 + hdr->size).
 */
uint32_t ntasi_afk_rx_advance(uint32_t rptr, uint32_t entry_size, uint32_t bufsz);

/* ---- EPIC command (afk_epic_command's 70-byte QE payload) ---- */

/*
 * Build the 70-byte { epic_hdr; epic_sub_hdr; epic_cmd } command payload
 * exactly as afk_epic_command does (afk.c:499-521): hdr.version=2,
 * sub.version=4, sub.category=CAT_COMMAND, sub.length=sizeof(epic_cmd)=30,
 * sub.seq=0, cmd.retcode=cmd.rxcookie=cmd.txcookie=0. Always succeeds;
 * returns NTASI_EPIC_CMD_MSG_SIZE.
 */
size_t ntasi_epic_cmd_pack(uint16_t seq, uint16_t sub_type, uint64_t tx_dva, uint32_t tx_len,
                            uint64_t rx_dva, uint32_t rx_len,
                            uint8_t out[NTASI_EPIC_CMD_MSG_SIZE]);

/*
 * Parse a 70-byte EPIC command payload, validating hdr.version==2,
 * sub.version==4 and sub.category==CAT_COMMAND (rejecting anything else with
 * NTASI_AFK_ERR_TYPE) -- the fields afk_epic_command itself always sets
 * (afk.c:510-514) and a real reply-matcher would need to check.
 */
int ntasi_epic_cmd_parse(const uint8_t in[NTASI_EPIC_CMD_MSG_SIZE], uint16_t *seq,
                          uint16_t *sub_type, uint64_t *tx_dva, uint32_t *tx_len, uint64_t *rx_dva,
                          uint32_t *rx_len);

/* Validate a CAT_REPLY command descriptor and extract its result buffer. */
int ntasi_epic_cmd_reply_parse(
    const uint8_t *in, size_t in_size, uint16_t expected_sub_type,
    int32_t *retcode, uint64_t *rx_dva, uint32_t *rx_len);

#endif
