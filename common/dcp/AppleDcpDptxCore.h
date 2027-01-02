/* SPDX-License-Identifier: MIT */
#ifndef ASI_APPLE_DCP_DPTX_H
#define ASI_APPLE_DCP_DPTX_H

/*
 * Apple DCP "dptx-port" remote-port endpoint, host-testable codec.
 *
 * dptx-port is AFK/EPIC application endpoint 0x2a
 * (`#define DCP_DPTX_PORT_ENDPOINT 0x2a`, m1n1/src/dcp/dptx_port_ep.c:16;
 * cross-checked in the Python proxyclient tooling's endpoint table,
 * `0x2a: DCPDPTXPortEndpoint`, m1n1/proxyclient/m1n1/fw/dcp/iboot.py:208).
 * It is the endpoint that drives external DisplayPort/HDMI over Type-C
 * (`common/dcp/README.md` SS1: "0x2a `AppleDCPDPTXRemotePort` -- DP
 * link-training remote calls where **DCP calls back into the AP** to drive
 * the dptx PHY", `dptx_port_ep.c:16`). Driver #14 (Display/DCP, Track A) in
 * `the driver roadmap`; builds on the AFK/EPIC ring/QE transport
 * modeled in `src/apple-afk-core` but, like `src/apple-dcp-iboot-core` and
 * `src/apple-dcp-dcpep-core`, does **not** depend on that module's headers --
 * a standalone codec, matching this tree's established pattern for each DCP
 * endpoint seam.
 *
 * Source: `m1n1/src/dcp/dptx_port_ep.c` / `dptx_port_ep.h`. These files
 * carry the header `// SPDX-License-Identifier: GPL-2.0-only OR MIT`
 * (`dptx_port_ep.c:1`, `dptx_port_ep.h:1`) -- dual-licensed, used here under
 * the MIT arm only, per `common/dcp/README.md` SS6 point 7 ("use
 * under MIT, but keep the dual notice when porting constants verbatim").
 * Every enum value, struct layout, and (group, command) pair below was read
 * directly from that C source (not merely from the doc's summary table) and
 * the doc's own worked test vectors (SS5.4 "dptx") were checked byte-for-byte
 * against it; all citations are `dptx_port_ep.c:NN` / `dptx_port_ep.h:NN`
 * unless another file is named. The generic "std-service AP-call" envelope
 * (the 68-byte call header and the NOTIFY_ACK reply-building scheme) is
 * shared machinery every AFK/EPIC std-service endpoint uses, not something
 * `dptx_port_ep.c` itself defines -- it lives in `m1n1/src/afk.c`
 * (MIT, no dual-license caveat) and is modeled here because
 * `src/apple-afk-core`'s own README explicitly defers it ("std-service
 * AP-calls ... are out of scope for this seam; the contract spec proposes
 * them as the next seams once this one is in place") and dptx is the
 * endpoint the contract spec's SS2.5 uses to describe it end to end.
 *
 * ---- Two directions on one endpoint ----
 *
 * Unlike `dcp_iboot` (endpoint 0x23, all AP->DCP `afk_epic_command` calls)
 * and classic `dcpep` (endpoint 0x37, calls in both directions but always
 * AP-initiated per exchange), dptx-port's interesting traffic is **DCP
 * calling back into the AP**: DCP link-trains the display and, mid-training,
 * asks the AP-side PHY driver to do things (activate the PHY, read/set the
 * link rate, read/set the lane count, ...) via a fixed dispatch-index
 * table (SS3 below). Separately, the AP also *initiates* a handful of its
 * own calls into DCP over the same endpoint/service (connect, validate,
 * request/release display, set HPD -- SS4 below) using a different, older
 * "epic_service_call" (group, command) scheme. Both directions ride the same
 * AFK/EPIC std-service channel (`SUBTYPE_STD_SERVICE = 0xc0`,
 * `m1n1/src/afk.h:11`) but are wire-incompatible with each other --
 * modeled as two separate families of functions below, matching the source's
 * own separation (`dptxport_call()` / `dptxport_apcall_*` structs vs.
 * `afk_service_call()` / `struct epic_service_call`).
 *
 * ---- What this module does NOT model ----
 *
 * - **`dptx_phy.c`** (link-rate-to-PHY-clock tables, drive-setting register
 *   writes, actual lane muxing) is live hardware/PHY driver code, not wire
 *   framing; out of scope entirely.
 * - **Per-call side effects** (`mdelay(100)` in `dptxport_call_did_change_
 *   link_config`, `dptx_phy_activate()` in the ACTIVATE case) are noted in
 *   comments but not executed or modeled -- this is a pure codec.
 *   `dptxport_call_did_change_link_config` also has commented-out
 *   `mux_control_select` code (`dptx_port_ep.c:322-323`) -- left exactly as
 *   dead/commented in the source, not resurrected here.
 * - **T6050 firmware specifics.** m1n1's `dptx_port_ep.c` is the only
 *   concrete reference available; whether a macOS-26-era T6050 DCP firmware
 *   still uses this exact dispatch-index table, these exact (group, command)
 *   pairs, or these exact struct layouts is UNKNOWN pending a live capture
 *   (`common/dcp/README.md` SS6 point 2: dptx-port support is pinned
 *   to **exactly V13_5** system firmware in the one gate m1n1 checks,
 *   `dcp.c:151-155` -- T6050 is newer than that). This module ports what is
 *   VERIFIED in the source unconditionally; nothing here is version-gated
 *   because m1n1 itself has no version gate on any of it (contrast
 *   `src/apple-dcp-iboot-core`'s `SWAP_SET_LAYER` v12.3/v13.3 split, which
 *   *is* gated in the source it was ported from).
 * - **A conflicting, older encoding found in the Python tooling.** This
 *   module's design brief asked specifically to check
 *   `m1n1/proxyclient/m1n1/fw/dcp/` for dptx endpoint detail beyond the
 *   GPL C code. It has some: `dcpav.py` defines `DCPDPTXRemotePortService`
 *   (`NAME = "dcpdptx-port-epic"`, `dcpav.py:53-54` -- the exact same service
 *   name string `dptxport_init` matches against, `dptx_port_ep.c:481`) with
 *   methods `displayRequest` = `call(8, 8, ...)`, `displayRelease` =
 *   `call(8, 9, ...)`, and `connectTo` = `call(8, 13, ...)` with a *different*
 *   target-word bit layout (`connected` at bit 8, not bit 15; `unit` at bits
 *   3:0 like CORE but no DIE field at all -- `dcpav.py:63-69`). These
 *   (group, command) pairs and bit positions do **not** match the C source's
 *   `request_display`=(0,6), `release_display`=(0,7), `connect`=(0,11), or
 *   `DCPDPTX_REMOTE_PORT_CONNECTED = BIT(15)` (`dptx_port_ep.h:43-46`,
 *   verified against this module's own worked test vectors below). This is a
 *   genuine, unresolved discrepancy between two files in the same tree
 *   (evidently different protocol-version snapshots of the same named
 *   service), not a typo either source made. Per the "fail-closed, don't
 *   invent" brief, this module models **only** the C source's values -- the
 *   ones `common/dcp/README.md`'s own SS2.5/SS5.4 citations pin and
 *   this module's tests verify byte-for-byte -- and does not attempt to
 *   reconcile, merge, or guess which encoding a live T6050 firmware actually
 *   speaks. See README.md "UNKNOWN" for the full writeup.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- GENMASK helper (mirrors apple-afk-core's/m1n1's types.h GENMASK; kept
 * local -- this module has no dependency on src/apple-afk-core). ---- */
