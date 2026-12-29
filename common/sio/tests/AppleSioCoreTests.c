/* SPDX-License-Identifier: MIT */
#include "../AppleSioCore.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-sio: FAIL: %s\n", what);
        exit(1);
    }
}

static void checku64(uint64_t got, uint64_t want, const char *what)
{
    if (got != want) {
        printf("apple-sio: FAIL: %s: got 0x%" PRIx64 " want 0x%" PRIx64 "\n", what, got, want);
        exit(1);
    }
}

/* -- constants: pin against sio.c literals, not against our own macros --- */

static void test_constants(void)
{
    check(NTASI_SIO_PARAM_UNK_000B == 0x000b, "PARAM_UNK_000b literal");
    check(NTASI_SIO_PARAM_PANIC_BUFFER == 0x000f, "PARAM_PANIC_BUFFER literal");
    check(NTASI_SIO_PARAM_MAP_RANGE == 0x001a, "PARAM_MAP_RANGE literal");
    check(NTASI_SIO_PARAM_DEVICE_TYPE == 0x001c, "PARAM_DEVICE_TYPE literal");
    check(NTASI_SIO_PARAM_TUNABLES == 0x001e, "PARAM_TUNABLES literal");
    check(NTASI_SIO_PARAM_DMASHIM_DATA == 0x0022, "PARAM_DMASHIM_DATA literal");
    check(NTASI_SIO_PARAM_UNK_030D == 0x030d, "PARAM_UNK_030d literal");
    check(NTASI_SIO_MAX_FWDATA == 6, "MAX_FWDATA literal");
    check(NTASI_SIO_MAX_FWPARAMS == 16, "MAX_FWPARAMS literal");
    checku64(NTASI_SIO_IOVA_BASE_DEFAULT, 0x30000ull, "iova_base literal");
    check(NTASI_SIO_FWPARAM_PAGE_SHIFT == 12, "page shift literal");
    check(NTASI_SIO_ALIGN_4K == 0x1000, "SZ_4K literal");
    check(NTASI_SIO_ALIGN_16K == 0x4000, "SZ_16K literal");
    check(NTASI_SIO_KEY_SPACER == 0xFFFFFFFFu, "SPACER literal");
}

/* -- 4-character key codec ------------------------------------------------ */

static void test_key_codec(void)
{
    /* Values hand-computed from ASCII, matching sio.c:14's big-endian pack. */
    check(ntasi_sio_key_encode("MISC") == 0x4D495343u, "encode MISC");
    check(ntasi_sio_key_encode("SSPI") == 0x53535049u, "encode SSPI");
    check(ntasi_sio_key_encode("dAPD") == 0x64415044u, "encode dAPD");
    check(ntasi_sio_key_encode("\xff\xff\xff\xff") == NTASI_SIO_KEY_SPACER, "encode SPACER");

    char out[4];
    ntasi_sio_key_decode(0x4D495343u, out);
    check(memcmp(out, "MISC", 4) == 0, "decode MISC");
    ntasi_sio_key_decode(NTASI_SIO_KEY_SPACER, out);
    check((unsigned char)out[0] == 0xff && (unsigned char)out[3] == 0xff, "decode SPACER");

    /* Round trip through the whole device-type key catalog. */
    static const char *const names[8] = {"dSPI", "dUAR", "dMCA", "dDPA",
                                          "dPDM", "dALE", "dAMC", "dAPD"};
    for (int i = 0; i < 8; i++) {
        uint32_t enc = ntasi_sio_key_encode(names[i]);
        char back[4];
        ntasi_sio_key_decode(enc, back);
        check(memcmp(back, names[i], 4) == 0, "device-type key round trip");
    }
}

/* -- copy_rules[] table, sio.c:94-134 ------------------------------------- */

