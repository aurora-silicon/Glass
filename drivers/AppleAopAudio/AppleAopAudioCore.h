/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_AOP_AUDIO_CORE_H
#define NTASI_APPLE_AOP_AUDIO_CORE_H

/*
 * Apple AOP (Always-On Processor) audio EPIC protocol contract, host-testable
 * seam.  This is the path to the *internal microphone array* on J414s.
 *
 * Clean-room C reimplementation of wire formats documented by the GPL-2.0-or-MIT
 * Rust drivers sound/soc/apple/aop_audio.rs and drivers/soc/apple/aop.rs at
 * Asahi linux-asahi 030248d39b401c94695c9f7df2fed630d35120cd, cross-checked
 * against the MIT-licensed m1n1 proxyclient modules
 * proxyclient/m1n1/fw/aop/{base,ipc,aopep,client}.py and
 * proxyclient/experiments/aop_audio.py.  Only wire formats, register offsets,
 * magic constants and documented behaviour are reproduced -- see LICENSES.md.
 * No Rust source was copied.
 *
 * ==========================================================================
 * READ THIS FIRST: the internal microphone is NOT on the MCA I2S complex.
 * ==========================================================================
 * On J414s the `sound` node has exactly two dai-links, "Speakers" and
 * "Headphone Jack".  There is no mic DAI.  The microphone array is PDM,
 * decimated by AOP firmware, and delivered over the AOP's own ADMAC instance.
 * Reaching it means a second full coprocessor bring-up:
 *
 *   aop SRAM    0x2a6c00000 + 0x250000   (ADT reg index 2; see the trap below)
 *   aop ASC     0x2a6400000 + 0x6c000    (ADT reg index 0)  AIC 613..616
 *   aop_dart    0x2a6808000 + 0x4000     AIC 628      (stream 0 = AOP,
 *                                                      stream 10 = AOP ADMAC)
 *   aop_admac   0x2a6980000 + 0x34000    AIC 631, IRQ output index 2
 *   audio data  aop_admac channel 1      (odd -> RX)
 *
 * VERIFIED against the pinned live-ADT capture
 * (sha256 93d96b4a3ea736288278606b723f263361c6ae6c3d5c4f24f08f6f7a73f4b66e).
 *
 * This file models the parts that are pure data: the EPIC header, the wrapped
 * call payloads, the PDM/decimator configuration blocks, the platform-data
 * contract that supplies them, and the FourCC device/power-state identifiers.
 * The AFK ring transport lives in AppleAopAfkCore.{c,h}, the coprocessor boot
 * decision in AppleAopBootCore.{c,h}, and the capture ring in
 * AppleAopCaptureCore.{c,h}.
 *
 * No MMIO, no WDK dependency.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* -- AOP coprocessor boot registers ------------------------------------- *
 *
 * CORRECTION (2026-07-30): an earlier revision of this header described
 * BOOTARGS_OFFSET/BOOTARGS_SIZE as "bootargs at SRAM offset 0x22c, size
 * 0x230".  That is a misreading of aop.rs:783-784 and of m1n1's
 * AOPBase._bootargs_span.  0x22c and 0x230 are the addresses of two u32 words
 * inside AOP SRAM which *hold* the offset and the byte length of the bootargs
 * blob.  Neither driver ever constructs a bootargs blob: the blob is already
 * placed by the Apple boot chain and both only patch four keys of it in place.
 * See AppleAopBootCore.h.
 */

#define NTASI_AOP_MMIO_SIZE            0x1e0000u /* aop.rs AOP_MMIO_SIZE */
#define NTASI_AOP_SRAM_WINDOW          0x250000u /* live ADT reg[2] length  */
#define NTASI_AOP_ASC_MMIO_SIZE        0x4000u   /* aop.rs ASC_MMIO_SIZE    */
#define NTASI_AOP_ASC_WINDOW           0x6c000u  /* live ADT reg[0] length  */
#define NTASI_AOP_BOOTARGS_PTR_OFFSET  0x22cu    /* u32: blob offset in SRAM */
#define NTASI_AOP_BOOTARGS_PTR_SIZE    0x230u    /* u32: blob length         */
/*
 * The firmware's own view of its bootargs/nub region -- what it reaches through
 * the AOP DART, not the host MMIO window.  m1n1 proxyclient aop/base.py logs
 * these four dwords right before it writes the bootargs blob: va (the DVA the
 * coprocessor uses) and phys (the backing physical).  On a cold boot the driver
 * must install a DART mapping DVA=va -> phys or the firmware faults reading its
 * own bootargs before it ever posts an RTKit message.
 */