#define ASI_DCPDPTX_GENMASK(h, l) \
    ((((uint64_t)~0ull) - (((uint64_t)1 << (l)) - 1)) & (((uint64_t)~0ull) >> (63 - (h))))

/*
 * PACKING PORTABILITY -- read before moving any struct in this file.
 *
 * Several structs below (SS2b's apcall_* reply structs, SS3's apcall_hdr/
 * svc_call_hdr, SS4's connection_cmd/hotplug_cmd) are dptx-port wire-ABI
 * layouts and must be byte-exact. GCC/Clang express that with
 * `__attribute__((packed))`; MSVC's cl.exe cannot parse that syntax at all
 * (the identical incompatibility once blocked the entire `gpu/agxkmd`
 * Windows kernel driver build -- see src/agx-initdata-core/agx_initdata.h for
 * that precedent and the fix this mirrors), which matters here because a
 * Windows DCP display driver built with cl.exe would include this header.
 *
 * So: the attribute becomes ASI_DCPDPTX_PACKED (empty under MSVC), and
 * MSVC instead gets `#pragma pack(push, 1)` regions covering the packed
 * structs -- NOT one whole-file region, because this file's packed and
 * unpacked structs are INTERLEAVED, not contiguous. Checked with
 * `grep -n "^struct \|ASI_DCPDPTX_PACKED\|^};" apple_dcp_dptx.h`:
 *   - asi_dcpdptx_apcall_entry (SS2, dispatch-table lookup entry: a
 *     `const char *name` pointer + enum, not wire bytes) sits BEFORE the
 *     first packed struct.
 *   - asi_dcpdptx_apcall_link_rate through asi_dcpdptx_svc_call_hdr (SS2b
 *     + SS3) are textually contiguous and ALL packed -- region 1 below.
 *   - asi_dcpdptx_svc_call_method (SS4, another name/pointer lookup-table
 *     entry) sits BETWEEN svc_call_hdr and connection_cmd, breaking
 *     contiguity -- deliberately left OUTSIDE both regions.
 *   - asi_dcpdptx_connection_cmd and asi_dcpdptx_hotplug_cmd (SS4) are
 *     textually contiguous and both packed -- region 2 below.
 * A single file-wide (or "first packed struct to last packed struct") region
 * would have silently repacked apcall_entry and svc_call_method too, with no
 * diagnostic. Using two separately-scoped regions instead, each opened
 * immediately before and closed immediately after its own contiguous run of
 * packed structs (marked ASI_DCPDPTX_PACK_POP), avoids that.
 *
 * This is verified, not asserted: every packed struct carries a
 * `_Static_assert(sizeof(...) == N)` plus per-field `offsetof` checks, so if
 * MSVC's packing ever disagreed with the GCC/Clang layout the build would
 * fail rather than emit a driver with silently wrong dptx-port structs.
 */
#if defined(_MSC_VER)
#  define ASI_DCPDPTX_PACKED
#else
#  define ASI_DCPDPTX_PACKED __attribute__((packed))
#endif

/* ---- Endpoint identity ---- */

#define ASI_DCPDPTX_ENDPOINT 0x2au /* dptx_port_ep.c:16, iboot.py:208 */

/* Per-endpoint tx/rx DMA buffer size for afk_epic_start_interface, same for
 * every DCP endpoint (dptx_port_ep.c:18-19; also dcp_iboot.c:14-15,
 * system_ep.c:20-21). */
#define ASI_DCPDPTX_TXBUF_LEN 0x4000u
#define ASI_DCPDPTX_RXBUF_LEN 0x4000u

/* Service discovery match strings for the one service dptx-port registers
 * (dptxport_init rejects anything else, dptx_port_ep.c:481-484). Also the
 * exact NAME the (version-conflicting, see header comment above) Python
 * DCPDPTXRemotePortService uses (dcpav.py:53-54) -- this string, unlike the
 * (group, command) pairs on it, is consistent between both sources. */
#define ASI_DCPDPTX_SERVICE_NAME "dcpdptx-port-epic"   /* dptx_port_ep.c:481, dcpav.py:54 */
#define ASI_DCPDPTX_SERVICE_ECLASS "AppleDCPDPTXRemotePort" /* dptx_port_ep.c:483 */