static void test_copy_rules_table(void)
{
    check(NTASI_SIO_NUM_COPY_RULES == 7, "7 copy rules");

    const struct ntasi_sio_copy_rule *r = ntasi_sio_copy_rules;

    check(strcmp(r[0].prop, "asio-ascwrap-tunables") == 0, "rule0 prop");
    check(r[0].fw_param == NTASI_SIO_PARAM_TUNABLES, "rule0 fw_param");
    check(!r[0].keyed, "rule0 not keyed");

    check(r[1].prop == NULL, "rule1 no prop");
    check(r[1].fw_param == NTASI_SIO_PARAM_UNK_000B, "rule1 fw_param");
    check(r[1].blobsize == 0x1b80u, "rule1 blobsize");

    check(r[2].fw_param == NTASI_SIO_PARAM_PANIC_BUFFER, "rule2 fw_param");
    check(r[2].blobsize == 0x1e000u, "rule2 blobsize");

    check(r[3].fw_param == NTASI_SIO_PARAM_UNK_030D, "rule3 fw_param");
    check(r[3].blobsize == 0x4000u, "rule3 blobsize");

    check(strcmp(r[4].prop, "map-range") == 0, "rule4 prop");
    check(r[4].fw_param == NTASI_SIO_PARAM_MAP_RANGE, "rule4 fw_param");
    check(r[4].keyed && r[4].blobsize == 16u && r[4].nkeys == 4u, "rule4 shape");
    check(r[4].keys[0] == NTASI_SIO_KEY_SPACER && r[4].keys[1] == NTASI_SIO_KEY_SPACER &&
              r[4].keys[2] == NTASI_SIO_KEY_SPACER,
          "rule4 spacer slots");
    check(r[4].keys[3] == ntasi_sio_key_encode("MISC"), "rule4 MISC slot");

    check(strcmp(r[5].prop, "dmashim") == 0, "rule5 prop");
    check(r[5].fw_param == NTASI_SIO_PARAM_DMASHIM_DATA, "rule5 fw_param");
    check(r[5].keyed && r[5].blobsize == 32u && r[5].nkeys == 5u, "rule5 shape");
    check(r[5].keys[0] == ntasi_sio_key_encode("SSPI"), "rule5 key0 SSPI");
    check(r[5].keys[1] == ntasi_sio_key_encode("SUAR"), "rule5 key1 SUAR");
    check(r[5].keys[2] == ntasi_sio_key_encode("SAUD"), "rule5 key2 SAUD");
    check(r[5].keys[3] == ntasi_sio_key_encode("ADMA"), "rule5 key3 ADMA");
    check(r[5].keys[4] == ntasi_sio_key_encode("AAUD"), "rule5 key4 AAUD");

    check(strcmp(r[6].prop, "device-type") == 0, "rule6 prop");
    check(r[6].fw_param == NTASI_SIO_PARAM_DEVICE_TYPE, "rule6 fw_param");
    check(r[6].keyed && r[6].blobsize == 8u && r[6].nkeys == 8u, "rule6 shape");
    check(r[6].keys[7] == ntasi_sio_key_encode("dAPD"), "rule6 key7 dAPD");
}

/* -- key lookup / keyed-blob validation ----------------------------------- */