#define NTASI_AOP_BOOTARGS_REGION_VA_LO 0x234u   /* u32: firmware DVA, low   */
#define NTASI_AOP_BOOTARGS_REGION_VA_HI 0x238u   /* u32: firmware DVA, high  */
#define NTASI_AOP_BOOTARGS_REGION_PA_LO 0x23cu   /* u32: backing phys, low   */
#define NTASI_AOP_BOOTARGS_REGION_PA_HI 0x240u   /* u32: backing phys, high  */
#define NTASI_AOP_CPU_CONTROL          0x44u
#define NTASI_AOP_CPU_RUN              (1u << 4)

/* -- AFK endpoint/opcode constants (aop.rs:36-52) ----------------------- */

#define NTASI_AOP_AFK_ENDPOINT_START 0x20u
#define NTASI_AOP_AFK_ENDPOINT_COUNT 0x0fu
#define NTASI_AOP_AFK_RB_BLOCK_STEP  0x40u

/*
 * VERIFIED from m1n1 proxyclient/m1n1/fw/aop/client.py: the AOP publishes
 * endpoints 0x20 (SPUApp), 0x21 (accel), 0x22 (gyro), 0x24 (ALS),
 * 0x25 (wakehint), 0x26 (unk26), 0x27 (aop-audio), 0x28 (voicetrigger).
 * The audio service announces itself as "aop-audio"; the driver must still
 * match on the announced name rather than assume 0x27, because the endpoint
 * numbering is a firmware property, not an architectural constant.
 */
#define NTASI_AOP_AFK_ENDPOINT_AUDIO_HINT 0x27u

#define NTASI_AOP_AFK_OPC_INIT         0x80u
#define NTASI_AOP_AFK_OPC_INIT_TX      0x8au
#define NTASI_AOP_AFK_OPC_INIT_RX      0x8bu
#define NTASI_AOP_AFK_OPC_INIT_UNK     0x8cu
#define NTASI_AOP_AFK_OPC_GET_BUF      0x89u
#define NTASI_AOP_AFK_OPC_SEND         0xa2u
#define NTASI_AOP_AFK_OPC_RECV         0x85u
#define NTASI_AOP_AFK_OPC_START_ACK    0x86u
#define NTASI_AOP_AFK_OPC_SLEEP_ACK    0x87u
#define NTASI_AOP_AFK_OPC_SHUTDOWN_ACK 0xc1u

/* -- EPIC constants (aop.rs:53-63, aop_audio.rs:45) --------------------- */

#define NTASI_AOP_EPIC_TYPE_NOTIFY            0u
#define NTASI_AOP_EPIC_CATEGORY_REPORT        0x00u
#define NTASI_AOP_EPIC_CATEGORY_NOTIFY        0x10u
#define NTASI_AOP_EPIC_CATEGORY_REPLY         0x20u
#define NTASI_AOP_EPIC_SUBTYPE_STD_SERVICE      0xc0u
#define NTASI_AOP_EPIC_SUBTYPE_FAKEHID_REPORT   0xc4u
#define NTASI_AOP_EPIC_SUBTYPE_RETCODE          0x84u
#define NTASI_AOP_EPIC_SUBTYPE_RETCODE_PAYLOAD  0xa0u
#define NTASI_AOP_EPIC_SUBTYPE_STRING           0x8au
#define NTASI_AOP_EPIC_SUBTYPE_WRAPPED_CALL     0x20u

/* Version/sub-version aop.rs:559-568 stamps into every outgoing notify. */
#define NTASI_AOP_EPIC_VERSION     2u
#define NTASI_AOP_EPIC_SUB_VERSION 2u