/* At most two DP ports per dptx-port interface: dptxport_init only accepts
 * unit 0 or 1 (dptx_port_ep.c:486-501); dcp_dptx_connect rejects port > 1
 * (dptx_port_ep.c:515). */
#define ASI_DCPDPTX_MAX_PORTS 2u

/* ---- Status codes ---- */

enum asi_dcpdptx_status {
    ASI_DCPDPTX_OK = 0,
    ASI_DCPDPTX_ERR_ARGUMENT = -1,  /* NULL pointer or invalid input */
    ASI_DCPDPTX_ERR_RANGE = -2,     /* buffer too small for the encoded value */
    ASI_DCPDPTX_ERR_TYPE = -3,      /* magic/category/type mismatch */
    ASI_DCPDPTX_ERR_NOT_FOUND = -4, /* dispatch idx / (group,command) not in a pinned table */
};

/* =====================================================================
 * SS1. AP<-DCP connect target word (used by both the "connect" and
 * "validate" AP->DCP service calls, SS4) and the DP link-rate enum.
 * ===================================================================== */

/* Connect target word bit layout (dptx_port_ep.h:43-46). Built with
 * FIELD_PREP-equivalent packing in dptxport_validate_connection/
 * dptxport_connect (dptx_port_ep.c:147-149, 169-171). */
#define ASI_DCPDPTX_TARGET_CORE_MASK ASI_DCPDPTX_GENMASK(3, 0)
#define ASI_DCPDPTX_TARGET_DFP_MASK ASI_DCPDPTX_GENMASK(7, 4)
#define ASI_DCPDPTX_TARGET_DIE_MASK ASI_DCPDPTX_GENMASK(11, 8)
#define ASI_DCPDPTX_TARGET_CONNECTED_BIT 15u

/* Pack a connect target word. Worked vector
 * (common/dcp/README.md SS5.4): core=0, dfp=5, die=1, connected=true
 * -> 0x8150. All source call sites always pass connected=true
 * (dptx_port_ep.c:149, 171); `connected` is kept as a real parameter here
 * because the bit itself is unconditionally VERIFIED (dptx_port_ep.h:46),
 * only its "false" use is unexercised in the current m1n1 tree. */
uint32_t asi_dcpdptx_target(uint8_t core, uint8_t dfp, uint8_t die, bool connected);

/* Inverse of asi_dcpdptx_target. Always succeeds (every bit pattern is a
 * valid decode); provided for round-trip tests and reply validation. */
void asi_dcpdptx_target_parse(uint32_t target, uint8_t *core, uint8_t *dfp, uint8_t *die,
                                 bool *connected);

/* DP link rate enum (dptx_port_ep.h:48-53 + USB4/DP 2.0 UHBR10/UHBR20). */
enum asi_dcpdptx_link_rate {
    ASI_DCPDPTX_LINK_RATE_RBR = 0x06,
    ASI_DCPDPTX_LINK_RATE_HBR = 0x0a,
    ASI_DCPDPTX_LINK_RATE_HBR2 = 0x14,
    ASI_DCPDPTX_LINK_RATE_HBR3 = 0x1e,
    ASI_DCPDPTX_LINK_RATE_UHBR10 = 0x81,
    ASI_DCPDPTX_LINK_RATE_UHBR20 = 0x82,
};

/* =====================================================================
 * SS2. DCP->AP dispatch table (enum dptx_apcall, dptx_port_ep.h:15-41).
 * This is the index space `epic_std_service_ap_call.type` (SS3) selects on
 * -- "the dispatch table for endpoint 0x2a" common/dcp/README.md
 * SS2.5 pins. Exhaustive: all 25 defined indices, not just the subset the
 * doc's summary table names.
 * ===================================================================== */

enum asi_dcpdptx_apcall {
    ASI_DCPDPTX_APCALL_ACTIVATE = 0,
    ASI_DCPDPTX_APCALL_DEACTIVATE = 1,
    ASI_DCPDPTX_APCALL_GET_MAX_DRIVE_SETTINGS = 2,
    ASI_DCPDPTX_APCALL_SET_DRIVE_SETTINGS = 3,
    ASI_DCPDPTX_APCALL_GET_DRIVE_SETTINGS = 4,
    ASI_DCPDPTX_APCALL_WILL_CHANGE_LINK_CONFIG = 5, /* source spells this LINKG (typo kept below) */
    ASI_DCPDPTX_APCALL_DID_CHANGE_LINK_CONFIG = 6,
    ASI_DCPDPTX_APCALL_GET_MAX_LINK_RATE = 7,
    ASI_DCPDPTX_APCALL_GET_LINK_RATE = 8,
    ASI_DCPDPTX_APCALL_SET_LINK_RATE = 9,
    ASI_DCPDPTX_APCALL_GET_MAX_LANE_COUNT = 10,
    ASI_DCPDPTX_APCALL_GET_ACTIVE_LANE_COUNT = 11,
    ASI_DCPDPTX_APCALL_SET_ACTIVE_LANE_COUNT = 12,
    ASI_DCPDPTX_APCALL_GET_SUPPORTS_DOWN_SPREAD = 13,
    ASI_DCPDPTX_APCALL_GET_DOWN_SPREAD = 14,
    ASI_DCPDPTX_APCALL_SET_DOWN_SPREAD = 15,
    ASI_DCPDPTX_APCALL_GET_SUPPORTS_LANE_MAPPING = 16,
    ASI_DCPDPTX_APCALL_SET_LANE_MAP = 17,
    ASI_DCPDPTX_APCALL_GET_SUPPORTS_HPD = 18,
    ASI_DCPDPTX_APCALL_FORCE_HOTPLUG_DETECT = 19,
    ASI_DCPDPTX_APCALL_INACTIVE_SINK_DETECTED = 20,
    ASI_DCPDPTX_APCALL_SET_TILED_DISPLAY_HINTS = 21,
    ASI_DCPDPTX_APCALL_DEVICE_NOT_RESPONDING = 22,
    ASI_DCPDPTX_APCALL_DEVICE_BUSY_TIMEOUT = 23,
    ASI_DCPDPTX_APCALL_DEVICE_NOT_STARTED = 24,
};
#define ASI_DCPDPTX_APCALL_COUNT 25u