static void test_key_lookup_and_validation(void)
{
    const struct ntasi_sio_copy_rule *dmashim = &ntasi_sio_copy_rules[5];
    const struct ntasi_sio_copy_rule *map_range = &ntasi_sio_copy_rules[4];
    const struct ntasi_sio_copy_rule *unk_000b = &ntasi_sio_copy_rules[1];
    uint32_t idx;

    check(ntasi_sio_key_lookup(dmashim->keys, dmashim->nkeys, ntasi_sio_key_encode("SUAR"), &idx) &&
              idx == 1,
          "lookup SUAR -> slot 1");
    check(!ntasi_sio_key_lookup(dmashim->keys, dmashim->nkeys, ntasi_sio_key_encode("XXXX"), &idx),
          "lookup unknown key fails");

    check(ntasi_sio_keyed_slot(map_range, ntasi_sio_key_encode("MISC"), &idx) == NTASI_SIO_OK &&
              idx == 3,
          "keyed_slot MISC -> 3");
    check(ntasi_sio_keyed_slot(dmashim, ntasi_sio_key_encode("ADMA"), &idx) == NTASI_SIO_OK &&
              idx == 3,
          "keyed_slot ADMA -> 3");
    check(ntasi_sio_keyed_slot(dmashim, ntasi_sio_key_encode("ZZZZ"), &idx) ==
              NTASI_SIO_ERR_UNKNOWN_KEY,
          "keyed_slot unknown key rejected");
    /* A non-keyed rule has no key catalog to search. */
    check(ntasi_sio_keyed_slot(unk_000b, ntasi_sio_key_encode("MISC"), &idx) ==
              NTASI_SIO_ERR_ARGUMENT,
          "keyed_slot on non-keyed rule rejected");
    /* Faithful quirk: map-range's key catalog literally contains SPACER
     * (0xffffffff) three times (sio.c:117); find_key_index()'s linear scan
     * (sio.c:136-146) would match a literal SPACER needle at the first such
     * slot. No real ADT data supplies that key, but the ported algorithm
     * doesn't special-case it. */
    check(ntasi_sio_keyed_slot(map_range, NTASI_SIO_KEY_SPACER, &idx) == NTASI_SIO_OK && idx == 0,
          "keyed_slot SPACER matches first spacer slot");

    /* sio.c:193-197 length validation: len % (blobsize + 4) == 0. Each ADT
     * record is (4-byte key + blobsize bytes), so a full map-range table
     * (nkeys=4 records) is 4 * (16 + 4) = 80 bytes -- not nkeys*blobsize
     * (that is the *destination* blob size, with the key prefixes dropped;
     * see ntasi_sio_copy_rule_dest_size()). */
    check(ntasi_sio_keyed_len_valid(4u * (16u + 4u), 16u), "map-range full-table length valid");
    check(ntasi_sio_keyed_len_valid(20u, 16u), "map-range one record valid");
    check(!ntasi_sio_keyed_len_valid(21u, 16u), "map-range off-by-one length rejected");
    check(ntasi_sio_keyed_record_count(20u, 16u) == 1u, "one 20-byte record at blobsize 16");
    check(ntasi_sio_keyed_record_count(5u * 36u, 32u) == 5u, "five dmashim records");
    check(ntasi_sio_keyed_record_count(21u, 16u) == 0u, "invalid length has no records");
    check(!ntasi_sio_keyed_len_valid(0u, UINT32_MAX), "record-size overflow rejected");
    check(ntasi_sio_keyed_record_count(0u, UINT32_MAX) == 0u,
          "record-size overflow has no records");

    check(ntasi_sio_keyed_len_valid(8u * (8u + 4u), 8u), "device-type full-table length valid");
    check(!ntasi_sio_keyed_len_valid(8u * (8u + 4u) + 1u, 8u), "device-type off-by-one rejected");
}

/* -- destination blob size --------------------------------------------- */

static void test_copy_rule_dest_size(void)
{
    uint32_t size;

    check(!ntasi_sio_copy_rule_dest_size(&ntasi_sio_copy_rules[0], &size),
          "tunables size unknown without ADT data");

    check(ntasi_sio_copy_rule_dest_size(&ntasi_sio_copy_rules[1], &size) && size == 0x1b80u,
          "unk_000b dest size");
    check(ntasi_sio_copy_rule_dest_size(&ntasi_sio_copy_rules[2], &size) && size == 0x1e000u,
          "panic_buffer dest size");
    check(ntasi_sio_copy_rule_dest_size(&ntasi_sio_copy_rules[3], &size) && size == 0x4000u,
          "unk_030d dest size");
    check(ntasi_sio_copy_rule_dest_size(&ntasi_sio_copy_rules[4], &size) && size == 4u * 16u,
          "map-range dest size = nkeys * blobsize");
    check(ntasi_sio_copy_rule_dest_size(&ntasi_sio_copy_rules[5], &size) && size == 5u * 32u,
          "dmashim dest size = nkeys * blobsize");
    check(ntasi_sio_copy_rule_dest_size(&ntasi_sio_copy_rules[6], &size) && size == 8u * 8u,
          "device-type dest size = nkeys * blobsize");
}

/* -- fwparam pair encode/decode, sio.c:53-73 ------------------------------ */