/* Queue-entry magics " POI" / " POA" (aop.rs:62-63), big-endian FourCCs. */
#define NTASI_AOP_QE_MAGIC1 0x20504f49u /* " POI" */
#define NTASI_AOP_QE_MAGIC2 0x20504f41u /* " POA" */

/* -- audio call types (aop_audio.rs:46-47) ------------------------------ */

#define NTASI_AOP_CALLTYPE_AUDIO_PROBE_DEVICE  0xc3000001u
#define NTASI_AOP_CALLTYPE_AUDIO_ATTACH_DEVICE 0xc3000002u
#define NTASI_AOP_CALLTYPE_AUDIO_SET_PROP      0xc3000005u

/* Property modifiers used with AUDIO_SET_PROP. */
#define NTASI_AOP_PROP_PDM_CONFIG       200u /* aop_audio.rs set_pdm_config */
#define NTASI_AOP_PROP_POWER_SETTING    202u /* aop_audio.rs set_audio_power */
#define NTASI_AOP_PROP_DECIMATOR_CONFIG 210u /* aop_audio.rs set_decimator_config */
#define NTASI_AOP_PROP_LPAI_CHANNEL     301u /* aop_audio.rs set_lpai_channel_cfg */

/*
 * Device and power-state identifiers are big-endian FourCCs
 * (aop_audio.rs:83-88).  VERIFIED against the live ADT: the nodes are named
 * audio-pdm2 / audio-hp / audio-lp-mic-in but their `identifier` properties --
 * which is what AUDIO_ATTACH_DEVICE actually carries -- are pdm0 / hpai / lpai.
 * Do NOT "correct" pdm0 to pdm2.
 */
#define NTASI_AOP_DEV_PDM0 0x70646d30u /* "pdm0" */
#define NTASI_AOP_DEV_LPAI 0x6c706169u /* "lpai" */
#define NTASI_AOP_DEV_HPAI 0x68706169u /* "hpai" */

/*
 * Asahi's naming is confusing and is preserved verbatim so the mapping to the
 * upstream source stays checkable:
 *   POWER_STATE_OFF  = "idle"  -- asleep, the state the AOP boots into
 *   POWER_STATE_IDLE = "pw1 "  -- awake, ADMAC powered, not capturing
 *   POWER_STATE_ON   = "pwrd"  -- capturing
 */
#define NTASI_AOP_POWER_STATE_OFF  0x69646c65u /* "idle" */
#define NTASI_AOP_POWER_STATE_IDLE 0x70773120u /* "pw1 " */
#define NTASI_AOP_POWER_STATE_ON   0x70777264u /* "pwrd" */

/* Pack/unpack a big-endian FourCC, mirroring aop.rs's from_fourcc(). */
uint32_t ntasi_aop_fourcc(const char code[4]);
void     ntasi_aop_fourcc_decode(uint32_t value, char out[4]);

/* -- PDM parameters ------------------------------------------------------ */

/*
 * The PDMConfig / DecimatorConfig coefficient field is a FIXED 480-byte array,
 * i.e. 120 u32 slots.  See the resolution note on ntasi_aop_pdm_tap_count().
 */
#define NTASI_AOP_PDM_COEFF_SLOTS 120u
#define NTASI_AOP_PDM_COEFF_BYTES (NTASI_AOP_PDM_COEFF_SLOTS * 4u)
/* Retained name for the value Asahi hardcodes into `coeff_bulk`. */
#define NTASI_AOP_PDM_NUM_COEFFS NTASI_AOP_PDM_COEFF_SLOTS

/* J414s dc-2400000 values, VERIFIED from the live ADT. */
#define NTASI_AOP_FILTER_LENGTHS 0x542c47u
#define NTASI_AOP_DECIMATION_RATIO1 0x0fu
#define NTASI_AOP_DECIMATION_RATIO2 0x05u
#define NTASI_AOP_DECIMATION_RATIO3 0x02u
#define NTASI_AOP_DECIMATOR_LATENCY 15u