/* How `dptxport_call`'s switch (dptx_port_ep.c:426-474) actually handles a
 * given index -- read directly off the switch, not inferred:
 *  - ACTIVATE (idx 0): its own case. Triggers a live PHY activate
 *    (`dptx_phy_activate`, not modeled) *and* falls into the same
 *    echo-and-zero-retcode reply as ECHO_ACK below (dptx_port_ep.c:455-460).
 *  - TYPED: has a dedicated reply-building function and a real (non-echo)
 *    struct layout modeled in SS2b below.
 *  - ECHO_ACK: every other index, including three with explicit `case`
 *    labels that do nothing but avoid the "unhandled call" dprintf
 *    (DEACTIVATE, SET_DRIVE_SETTINGS, GET_DRIVE_SETTINGS,
 *    dptx_port_ep.c:466-468) and every index with *no* case label at all
 *    (falls into `default`, dptx_port_ep.c:461-464) -- both groups execute
 *    the identical body: `memcpy(reply, data, min(reply_size, data_size));
 *    if (reply_size > 4) memset(reply, 0, 4);` (dptx_port_ep.c:453-454,
 *    457-459, 469-471). Reproduced as one behavior, not two, since the code
 *    itself does not distinguish them.
 */
enum asi_dcpdptx_apcall_kind {
    ASI_DCPDPTX_APCALL_KIND_ACTIVATE,
    ASI_DCPDPTX_APCALL_KIND_TYPED,
    ASI_DCPDPTX_APCALL_KIND_ECHO_ACK,
};

struct asi_dcpdptx_apcall_entry {
    uint32_t idx;
    const char *name;
    enum asi_dcpdptx_apcall_kind kind;
};

extern const struct asi_dcpdptx_apcall_entry
    asi_dcpdptx_apcall_table[ASI_DCPDPTX_APCALL_COUNT];

/* Linear lookup by dispatch index. ASI_DCPDPTX_ERR_NOT_FOUND for idx >= 25
 * (an out-of-range index a real DCP firmware could still send -- the C
 * dispatcher's `default` case handles that by falling into ECHO_ACK, but a
 * lookup table indexed by the enum can't represent an idx it doesn't know
 * the name of; callers wanting the C code's exact "unknown index" behavior
 * should treat NOT_FOUND as ECHO_ACK, matching dptx_port_ep.c:461-464). */
int asi_dcpdptx_apcall_lookup(uint32_t idx, const struct asi_dcpdptx_apcall_entry **out);

/* =====================================================================
 * SS2b. TYPED reply (and, for SET_ACTIVE_LANE_COUNT, request) structs for
 * the dispatch indices with a real (non-echo) layout (dptx_port_ep.c:31-68).
 * Every one of these is `{u32 retcode; u8 pad[12]; value...}` shaped
 * (common/dcp/README.md SS2.5), i.e. the value field always starts
 * at offset 16.
 * ===================================================================== */

/* ASI_DCPDPTX_PACK region 1: covers every packed struct from here through
 * asi_dcpdptx_svc_call_hdr below (contiguous, no unpacked struct
 * interleaved -- see the PACKING PORTABILITY comment above). Closed at the
 * matching ASI_DCPDPTX_PACK_POP marker right after svc_call_hdr. */
#if defined(_MSC_VER)
#  pragma pack(push, 1)
#endif

/* struct dptxport_apcall_link_rate, dptx_port_ep.c:31-36. Used for
 * GET_MAX_LINK_RATE / GET_LINK_RATE replies and SET_LINK_RATE's
 * request+reply (dptx_port_ep.c:231-244, 295-307, 328-383). */
struct asi_dcpdptx_apcall_link_rate {
    uint32_t retcode;
    uint8_t _unk0[12];
    uint32_t link_rate;
    uint8_t _unk1[12];
} ASI_DCPDPTX_PACKED;
#define ASI_DCPDPTX_APCALL_LINK_RATE_SIZE 32u

_Static_assert(sizeof(struct asi_dcpdptx_apcall_link_rate) == ASI_DCPDPTX_APCALL_LINK_RATE_SIZE,
               "dptxport_apcall_link_rate size 32 (dptx_port_ep.c:31-36)");
_Static_assert(offsetof(struct asi_dcpdptx_apcall_link_rate, retcode) == 0,
               "apcall_link_rate.retcode offset");
_Static_assert(offsetof(struct asi_dcpdptx_apcall_link_rate, link_rate) == 16,
               "apcall_link_rate.link_rate offset");

size_t asi_dcpdptx_apcall_link_rate_pack(uint32_t retcode, uint32_t link_rate,
                                            uint8_t out[ASI_DCPDPTX_APCALL_LINK_RATE_SIZE]);
int asi_dcpdptx_apcall_link_rate_parse(const uint8_t in[ASI_DCPDPTX_APCALL_LINK_RATE_SIZE],
                                          uint32_t *retcode, uint32_t *link_rate);

/* struct dptxport_apcall_lane_count, dptx_port_ep.c:38-43, and the
 * byte-identical struct dptxport_apcall_set_active_lane_count,
 * dptx_port_ep.c:45-50 -- same {retcode; pad12; u64 lane_count; pad8} layout,
 * one function pair models both. Used for GET_MAX_LANE_COUNT's reply
 * (dptx_port_ep.c:246-259) and SET_ACTIVE_LANE_COUNT's request+reply
 * (dptx_port_ep.c:261-293; valid lane_count is 0..2 or 4, dptx_port_ep.c:278). */