static void test_fwparam_encode_decode(void)
{
    struct ntasi_sio_fwparam pair[2];

    /* Worked value: placing the unk_000b blob at iova 0x30000 (see the
     * placement worked example below). */
    check(ntasi_sio_fwparam_encode(NTASI_SIO_PARAM_UNK_000B, 0x30000ull, 0x1b80ull, pair) ==
              NTASI_SIO_OK,
          "encode unk_000b pair");
    check(pair[0].key == NTASI_SIO_PARAM_UNK_000B, "pair addr key");
    check(pair[0].value == 0x30u, "pair addr value = iova >> 12");
    check(pair[1].key == NTASI_SIO_PARAM_UNK_000B + 1, "pair size key = fw_param + 1");
    check(pair[1].value == 0x1b80u, "pair size value");

    uint32_t fw_param;
    uint64_t iova, size;
    check(ntasi_sio_fwparam_decode(pair, &fw_param, &iova, &size) == NTASI_SIO_OK, "decode ok");
    check(fw_param == NTASI_SIO_PARAM_UNK_000B, "decoded fw_param");
    checku64(iova, 0x30000ull, "decoded iova");
    checku64(size, 0x1b80ull, "decoded size");

    /* Second worked value: the dmashim blob at iova 0x59000, size 0xa0
     * (from the placement worked example). */
    check(ntasi_sio_fwparam_encode(NTASI_SIO_PARAM_DMASHIM_DATA, 0x59000ull, 0xa0ull, pair) ==
              NTASI_SIO_OK,
          "encode dmashim pair");
    check(pair[0].key == 0x0022u && pair[0].value == 0x59u, "dmashim addr pair");
    check(pair[1].key == 0x0023u && pair[1].value == 0xa0u, "dmashim size pair");

    /* Reject rather than truncate (sio.c silently truncates both fields). */
    check(ntasi_sio_fwparam_encode(0xFFFFFFFFu, 0x30000ull, 0x1000ull, pair) ==
              NTASI_SIO_ERR_RANGE,
          "reject fw_param overflow");
    check(ntasi_sio_fwparam_encode(NTASI_SIO_PARAM_TUNABLES, ((uint64_t)0x100000000ull << 12), 0,
                                   pair) == NTASI_SIO_ERR_RANGE,
          "reject iova page overflow");
    check(ntasi_sio_fwparam_encode(NTASI_SIO_PARAM_TUNABLES, 0x30000ull, 0x100000000ull, pair) ==
              NTASI_SIO_ERR_RANGE,
          "reject size overflow");
    check(ntasi_sio_fwparam_encode(NTASI_SIO_PARAM_TUNABLES, 0x30000ull, 0x1000ull, NULL) ==
              NTASI_SIO_ERR_ARGUMENT,
          "reject null out");

    /* Decode rejects a pair whose keys are not consecutive. */
    struct ntasi_sio_fwparam bad[2] = {{.key = 0x001a, .value = 1}, {.key = 0x001c, .value = 2}};
    check(ntasi_sio_fwparam_decode(bad, &fw_param, &iova, &size) == NTASI_SIO_ERR_ARGUMENT,
          "decode rejects non-consecutive keys");
}

static void test_fwparams_has_room(void)
{
    /* sio.c:55: reject iff num_fwparams + 1 >= MAX_FWPARAMS(16). */
    check(ntasi_sio_fwparams_has_room(0), "0 params has room");
    check(ntasi_sio_fwparams_has_room(14), "14 params has room (fills to 16)");
    check(!ntasi_sio_fwparams_has_room(15), "15 params has no room (would reach 17)");
    check(!ntasi_sio_fwparams_has_room(16), "16 params has no room");
    check(!ntasi_sio_fwparams_has_room(-1), "negative rejected");
}

/*
 * -- firmware-data placement, sio.c:16-51 ---------------------------------
 *
 * Worked example: place the six fixed-size copy_rules[] blobs (every rule
 * except "asio-ascwrap-tunables", whose size is ADT-length-dependent) in
 * their real sio.c order, starting from an empty mapping table. Every
 * blobsize/nkeys value below is a literal from sio.c's copy_rules[] table.
 */