#define NTASI_AOP_PDM_BYTES_PER_SAMPLE   2u
#define NTASI_AOP_PDM_CLOCK_SOURCE       0x706c6c20u /* 'pll ' */
#define NTASI_AOP_PDM_FREQUENCY          2400000u
#define NTASI_AOP_PDMC_FREQUENCY         24000000u
#define NTASI_AOP_PDM_SLOW_CLOCK_SPEED   24000000u
#define NTASI_AOP_PDM_FAST_CLOCK_SPEED   24000000u
#define NTASI_AOP_PDM_CHANNEL_POLARITY   256u
#define NTASI_AOP_PDM_CHANNEL_PHASE      0u
#define NTASI_AOP_PDM_UNK1               0xf7600u
#define NTASI_AOP_PDM_MIC_TURN_ON_MS     20u
#define NTASI_AOP_PDM_MIC_SETTLE_MS      50u

/*
 * ===========================================================================
 * RESOLVED: "the ADT carries 100 coefficients, Asahi hardcodes 120"
 * ===========================================================================
 * There is no conflict.  The wire field is a fixed 120-slot array; the ADT
 * carries the *live tap set*, and Asahi's literal is that same tap set
 * zero-padded to fill the array.  Machine-checked, offline, against the pinned
 * capture (drivers/AppleAopAudio/tests/run-host-tests.sh asserts the byte
 * equality when the capture is present):
 *
 *   asahi COEFFICIENTS[0:400]  == ADT dc-2400000 `coefficients`  (byte-exact)
 *   asahi COEFFICIENTS[400:480] == 80 zero bytes
 *
 * The real tap count is a function of `filterLengths`, not of `coeff_bulk`.
 * filterLengths is three u8 filter lengths packed low-to-high; each stage
 * stores only the symmetric half of its taps, so
 *
 *   taps = sum over i in {0,1,2} of ((filterLengths >> (8*i)) & 0xff) + 1) / 2
 *
 * which reproduces BOTH J414s tables exactly:
 *   dc-2400000  0x00542c47 -> (71,44,84) -> 36+22+42 = 100 u32 = 400 bytes  OK
 *   dc-800000   0x00542c11 -> (17,44,84) ->  9+22+42 =  73 u32 = 292 bytes  OK
 *
 * `coeff_bulk` is therefore the array capacity the host is transferring (120),
 * not the tap count.  m1n1's proxyclient experiment independently agrees: it
 * reads the 100-entry table out of the ADT, pads it, and sends coeff_bulk=120.
 * This driver takes the taps from platform data, validates them against
 * filterLengths, and fails closed on mismatch.
 */
uint32_t ntasi_aop_pdm_tap_count(uint32_t filter_lengths);

/*
 * Asahi's compiled-in 480-byte table.  Kept as a *fallback of last resort* and
 * as the reference the ADT is checked against; the shipping path takes the
 * table from platform data.  Reverse-engineered data, not an Apple firmware
 * blob.
 */
extern const uint8_t ntasi_aop_pdm_coefficients[NTASI_AOP_PDM_COEFF_BYTES];

/* -- stream format the AOP mic actually offers (aop_pcm_open) ------------ */

#define NTASI_AOP_MIC_RATE      48000u
#define NTASI_AOP_MIC_CHANNELS  3u
#define NTASI_AOP_MIC_SAMPLE_BITS 32u
#define NTASI_AOP_MIC_PERIOD_BYTES_MIN 256u
#define NTASI_AOP_MIC_PERIOD_BYTES_MAX 0x4000u
#define NTASI_AOP_MIC_PERIODS_MIN 2u
#define NTASI_AOP_MIC_FIFO_SIZE 16u
/* The AOP mic ADMAC channel: dmas = <&aop_admac 1>, odd => RX. */
#define NTASI_AOP_MIC_ADMAC_CHANNEL 1u
#define NTASI_AOP_ADMAC_IRQ_INDEX   2u
#define NTASI_AOP_DART_STREAM_AOP   0u
#define NTASI_AOP_DART_STREAM_ADMAC 10u

/* -- wire structures --------------------------------------------------- */

enum ntasi_aop_status {
    NTASI_AOP_OK = 0,
    NTASI_AOP_ERR_ARGUMENT = -1,
    NTASI_AOP_ERR_CAPACITY = -2,
    NTASI_AOP_ERR_MALFORMED = -3,
    NTASI_AOP_ERR_MISMATCH = -4,
    NTASI_AOP_ERR_UNSUPPORTED = -5,
};