struct asi_dcpdptx_apcall_lane_count {
    uint32_t retcode;
    uint8_t _unk0[12];
    uint64_t lane_count;
    uint8_t _unk1[8];
} ASI_DCPDPTX_PACKED;
#define ASI_DCPDPTX_APCALL_LANE_COUNT_SIZE 32u

_Static_assert(sizeof(struct asi_dcpdptx_apcall_lane_count) == ASI_DCPDPTX_APCALL_LANE_COUNT_SIZE,
               "dptxport_apcall_lane_count size 32 (dptx_port_ep.c:38-43)");
_Static_assert(offsetof(struct asi_dcpdptx_apcall_lane_count, retcode) == 0,
               "apcall_lane_count.retcode offset");
_Static_assert(offsetof(struct asi_dcpdptx_apcall_lane_count, lane_count) == 16,
               "apcall_lane_count.lane_count offset");

size_t asi_dcpdptx_apcall_lane_count_pack(uint32_t retcode, uint64_t lane_count,
                                             uint8_t out[ASI_DCPDPTX_APCALL_LANE_COUNT_SIZE]);
int asi_dcpdptx_apcall_lane_count_parse(const uint8_t in[ASI_DCPDPTX_APCALL_LANE_COUNT_SIZE],
                                           uint32_t *retcode, uint64_t *lane_count);

/* struct dptxport_apcall_get_support, dptx_port_ep.c:52-57. Used for
 * GET_SUPPORTS_HPD (dptx_port_ep.c:385-397) and GET_SUPPORTS_DOWN_SPREAD
 * (dptx_port_ep.c:399-411) replies. */
struct asi_dcpdptx_apcall_support {
    uint32_t retcode;
    uint8_t _unk0[12];
    uint32_t supported;
    uint8_t _unk1[12];
} ASI_DCPDPTX_PACKED;
#define ASI_DCPDPTX_APCALL_SUPPORT_SIZE 32u

_Static_assert(sizeof(struct asi_dcpdptx_apcall_support) == ASI_DCPDPTX_APCALL_SUPPORT_SIZE,
               "dptxport_apcall_get_support size 32 (dptx_port_ep.c:52-57)");
_Static_assert(offsetof(struct asi_dcpdptx_apcall_support, supported) == 16,
               "apcall_support.supported offset");

size_t asi_dcpdptx_apcall_support_pack(uint32_t retcode, uint32_t supported,
                                          uint8_t out[ASI_DCPDPTX_APCALL_SUPPORT_SIZE]);
int asi_dcpdptx_apcall_support_parse(const uint8_t in[ASI_DCPDPTX_APCALL_SUPPORT_SIZE],
                                        uint32_t *retcode, uint32_t *supported);

/* struct dptxport_apcall_max_drive_settings, dptx_port_ep.c:59-64. Used for
 * GET_MAX_DRIVE_SETTINGS's reply (dptx_port_ep.c:215-229). */
struct asi_dcpdptx_apcall_max_drive_settings {
    uint32_t retcode;
    uint8_t _unk0[12];
    uint32_t max_drive_settings[2];
    uint8_t _unk1[8];
} ASI_DCPDPTX_PACKED;
#define ASI_DCPDPTX_APCALL_MAX_DRIVE_SETTINGS_SIZE 32u

_Static_assert(sizeof(struct asi_dcpdptx_apcall_max_drive_settings) ==
                   ASI_DCPDPTX_APCALL_MAX_DRIVE_SETTINGS_SIZE,
               "dptxport_apcall_max_drive_settings size 32 (dptx_port_ep.c:59-64)");
_Static_assert(offsetof(struct asi_dcpdptx_apcall_max_drive_settings, max_drive_settings) == 16,
               "apcall_max_drive_settings.max_drive_settings offset");

size_t asi_dcpdptx_apcall_max_drive_settings_pack(
    uint32_t retcode, uint32_t setting0, uint32_t setting1,
    uint8_t out[ASI_DCPDPTX_APCALL_MAX_DRIVE_SETTINGS_SIZE]);
int asi_dcpdptx_apcall_max_drive_settings_parse(
    const uint8_t in[ASI_DCPDPTX_APCALL_MAX_DRIVE_SETTINGS_SIZE], uint32_t *retcode,
    uint32_t *setting0, uint32_t *setting1);

/* struct dptxport_apcall_set_tiled, dptx_port_ep.c:66-68 -- notably *not*
 * `__attribute__((packed))` in the source (just one u32, so it doesn't
 * matter). SET_TILED_DISPLAY_HINTS's reply always sets retcode=1
 * (dptx_port_ep.c:413-424) -- i.e. m1n1 always answers "not supported"; kept
 * as a named constant, not hidden inside the pack function, since a real
 * driver may legitimately answer 0. */
#define ASI_DCPDPTX_APCALL_TILED_SIZE 4u
#define ASI_DCPDPTX_TILED_RETCODE_UNSUPPORTED 1u /* m1n1's own answer, dptx_port_ep.c:422 */

size_t asi_dcpdptx_apcall_tiled_reply_pack(uint32_t retcode,
                                              uint8_t out[ASI_DCPDPTX_APCALL_TILED_SIZE]);

/* ---- Reference values: what m1n1's C driver itself answers, hardcoded
 * (dptx_port_ep.c:224-226, 240-241, 255-256, 394-395, 408-409). These are
 * **not** a protocol requirement -- they are one particular AP-side driver's
 * choices for its own PHY capabilities. A Windows driver answering these
 * same DCP->AP calls would report its own hardware's real capabilities, not
 * necessarily these numbers. Exposed only as documented example/test
 * values. ---- */