static void test_place_fwdata_worked_example(void)
{
    struct ntasi_sio_mapping mappings[NTASI_SIO_MAX_FWDATA];
    int n = 0;
    struct ntasi_sio_place_result res;

    /* unk_000b: 0x1b80 bytes -> first mapping, no merge possible yet. */
    check(ntasi_sio_place_fwdata(mappings, &n, NTASI_SIO_IOVA_BASE_DEFAULT, 0x1b80ull, &res) ==
              NTASI_SIO_OK,
          "place unk_000b");
    check(!res.merged, "unk_000b not merged");
    checku64(res.blob_iova, 0x30000ull, "unk_000b blob iova");
    check(n == 1, "unk_000b opens mapping 0");
    checku64(mappings[0].iova, 0x30000ull, "mapping0 iova");
    checku64(mappings[0].size, 0x2000ull, "mapping0 size (4K-aligned 0x1b80)");

    /* panic_buffer: 0x1e000 bytes -> mapping0's 16K-aligned slack (0x4000 -
     * 0x2000 = 0x2000) can't fit it -> new mapping. */
    check(ntasi_sio_place_fwdata(mappings, &n, NTASI_SIO_IOVA_BASE_DEFAULT, 0x1e000ull, &res) ==
              NTASI_SIO_OK,
          "place panic_buffer");
    check(!res.merged, "panic_buffer not merged");
    checku64(res.blob_iova, 0x34000ull, "panic_buffer blob iova");
    check(n == 2, "panic_buffer opens mapping 1");
    checku64(mappings[1].iova, 0x34000ull, "mapping1 iova");
    checku64(mappings[1].size, 0x1e000ull, "mapping1 size (already 4K-aligned)");

    /* unk_030d: 0x4000 bytes -> mapping1's slack (0x20000 - 0x1e000 =
     * 0x2000) can't fit it -> new mapping. */
    check(ntasi_sio_place_fwdata(mappings, &n, NTASI_SIO_IOVA_BASE_DEFAULT, 0x4000ull, &res) ==
              NTASI_SIO_OK,
          "place unk_030d");
    check(!res.merged, "unk_030d not merged");
    checku64(res.blob_iova, 0x54000ull, "unk_030d blob iova");
    check(n == 3, "unk_030d opens mapping 2");
    checku64(mappings[2].iova, 0x54000ull, "mapping2 iova");
    checku64(mappings[2].size, 0x4000ull, "mapping2 size");

    /* map-range: nkeys(4) * blobsize(16) = 64 bytes -> mapping2 is exactly
     * 16K-aligned already (zero slack) -> new mapping. */
    check(ntasi_sio_place_fwdata(mappings, &n, NTASI_SIO_IOVA_BASE_DEFAULT, 4ull * 16ull, &res) ==
              NTASI_SIO_OK,
          "place map-range");
    check(!res.merged, "map-range not merged (mapping2 has zero 16K slack)");
    checku64(res.blob_iova, 0x58000ull, "map-range blob iova");
    check(n == 4, "map-range opens mapping 3");
    checku64(mappings[3].iova, 0x58000ull, "mapping3 iova");
    checku64(mappings[3].size, 0x1000ull, "mapping3 size (4K-aligned 64 bytes)");

    /* dmashim: nkeys(5) * blobsize(32) = 160 bytes -> mapping3's 16K slack
     * (0x4000 - 0x1000 = 0x3000) fits it -> merges. */
    check(ntasi_sio_place_fwdata(mappings, &n, NTASI_SIO_IOVA_BASE_DEFAULT, 5ull * 32ull, &res) ==
              NTASI_SIO_OK,
          "place dmashim");
    check(res.merged, "dmashim merges into mapping3");
    checku64(res.blob_iova, 0x59000ull, "dmashim blob iova");
    check(n == 4, "dmashim does not open a new mapping");
    checku64(mappings[3].size, 0x2000ull, "mapping3 size after dmashim merge");

    /* device-type: nkeys(8) * blobsize(8) = 64 bytes -> mapping3 still has
     * slack (0x4000 - 0x2000 = 0x2000) -> merges again. */
    check(ntasi_sio_place_fwdata(mappings, &n, NTASI_SIO_IOVA_BASE_DEFAULT, 8ull * 8ull, &res) ==
              NTASI_SIO_OK,
          "place device-type");
    check(res.merged, "device-type merges into mapping3");
    checku64(res.blob_iova, 0x5a000ull, "device-type blob iova");
    check(n == 4, "device-type does not open a new mapping");
    checku64(mappings[3].size, 0x3000ull, "mapping3 size after device-type merge");

    /* Final layout uses only 4 of the 6 available mappings. */
    check(n == 4, "4 mappings used, within MAX_FWDATA(6)");

    /* mapping_fixup(): 16-KiB-align every mapping's size (sio.c:45-51). */
    ntasi_sio_mapping_fixup(mappings, n);
    checku64(mappings[0].size, 0x4000ull, "mapping0 fixed-up size");
    checku64(mappings[1].size, 0x20000ull, "mapping1 fixed-up size");
    checku64(mappings[2].size, 0x4000ull, "mapping2 fixed-up size");
    checku64(mappings[3].size, 0x4000ull, "mapping3 fixed-up size");
}