/*
 * EPIC header, aop.rs:85-102.  Declared as explicit byte offsets rather than a
 * packed struct so the layout cannot drift with compiler settings.
 *
 *   0x00 u8  version      0x14 u8  sub_version
 *   0x01 u16 seq          0x15 u8  category
 *   0x03 u8  pad          0x16 u16 subtype
 *   0x04 u32 unk0         0x18 u16 tag
 *   0x08 u64 timestamp    0x1a u16 unk1
 *   0x10 u32 length       0x1c u64 pad1
 *                         0x24 u32 inline_len     size = 0x28
 */
#define NTASI_AOP_EPIC_HEADER_SIZE 0x28u
#define NTASI_AOP_EPIC_OFF_VERSION      0x00u
#define NTASI_AOP_EPIC_OFF_SEQ          0x01u
#define NTASI_AOP_EPIC_OFF_TIMESTAMP    0x08u
#define NTASI_AOP_EPIC_OFF_LENGTH       0x10u
#define NTASI_AOP_EPIC_OFF_SUB_VERSION  0x14u
#define NTASI_AOP_EPIC_OFF_CATEGORY     0x15u
#define NTASI_AOP_EPIC_OFF_SUBTYPE      0x16u
#define NTASI_AOP_EPIC_OFF_TAG          0x18u
#define NTASI_AOP_EPIC_OFF_INLINE_LEN   0x24u

struct ntasi_aop_epic_header {
    uint8_t  version;
    uint16_t seq;
    uint64_t timestamp;
    uint32_t length;
    uint8_t  sub_version;
    uint8_t  category;
    uint16_t subtype;
    uint16_t tag;
    uint32_t inline_len;
};

int ntasi_aop_epic_header_encode(const struct ntasi_aop_epic_header *hdr, uint8_t *out,
                                 size_t capacity);
int ntasi_aop_epic_header_decode(const uint8_t *in, size_t length,
                                 struct ntasi_aop_epic_header *out);

/*
 * Build the exact EPIC header aop.rs::epic_notify() emits for a wrapped call:
 * version 2, sub_version 2, category NOTIFY, the caller's subtype/seq/tag, and
 * `length` = the payload byte count.  Everything else is zero.
 */
int ntasi_aop_epic_build_notify(uint16_t seq, uint16_t subtype, uint16_t tag,
                                uint32_t payload_length, uint8_t *out, size_t capacity);

/*
 * EPIC service announcement, aop.rs:104-113.  Sent by the coprocessor with
 * category REPORT / subtype STD_SERVICE.  44 bytes:
 *   0x00 [20] name (NUL-padded)   0x18 u32 unk1
 *   0x14 u32  unk0                0x20 u32 channel
 *   0x18 u32  retcode ...         (see the offsets below)
 */
#define NTASI_AOP_SERVICE_ANNOUNCE_LEN 44u
#define NTASI_AOP_SERVICE_NAME_LEN     20u
#define NTASI_AOP_SERVICE_OFF_UNK0     0x14u
#define NTASI_AOP_SERVICE_OFF_RETCODE  0x18u
#define NTASI_AOP_SERVICE_OFF_UNK1     0x1cu
#define NTASI_AOP_SERVICE_OFF_CHANNEL  0x20u

struct ntasi_aop_service_announce {
    char     name[NTASI_AOP_SERVICE_NAME_LEN + 1]; /* NUL terminated */
    uint32_t retcode;
    uint32_t channel;
};

int ntasi_aop_service_announce_parse(const uint8_t *in, size_t length,
                                     struct ntasi_aop_service_announce *out);

/* True when the announcement names the microphone service. */
bool ntasi_aop_service_is_audio(const struct ntasi_aop_service_announce *svc);

/*
 * Reply payload for a wrapped call.  aop.rs:423-461: category REPLY, subtype
 * RETCODE / RETCODE_PAYLOAD / STRING, first u32 is the return code, remaining
 * bytes are the optional out-of-band return data.  The tag in the EPIC header
 * selects the in-flight call.
 */