#define ASI_DCPDPTX_M1N1_MAX_LINK_RATE ASI_DCPDPTX_LINK_RATE_HBR3 /* dptx_port_ep.c:241 */
#define ASI_DCPDPTX_M1N1_MAX_LANE_COUNT 4u                          /* dptx_port_ep.c:256 */
#define ASI_DCPDPTX_M1N1_MAX_DRIVE_SETTING_0 3u                     /* dptx_port_ep.c:225 */
#define ASI_DCPDPTX_M1N1_MAX_DRIVE_SETTING_1 3u                     /* dptx_port_ep.c:226 */
#define ASI_DCPDPTX_M1N1_SUPPORTS_HPD 0u                            /* dptx_port_ep.c:395 */
#define ASI_DCPDPTX_M1N1_SUPPORTS_DOWN_SPREAD 0u                    /* dptx_port_ep.c:409 */

/* =====================================================================
 * SS3. The 68-byte std-service AP-call header (DCP->AP direction) and the
 * NOTIFY_ACK reply-building scheme (afk.c:423-489; docs/dcp-display-
 * contract.md SS2.5, "This is the 'callback + ack' scheme in the C code").
 * This envelope is generic AFK/EPIC machinery, not specific to
 * dptx_port_ep.c, but is modeled here because it is otherwise unmodeled
 * anywhere in this tree (see the file header comment) and dptx is the
 * endpoint the contract spec uses to describe it.
 * ===================================================================== */

/* struct epic_std_service_ap_call (afk.c:423-430; offsets DERIVED from the
 * PACKED field order, not independently re-verified against a live capture,
 * matching common/dcp/README.md SS2.3's own "offsets DERIVED"
 * labeling for this struct). `type` at offset 8 is the SS2 dispatch index;
 * `len` at offset 12 is the byte length of the argument data immediately
 * following this 68-byte header (afk_epic_handle_std_service reads
 * `call->len` as `call_size`, afk.c:446). `magic`'s expected value is
 * UNKNOWN -- afk_epic_handle_std_service never validates it (contrast
 * `struct epic_service_call`'s magic in SS4, which *is* checked,
 * afk_service_call, dptx_port_ep.c:124-125); it is simply echoed back
 * unexamined as part of the 68-byte header copy (afk.c:463). */
struct asi_dcpdptx_apcall_hdr {
    uint32_t unk0;
    uint32_t unk1;
    uint32_t type;
    uint32_t len;
    uint32_t magic;
    uint8_t _unk[48];
} ASI_DCPDPTX_PACKED;
#define ASI_DCPDPTX_APCALL_HDR_SIZE 68u

_Static_assert(sizeof(struct asi_dcpdptx_apcall_hdr) == ASI_DCPDPTX_APCALL_HDR_SIZE,
               "epic_std_service_ap_call size 68 (afk.c:423-430)");
_Static_assert(offsetof(struct asi_dcpdptx_apcall_hdr, unk0) == 0, "apcall_hdr.unk0 offset");
_Static_assert(offsetof(struct asi_dcpdptx_apcall_hdr, unk1) == 4, "apcall_hdr.unk1 offset");
_Static_assert(offsetof(struct asi_dcpdptx_apcall_hdr, type) == 8, "apcall_hdr.type offset");
_Static_assert(offsetof(struct asi_dcpdptx_apcall_hdr, len) == 12, "apcall_hdr.len offset");
_Static_assert(offsetof(struct asi_dcpdptx_apcall_hdr, magic) == 16, "apcall_hdr.magic offset");

size_t asi_dcpdptx_apcall_hdr_pack(uint32_t unk0, uint32_t unk1, uint32_t type, uint32_t len,
                                      uint32_t magic, uint8_t out[ASI_DCPDPTX_APCALL_HDR_SIZE]);
int asi_dcpdptx_apcall_hdr_parse(const uint8_t in[ASI_DCPDPTX_APCALL_HDR_SIZE], uint32_t *unk0,
                                    uint32_t *unk1, uint32_t *type, uint32_t *len, uint32_t *magic);

/* EPIC categories/types this envelope uses (afk.c:28-40; also
 * afk.h:11 SUBTYPE_STD_SERVICE, redeclared standalone per this module's
 * no-header-dependency policy). */
#define ASI_DCPDPTX_EPIC_TYPE_NOTIFY 0u
#define ASI_DCPDPTX_EPIC_TYPE_NOTIFY_ACK 8u
#define ASI_DCPDPTX_EPIC_CAT_NOTIFY 0x10u
#define ASI_DCPDPTX_EPIC_CAT_REPLY 0x20u
#define ASI_DCPDPTX_EPIC_SUBTYPE_STD_SERVICE 0xc0u

/*
 * Build the reply *payload*: the incoming 68-byte call header, copied back
 * byte-for-byte unexamined (afk_epic_handle_std_service's
 * `memcpy(reply, call, sizeof(*call))`, afk.c:463 -- echoes unk0/unk1/type/
 * len/magic exactly as received), followed by `reply_body_len` bytes of
 * per-method reply data (what `service->ops->call` wrote at `reply +
 * sizeof(*call)`, afk.c:456-457). `*payload_len` is set to
 * `ASI_DCPDPTX_APCALL_HDR_SIZE + reply_body_len` -- also the value that
 * belongs in `epic_sub_hdr.length` (SS3 notify_ack_pack below). In the real
 * dispatcher `reply_body_len` always equals the *incoming* call's `len`
 * field (the per-method handler is given exactly `call_size` bytes of reply
 * capacity, afk.c:456-457) -- this function does not itself enforce that
 * equality (it just assembles bytes), matching that it is a pure framing
 * helper, not a dispatcher.
 */
int asi_dcpdptx_apcall_reply_payload_pack(const uint8_t call_hdr[ASI_DCPDPTX_APCALL_HDR_SIZE],
                                             const void *reply_body, size_t reply_body_len,
                                             uint8_t *out, size_t out_cap, size_t *payload_len);