/*
 * Capacity edge case, sio.c:18-19: the MAX_FWDATA check runs *before* the
 * merge decision, so it rejects even a call that would only have merged
 * into slack in the last existing mapping.
 */
static void test_place_fwdata_capacity(void)
{
    struct ntasi_sio_mapping mappings[NTASI_SIO_MAX_FWDATA];
    int n = 0;
    struct ntasi_sio_place_result res;

    /* Five non-mergeable 16-KiB mappings (each exactly SZ_16K, so no slack
     * remains for the next one to merge into). */
    for (int i = 0; i < 5; i++)
        check(ntasi_sio_place_fwdata(mappings, &n, NTASI_SIO_IOVA_BASE_DEFAULT,
                                     NTASI_SIO_ALIGN_16K, &res) == NTASI_SIO_OK,
              "fill mapping");
    check(n == 5, "5 mappings placed");

    /* Sixth: a small blob that leaves slack behind in mapping[5]. */
    check(ntasi_sio_place_fwdata(mappings, &n, NTASI_SIO_IOVA_BASE_DEFAULT, 0x1000ull, &res) ==
              NTASI_SIO_OK,
          "place 6th mapping");
    check(n == 6, "6 mappings placed (== MAX_FWDATA)");
    checku64(mappings[5].size, 0x1000ull, "mapping5 has slack (0x3000 free within 16K)");

    /* A 7th call, even one small enough to merge into mapping[5]'s slack,
     * is rejected: sio.c checks num_fwdata >= MAX_FWDATA first. */
    check(ntasi_sio_place_fwdata(mappings, &n, NTASI_SIO_IOVA_BASE_DEFAULT, 0x100ull, &res) ==
              NTASI_SIO_ERR_CAPACITY,
          "7th call rejected even though it would have merged");
    check(n == 6, "mapping count unchanged after rejection");
}

static void test_place_fwdata_rejects(void)
{
    struct ntasi_sio_mapping mappings[NTASI_SIO_MAX_FWDATA];
    struct ntasi_sio_place_result res;
    int n = 0;

    check(ntasi_sio_place_fwdata(NULL, &n, 0, 0x1000, &res) == NTASI_SIO_ERR_ARGUMENT,
          "reject null mappings");
    check(ntasi_sio_place_fwdata(mappings, NULL, 0, 0x1000, &res) == NTASI_SIO_ERR_ARGUMENT,
          "reject null num_mappings");
    check(ntasi_sio_place_fwdata(mappings, &n, 0, 0x1000, NULL) == NTASI_SIO_ERR_ARGUMENT,
          "reject null out");
    n = -1;
    check(ntasi_sio_place_fwdata(mappings, &n, 0, 0x1000, &res) == NTASI_SIO_ERR_ARGUMENT,
          "reject negative num_mappings");
}

static void test_mapping_fixup_boundaries(void)
{
    struct ntasi_sio_mapping m[3] = {
        {.iova = 0, .size = 1},
        {.iova = 0, .size = 0x4000},
        {.iova = 0, .size = 0x4001},
    };
    ntasi_sio_mapping_fixup(m, 3);
    checku64(m[0].size, 0x4000ull, "1 byte rounds up to 16K");
    checku64(m[1].size, 0x4000ull, "exactly 16K stays 16K");
    checku64(m[2].size, 0x8000ull, "16K + 1 rounds up to 32K");

    /* NULL is a no-op, not a crash. */
    ntasi_sio_mapping_fixup(NULL, 3);
}

int main(void)
{
    test_constants();
    test_key_codec();
    test_copy_rules_table();
    test_key_lookup_and_validation();
    test_copy_rule_dest_size();
    test_fwparam_encode_decode();
    test_fwparams_has_room();
    test_place_fwdata_worked_example();
    test_place_fwdata_capacity();
    test_place_fwdata_rejects();
    test_mapping_fixup_boundaries();
    printf("apple-sio: firmware-parameter/placement contract passed\n");
    return 0;
}