struct ntasi_aop_reply {
    uint32_t       retcode;
    const uint8_t *data;
    size_t         data_length;
};

int ntasi_aop_reply_parse(const struct ntasi_aop_epic_header *hdr, const uint8_t *payload,
                          size_t payload_length, struct ntasi_aop_reply *out);

/*
 * AudioAttachDevice, aop_audio.rs:90-114.  Buffer is 0x30 bytes and the `len`
 * field is 0x2c.  `len` is uniformly "the byte count that follows the first
 * u32" -- 0x30 - 4 == 0x2c here, 52 + payload - 4 for AudioSetDeviceProp.
 *   0x00 u32 zero          0x1c u32 pad
 *   0x04 u32 unk0 = ~0     0x20 u64 len = 0x2c
 *   0x08 u32 calltype      0x28 u32 dev_id
 *   0x0c u64 zero          0x2c u32 pad
 *   0x14 u64 zero
 */
#define NTASI_AOP_ATTACH_DEVICE_WIRE_LEN 0x2cu
#define NTASI_AOP_ATTACH_DEVICE_BUF_LEN  0x30u

int ntasi_aop_build_attach_device(uint32_t dev_id, uint8_t *out, size_t capacity,
                                  size_t *out_length);

/*
 * AudioSetDeviceProp<T> prologue, aop_audio.rs:204-248.  52 bytes, then the
 * payload:
 *   0x00 u32 zero          0x24 u32 pad
 *   0x04 u32 unk0 = ~0     0x28 u32 dev_id
 *   0x08 u32 calltype      0x2c u32 modifier
 *   0x0c [8] zero          0x30 u32 len2 = sizeof(payload)
 *   0x14 [8] zero          0x34 ... payload
 *   0x1c u32 pad
 *   0x20 u32 len  = sizeof(payload) + 0x30
 *
 * NOTE the two length fields are different and both matter.  An earlier
 * revision of this file wrote `len = 12 + payload` and left `unk0` zero; both
 * were wrong (aop_audio.rs:238-247 sets unk0 = 0xFFFFFFFF and
 * len = size_of::<T>() + 0x30).
 */
#define NTASI_AOP_SET_PROP_PROLOGUE 52u
#define NTASI_AOP_SET_PROP_LEN_BIAS 0x30u

int ntasi_aop_build_set_prop(uint32_t dev_id, uint32_t modifier, const uint8_t *payload,
                             size_t payload_length, uint8_t *out, size_t capacity,
                             size_t *out_length);

/*
 * PowerSetting, aop_audio.rs:180-202.  repr(C, packed(4)) over
 * u32,u32,u32,[u8;8],u32,u32,[u8;20] == 48 bytes.  An earlier revision of this
 * file said 44; the trailing zero field is [u8;20], not [u8;16].
 *   0x00 u32 dev_id      0x14 u32 target_pstate
 *   0x04 u32 cookie      0x18 u32 unk1
 *   0x08 u32 unk0        0x1c [20] zero
 *   0x0c [8] zero
 */
#define NTASI_AOP_POWER_SETTING_LEN 48u

int ntasi_aop_build_power_setting(uint32_t dev_id, uint32_t cookie, uint32_t target_pstate,
                                  uint32_t unk1, uint8_t *out, size_t capacity,
                                  size_t *out_length);

/*
 * The full SetDeviceProp(hpai, 202, PowerSetting) message, which is what the
 * driver actually sends.  Both the outer dev_id and the inner dev_id are
 * `hpai` (aop_audio.rs:397-405).
 */
#define NTASI_AOP_POWER_MESSAGE_LEN \
    (NTASI_AOP_SET_PROP_PROLOGUE + NTASI_AOP_POWER_SETTING_LEN)

int ntasi_aop_build_power_message(uint32_t cookie, uint32_t target_pstate, uint32_t unk1,
                                  uint8_t *out, size_t capacity, size_t *out_length);

/*
 * LpaiChannelConfig, aop_audio.rs:116-123 / 362-381: SetDeviceProp(lpai, 301,
 * {7, 7, 1, 7}).  16 bytes.  m1n1 calls it initChannelControl.
 */