/* The NOTIFY_ACK envelope: epic_hdr (16 B, afk.c:50-56) + epic_sub_hdr (24 B,
 * afk.c:58-68) prefixed onto the reply payload from
 * asi_dcpdptx_apcall_reply_payload_pack above (afk.c:465-482). Mirrors
 * apple-afk-core's `ntasi_epic_hdr`/`ntasi_epic_sub_hdr` byte-for-byte
 * (re-derived here since this module does not depend on that header) but
 * fills the CAT_REPLY/SUBTYPE_STD_SERVICE-specific field values
 * `afk_epic_handle_std_service` sets, not the CAT_COMMAND values
 * `afk_epic_command` sets:
 *   hdr.version=2, hdr.seq=`hdr_seq` (the endpoint's own monotonic counter,
 *     `epic->seq++`, afk.c:472 -- caller-supplied, not tracked here);
 *   sub.length=payload_len, sub.version=4, sub.category=CAT_REPLY(0x20),
 *     sub.type=SUBTYPE_STD_SERVICE(0xc0), sub.seq=`sub_seq` (the *incoming*
 *     notify's own sub-seq, echoed -- afk.c:478 `sub->seq = sub_seq`),
 *     sub.flags=0x08, sub.inline_len=payload_len-4 (afk.c:474-480).
 * The QE-level wrap (16-byte afk_qe: magic/size/channel/type=NOTIFY_ACK) is
 * `src/apple-afk-core`'s `ntasi_afk_qe_pack`, not reproduced here.
 * Rejects ASI_DCPDPTX_ERR_ARGUMENT if payload_len < 4 (the source's
 * `payload_size - 4` would underflow; in every real call site payload_len is
 * >= ASI_DCPDPTX_APCALL_HDR_SIZE = 68, so this never fires in practice).
 */
int asi_dcpdptx_notify_ack_pack(uint16_t hdr_seq, uint16_t sub_seq, const void *payload,
                                   size_t payload_len, uint8_t *out, size_t out_cap,
                                   size_t *total_len);
#define ASI_DCPDPTX_NOTIFY_ACK_ENVELOPE_SIZE 40u /* epic_hdr(16) + epic_sub_hdr(24) */

/* =====================================================================
 * SS4. AP->DCP service calls: `struct epic_service_call` (64-byte header,
 * dptx_port_ep.c:70-78) and the five known (group, command) methods
 * (dptx_port_ep.c:143-213). This is the OTHER direction on the same
 * service/channel from SS2/SS3 -- the AP initiating a call into DCP, not
 * DCP calling back into the AP.
 * ===================================================================== */

#define ASI_DCPDPTX_SVC_CALL_MAGIC 0x69706378u /* "xcpi" in memory, dptx_port_ep.c:75 */
#define ASI_DCPDPTX_SVC_CALL_HDR_SIZE 64u

/* struct epic_service_call, dptx_port_ep.c:70-78. */
struct asi_dcpdptx_svc_call_hdr {
    uint8_t _pad0[2];
    uint16_t group;
    uint32_t command;
    uint32_t data_len;
    uint32_t magic;
    uint8_t _pad1[48];
} ASI_DCPDPTX_PACKED;

_Static_assert(sizeof(struct asi_dcpdptx_svc_call_hdr) == ASI_DCPDPTX_SVC_CALL_HDR_SIZE,
               "epic_service_call size 64 (dptx_port_ep.c:70-78)");
_Static_assert(offsetof(struct asi_dcpdptx_svc_call_hdr, group) == 2, "svc_call_hdr.group offset");
_Static_assert(offsetof(struct asi_dcpdptx_svc_call_hdr, command) == 4,
               "svc_call_hdr.command offset");
_Static_assert(offsetof(struct asi_dcpdptx_svc_call_hdr, data_len) == 8,
               "svc_call_hdr.data_len offset");
_Static_assert(offsetof(struct asi_dcpdptx_svc_call_hdr, magic) == 12, "svc_call_hdr.magic offset");

/* ASI_DCPDPTX_PACK_POP -- end of region 1 (opened at
 * asi_dcpdptx_apcall_link_rate above). asi_dcpdptx_svc_call_method
 * (below) is NOT packed and must stay outside any pragma region. */
#if defined(_MSC_VER)
#  pragma pack(pop)
#endif

/*
 * Pack a service-call request: the 64-byte header (group, command,
 * data_len=`data_len + pad`, magic) followed by `data_len` raw bytes copied
 * from `data` (mirrors afk_service_call's `call->data_len = data_len +
 * data_pad; memcpy(bfr + sizeof(*call), data, data_len)`, dptx_port_ep.c:
 * 111-117). `pad` is *not* appended as zero bytes here -- in the source it
 * only widens the `data_len` header field and the caller's `calloc`'d
 * buffer, both of which exist to make room for whichever direction's
 * payload (request or reply) is larger (`bfr_len = max(data_len + data_pad,
 * output_len + output_pad) + sizeof(*call)`, dptx_port_ep.c:102); a pure
 * framing pack of the request itself needs only `data_len` real bytes.
 * `*total_len` is set to `ASI_DCPDPTX_SVC_CALL_HDR_SIZE + data_len`.
 */
int asi_dcpdptx_svc_call_pack(uint16_t group, uint32_t command, const void *data, size_t data_len,
                                 size_t pad, uint8_t *out, size_t out_cap, size_t *total_len);

/*
 * Parse/validate a service-call header, mirroring afk_service_call's own
 * reply check (`call->magic != EPIC_SERVICE_CALL_MAGIC || call->group !=
 * group || call->command != command`, dptx_port_ep.c:124-128): rejects
 * ASI_DCPDPTX_ERR_TYPE if the magic, group, or command don't match the
 * caller-supplied expected values (a real caller always knows which
 * request it sent). `*data_len_field` receives the raw header field (the
 * `data_len + data_pad` the far side reported, not necessarily the number
 * of bytes actually present in `in`).
 */