#define NTASI_AOP_LPAI_CHANNEL_CONFIG_LEN 16u
#define NTASI_AOP_LPAI_MESSAGE_LEN \
    (NTASI_AOP_SET_PROP_PROLOGUE + NTASI_AOP_LPAI_CHANNEL_CONFIG_LEN)

int ntasi_aop_build_lpai_channel_config(uint8_t *out, size_t capacity, size_t *out_length);
int ntasi_aop_build_lpai_message(uint8_t *out, size_t capacity, size_t *out_length);

/*
 * PDMConfig, aop_audio.rs:125-159.  Size asserted in the Rust as
 * 36 + 14 + (120 * 4) + 32 + 69 + 1 = 632 bytes.
 */
#define NTASI_AOP_PDM_CONFIG_LEN (36u + 14u + NTASI_AOP_PDM_COEFF_BYTES + 32u + 69u + 1u)

/* DecimatorConfig, aop_audio.rs:161-178.  16 + (120 * 4) = 496 bytes. */
#define NTASI_AOP_DECIMATOR_CONFIG_LEN (16u + NTASI_AOP_PDM_COEFF_BYTES)

#define NTASI_AOP_PDM_MESSAGE_LEN \
    (NTASI_AOP_SET_PROP_PROLOGUE + NTASI_AOP_PDM_CONFIG_LEN)
#define NTASI_AOP_DECIMATOR_MESSAGE_LEN \
    (NTASI_AOP_SET_PROP_PROLOGUE + NTASI_AOP_DECIMATOR_CONFIG_LEN)

/* -- platform-supplied PDM parameters ----------------------------------- *
 *
 * Everything the two configuration calls need, sourced from the machine's own
 * ADT via the ACPI `APDM` buffer method (integration/hardware/m2-pro/
 * aop-audio/AOPA.asl).  Using platform data rather than a compiled-in literal
 * is both the licence-clean choice and the correct one: the ADT is the
 * machine's truth and a different chassis would carry a different table.
 */
struct ntasi_aop_pdm_params {
    uint32_t bytes_per_sample;
    uint32_t clock_source;            /* FourCC, 'pll ' on J414s */
    uint32_t pdm_frequency;
    uint32_t pdmc_frequency;
    uint32_t slow_clock_speed;
    uint32_t fast_clock_speed;
    uint32_t channel_polarity_select;
    uint32_t channel_phase_select;
    uint32_t filter_lengths;
    uint8_t  ratio1;
    uint8_t  ratio2;
    uint8_t  ratio3;
    uint8_t  channel_count;
    uint32_t latency;
    uint16_t mic_turn_on_time_ms;
    uint16_t mic_settle_time_ms;
    uint32_t coefficient_count;       /* u32 taps actually supplied */
    uint8_t  coefficients[NTASI_AOP_PDM_COEFF_BYTES]; /* zero padded */
};

/*
 * Populate `out` with the J414s values this project has verified, using the
 * compiled-in Asahi coefficient table.  This is the fallback used when the
 * platform does not publish APDM; it is correct for J414s and only for J414s.
 */
void ntasi_aop_pdm_params_default(struct ntasi_aop_pdm_params *out);

/*
 * Fail-closed validation.  Rejects:
 *   - a tap count that disagrees with filter_lengths (the one thing the ADT
 *     and Asahi appeared to disagree about);
 *   - more taps than the 120-slot wire array can hold;
 *   - a channel count that is not the 3 this machine has;
 *   - a zero sample rate/clock, a zero ratio, or a bytes_per_sample that is
 *     not 1, 2 or 4.
 */
int ntasi_aop_pdm_params_validate(const struct ntasi_aop_pdm_params *params);

/* -- ACPI APDM platform-data blob --------------------------------------- *
 *
 * A single ACPI Buffer carrying the whole PDM parameter set, so the driver
 * makes one IOCTL_ACPI_EVAL_METHOD round trip instead of fifteen and so the
 * entire decode is host-testable.  Little-endian throughout.
 *
 *   0x00 u32 magic = 'APDM' stored as the bytes 'A','P','D','M'
 *   0x04 u16 version = 1          0x2c u32 channel_phase_select
 *   0x06 u16 header_length = 0x40 0x30 u32 filter_lengths
 *   0x08 u32 total_length         0x34 u8  ratio1
 *   0x0c u32 flags                0x35 u8  ratio2
 *   0x10 u32 bytes_per_sample     0x36 u8  ratio3
 *   0x14 u32 clock_source         0x37 u8  channel_count
 *   0x18 u32 pdm_frequency        0x38 u32 latency
 *   0x1c u32 pdmc_frequency       0x3c u16 mic_turn_on_time_ms
 *   0x20 u32 slow_clock_speed     0x3e u16 mic_settle_time_ms
 *   0x24 u32 fast_clock_speed     0x40 ... coefficients
 *   0x28 u32 channel_polarity_select
 */
#define NTASI_AOP_APDM_MAGIC        0x4d445041u /* 'A','P','D','M' as LE u32 */
#define NTASI_AOP_APDM_VERSION      1u
#define NTASI_AOP_APDM_HEADER_LEN   0x40u
#define NTASI_AOP_APDM_MAX_LEN      (NTASI_AOP_APDM_HEADER_LEN + NTASI_AOP_PDM_COEFF_BYTES)

int ntasi_aop_apdm_parse(const uint8_t *blob, size_t length,
                         struct ntasi_aop_pdm_params *out);

/* Encode the reverse direction; used by the tests and by the ASL generator. */
int ntasi_aop_apdm_encode(const struct ntasi_aop_pdm_params *params, uint8_t *out,
                          size_t capacity, size_t *out_length);

/* -- configuration payload builders ------------------------------------- */

int ntasi_aop_build_pdm_config(const struct ntasi_aop_pdm_params *params, uint8_t *out,
                               size_t capacity, size_t *out_length);
int ntasi_aop_build_decimator_config(const struct ntasi_aop_pdm_params *params,
                                     uint8_t *out, size_t capacity, size_t *out_length);

/* Prologue-wrapped forms, ready to hand to the EPIC layer. */
int ntasi_aop_build_pdm_message(const struct ntasi_aop_pdm_params *params, uint8_t *out,
                                size_t capacity, size_t *out_length);
int ntasi_aop_build_decimator_message(const struct ntasi_aop_pdm_params *params,
                                      uint8_t *out, size_t capacity, size_t *out_length);

/* -- power-state walk ---------------------------------------------------- *
 *
 * aop_pcm_open/close.  Legal transitions only; the AOP rejects (and Asahi's
 * comment in m1n1 warns about) skipping a step.
 *
 *   off/idle --pw1 --> idle --pwrd--> on        (open)
 *   on --pw1 --> idle --idle--> off             (close)
 */
enum ntasi_aop_pstate {
    NTASI_AOP_PSTATE_OFF = 0,  /* "idle" */
    NTASI_AOP_PSTATE_IDLE = 1, /* "pw1 " */
    NTASI_AOP_PSTATE_ON = 2,   /* "pwrd" */
};

uint32_t ntasi_aop_pstate_fourcc(enum ntasi_aop_pstate state);
int      ntasi_aop_pstate_from_fourcc(uint32_t value, enum ntasi_aop_pstate *out);

/*
 * The `unk1` field of PowerSetting is not free: aop_audio.rs uses 0 going up
 * to "pw1 " from off, 1 going to "pwrd", 1 coming back down to "pw1 ", 0 going
 * to "idle".  m1n1's experiment uses the same values.  Returns
 * NTASI_AOP_ERR_UNSUPPORTED for a transition neither implementation performs.
 */
int ntasi_aop_pstate_transition(enum ntasi_aop_pstate from, enum ntasi_aop_pstate to,
                                uint32_t *out_target_fourcc, uint32_t *out_unk1);

/* -- AFK ring-buffer message helpers (retained; see AppleAopAfkCore.h) --- */

void ntasi_aop_afk_rb_decode_init(uint64_t msg, uint32_t *out_size, uint32_t *out_offset);
uint32_t ntasi_aop_afk_rb_decode_getbuf_size(uint64_t msg);

#endif /* NTASI_APPLE_AOP_AUDIO_CORE_H */