int asi_dcpdptx_svc_call_parse(const uint8_t *in, size_t in_len, uint16_t expect_group,
                                  uint32_t expect_command, uint32_t *data_len_field);

/* The full request/reply buffer size afk_service_call allocates
 * (`bfr_len`, dptx_port_ep.c:102) -- not the request-only size
 * asi_dcpdptx_svc_call_pack's `*total_len` computes. Pure arithmetic. */
size_t asi_dcpdptx_svc_call_buf_len(size_t data_len, size_t data_pad, size_t output_len,
                                       size_t output_pad);

/* One of the five known (group, command) AP->DCP methods on this service
 * (dptx_port_ep.c:143-213). `req_size`/`resp_size` are the raw C struct
 * sizes at that call site; `req_pad`/`resp_pad` are the padding argument
 * passed to afk_service_call there -- together they reproduce that call
 * site's exact `data_len` header field and `bfr_len` (via
 * asi_dcpdptx_svc_call_buf_len) without this module hardcoding the
 * arithmetic redundantly in two places. */
struct asi_dcpdptx_svc_call_method {
    const char *name;
    uint16_t group;
    uint32_t command;
    uint32_t req_size;
    uint32_t req_pad;
    uint32_t resp_size;
    uint32_t resp_pad;
};

#define ASI_DCPDPTX_SVC_CALL_METHOD_COUNT 5u
extern const struct asi_dcpdptx_svc_call_method
    asi_dcpdptx_svc_call_methods[ASI_DCPDPTX_SVC_CALL_METHOD_COUNT];

/* Linear lookup by name (e.g. "connect", "validate", "request_display",
 * "release_display", "set_hpd" -- the names this header comment and
 * dptx_port_ep.c's function names use, not wire data). */
int asi_dcpdptx_svc_call_method_lookup(const char *name,
                                          const struct asi_dcpdptx_svc_call_method **out);

/* struct dcpdptx_connection_cmd, dptx_port_ep.c:21-24. The request+reply
 * body for "connect" and "validate". `unk` is a genuine oddity, reproduced
 * exactly rather than "fixed": `dptxport_validate_connection` sends
 * unk=ASI_DCPDPTX_CONNECTION_UNK_MARKER (0x100) and expects the same back
 * (dptx_port_ep.c:152, 159); `dptxport_connect` sends unk=0 (its `cmd.unk =
 * 0x100` line is commented out, dptx_port_ep.c:174) but *still* expects
 * 0x100 back (dptx_port_ep.c:181) -- an asymmetric request/reply value.
 * Meaning of the marker itself: UNKNOWN. */
/* ASI_DCPDPTX_PACK region 2: covers asi_dcpdptx_connection_cmd and
 * asi_dcpdptx_hotplug_cmd (contiguous, no unpacked struct interleaved --
 * see the PACKING PORTABILITY comment above). Closed at the matching
 * ASI_DCPDPTX_PACK_POP marker right after hotplug_cmd. */
#if defined(_MSC_VER)
#  pragma pack(push, 1)
#endif

struct asi_dcpdptx_connection_cmd {
    uint32_t unk;
    uint32_t target;
} ASI_DCPDPTX_PACKED;
#define ASI_DCPDPTX_CONNECTION_CMD_SIZE 8u
#define ASI_DCPDPTX_CONNECTION_UNK_MARKER 0x100u /* dptx_port_ep.c:152, 159, 181 */

_Static_assert(sizeof(struct asi_dcpdptx_connection_cmd) == ASI_DCPDPTX_CONNECTION_CMD_SIZE,
               "dcpdptx_connection_cmd size 8 (dptx_port_ep.c:21-24)");
_Static_assert(offsetof(struct asi_dcpdptx_connection_cmd, unk) == 0, "connection_cmd.unk offset");
_Static_assert(offsetof(struct asi_dcpdptx_connection_cmd, target) == 4,
               "connection_cmd.target offset");

size_t asi_dcpdptx_connection_cmd_pack(uint32_t unk, uint32_t target,
                                          uint8_t out[ASI_DCPDPTX_CONNECTION_CMD_SIZE]);
int asi_dcpdptx_connection_cmd_parse(const uint8_t in[ASI_DCPDPTX_CONNECTION_CMD_SIZE],
                                        uint32_t *unk, uint32_t *target);

/* struct dcpdptx_hotplug_cmd, dptx_port_ep.c:26-29. The request+reply body
 * for "set_hpd": unk=1 if asserting HPD, else 0 (dptx_port_ep.c:204-205);
 * dptxport_set_hpd treats any reply unk != 1 as an error even when hpd was
 * false (dptx_port_ep.c:210-211) -- reproduced exactly, not "corrected". */
struct asi_dcpdptx_hotplug_cmd {
    uint8_t _pad0[16];
    uint32_t unk;
} ASI_DCPDPTX_PACKED;
#define ASI_DCPDPTX_HOTPLUG_CMD_SIZE 20u

_Static_assert(sizeof(struct asi_dcpdptx_hotplug_cmd) == ASI_DCPDPTX_HOTPLUG_CMD_SIZE,
               "dcpdptx_hotplug_cmd size 20 (dptx_port_ep.c:26-29)");
_Static_assert(offsetof(struct asi_dcpdptx_hotplug_cmd, unk) == 16, "hotplug_cmd.unk offset");

size_t asi_dcpdptx_hotplug_cmd_pack(bool hpd, uint8_t out[ASI_DCPDPTX_HOTPLUG_CMD_SIZE]);
int asi_dcpdptx_hotplug_cmd_parse(const uint8_t in[ASI_DCPDPTX_HOTPLUG_CMD_SIZE], uint32_t *unk);

/* ASI_DCPDPTX_PACK_POP -- end of region 2 (opened at
 * asi_dcpdptx_connection_cmd above). Nothing packed follows. */
#if defined(_MSC_VER)
#  pragma pack(pop)
#endif

#endif
