/* SPDX-License-Identifier: MIT */
/*
 * Host tests for the ONE reconciled DART client contract
 * (drivers/AppleBcmCommon/AppleDartClientAbi.h) and for the client page-table
 * write path (AppleDartClientTableCore.h) that the provider drives.
 *
 * These two modules are the whole of what the DART reconciliation added that
 * can be tested without hardware, and they are the parts a mistake in would be
 * silent: a request validator that lets a malformed field through, or a PTE
 * writer that puts the right physical address in the wrong L2 slot, produces a
 * device that DMAs somewhere plausible-looking instead of failing.
 *
 * Where a value is load-bearing the test RE-DERIVES it arithmetically instead
 * of comparing two constants from the same header to each other, which would
 * only prove the header is self-consistent.
 */

#include "../../AppleBcmCommon/AppleDartClientAbi.h"
#include "../AppleDartClientTableCore.h"
#include "../AppleDartWirelessCore.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int failures;

#define CHECK(condition, message)                                             \
    do {                                                                      \
        if (!(condition)) {                                                   \
            printf("FAIL %s:%d %s\n", __FILE__, __LINE__, (message));         \
            failures++;                                                       \
        }                                                                     \
    } while (0)

/* ==========================================================================
 * Wire ABI
 * ========================================================================== */

static void
TestAbiLayout(void)
{
    struct ntasi_dart_client_request request;
    struct ntasi_dart_client_reply reply;

    /*
     * Byte offsets, checked individually. The struct's total size is already
     * pinned by a _Static_assert in the header, but a total size can stay right
     * while two fields swap places -- which is exactly the "verify struct
     * offsets, not headers" failure this project keeps hitting. So each field's
     * offset is asserted on its own.
     */
    CHECK(offsetof(struct ntasi_dart_client_request, header) == 0,
          "request header at 0");
    CHECK(offsetof(struct ntasi_dart_client_request, token) == 8,
          "request token at 8");
    CHECK(offsetof(struct ntasi_dart_client_request, rid) == 16,
          "request rid at 16");
    CHECK(offsetof(struct ntasi_dart_client_request, sid) == 20,
          "request sid at 20");
    CHECK(offsetof(struct ntasi_dart_client_request, physical_address) == 24,
          "request physical_address at 24");
    CHECK(offsetof(struct ntasi_dart_client_request, iova) == 32,
          "request iova at 32");
    CHECK(offsetof(struct ntasi_dart_client_request, length) == 40,
          "request length at 40");
    CHECK(offsetof(struct ntasi_dart_client_request, flags) == 48,
          "request flags at 48");

    CHECK(offsetof(struct ntasi_dart_client_reply, core_status) == 8,
          "reply core_status at 8");
    CHECK(offsetof(struct ntasi_dart_client_reply, token) == 16,
          "reply token at 16");
    CHECK(offsetof(struct ntasi_dart_client_reply, iova) == 24,
          "reply iova at 24");
    CHECK(offsetof(struct ntasi_dart_client_reply, partition_base) == 40,
          "reply partition_base at 40");
    CHECK(offsetof(struct ntasi_dart_client_reply, page_shift) == 64,
          "reply page_shift at 64");

    /* request_init leaves a message that validates, for every opcode that
     * needs no further fields. */
    ntasi_dart_client_request_init(&request,
                                   NTASI_DART_CLIENT_OP_QUERY_PROVIDER);
    CHECK(request.header.abi_version == NTASI_DART_CLIENT_ABI_VERSION,
          "init sets the ABI version");
    CHECK(request.header.size == sizeof(request), "init sets the size");
    CHECK(ntasi_dart_client_validate_request(&request, sizeof(request)) ==
              NTASI_DART_CLIENT_OK,
          "an initialized QUERY_PROVIDER request validates");

    memset(&reply, 0, sizeof(reply));
    CHECK(ntasi_dart_client_validate_reply(&reply, sizeof(reply),
                                           NTASI_DART_CLIENT_OP_MAP) ==
              NTASI_DART_CLIENT_ERR_ABI_VERSION,
          "an all-zero reply is refused on the version, not accepted");
}

static void
TestRequestValidation(void)
{
    struct ntasi_dart_client_request request;

    /* Version drift must be a specific, loud rejection. */
    ntasi_dart_client_request_init(&request, NTASI_DART_CLIENT_OP_ACQUIRE);
    request.header.abi_version = NTASI_DART_CLIENT_ABI_VERSION + 1u;
    CHECK(ntasi_dart_client_validate_request(&request, sizeof(request)) ==
              NTASI_DART_CLIENT_ERR_ABI_VERSION,
          "a future ABI version is rejected as a version error");

    /* A truncated buffer must never be read past its end. */
    ntasi_dart_client_request_init(&request, NTASI_DART_CLIENT_OP_ACQUIRE);
    CHECK(ntasi_dart_client_validate_request(&request, sizeof(request) - 1) ==
              NTASI_DART_CLIENT_ERR_SIZE,
          "a short buffer is rejected on size");
    /* ...and an over-long one, since the header's own claim must agree. */
    CHECK(ntasi_dart_client_validate_request(&request, sizeof(request) + 8) ==
              NTASI_DART_CLIENT_ERR_SIZE,
          "an over-long buffer is rejected on size");

    CHECK(ntasi_dart_client_validate_request(NULL, sizeof(request)) ==
              NTASI_DART_CLIENT_ERR_SIZE,
          "a NULL request is rejected");

    /* Unknown opcodes, including 0. */
    ntasi_dart_client_request_init(&request, 0);
    CHECK(ntasi_dart_client_validate_request(&request, sizeof(request)) ==
              NTASI_DART_CLIENT_ERR_OPCODE,
          "opcode 0 is rejected");
    ntasi_dart_client_request_init(&request, NTASI_DART_CLIENT_OP_MAX + 1u);
    CHECK(ntasi_dart_client_validate_request(&request, sizeof(request)) ==
              NTASI_DART_CLIENT_ERR_OPCODE,
          "an out-of-range opcode is rejected");

    /* Reserved fields must actually be enforced, per opcode. A QUERY_PROVIDER
     * carrying a token is a caller that has misunderstood the protocol, and
     * accepting it would hide that. */
    ntasi_dart_client_request_init(&request,
                                   NTASI_DART_CLIENT_OP_QUERY_PROVIDER);
    request.token = 1;
    CHECK(ntasi_dart_client_validate_request(&request, sizeof(request)) ==
              NTASI_DART_CLIENT_ERR_RESERVED_FIELD,
          "QUERY_PROVIDER with a token is rejected");

    ntasi_dart_client_request_init(&request, NTASI_DART_CLIENT_OP_ACQUIRE);
    request.reserved1 = 1;
    CHECK(ntasi_dart_client_validate_request(&request, sizeof(request)) ==
              NTASI_DART_CLIENT_ERR_RESERVED_FIELD,
          "a nonzero trailing reserved field is rejected");

    /* RELEASE/STATS need a token. */
    ntasi_dart_client_request_init(&request, NTASI_DART_CLIENT_OP_RELEASE);
    CHECK(ntasi_dart_client_validate_request(&request, sizeof(request)) ==
              NTASI_DART_CLIENT_ERR_RESERVED_FIELD,
          "RELEASE without a token is rejected");

    /* ---- MAP ---- */
    ntasi_dart_client_request_init(&request, NTASI_DART_CLIENT_OP_MAP);
    request.token = 0x1234;
    request.physical_address = 0x103FFFF0000ull; /* the real reservation base */
    request.length = NTASI_DART_CLIENT_PAGE_SIZE;
    CHECK(ntasi_dart_client_validate_request(&request, sizeof(request)) ==
              NTASI_DART_CLIENT_OK,
          "a well-formed single-page MAP validates");

    /* Zero length. */
    request.length = 0;
    CHECK(ntasi_dart_client_validate_request(&request, sizeof(request)) ==
              NTASI_DART_CLIENT_ERR_LENGTH,
          "a zero-length MAP is rejected");

    /* Sub-granule length and unaligned physical address must both be refused:
     * the DART has no sub-16-KiB mapping granularity, so accepting either
     * would silently map more (or less) than the caller asked for. */
    request.length = 4096;
    CHECK(ntasi_dart_client_validate_request(&request, sizeof(request)) ==
              NTASI_DART_CLIENT_ERR_ALIGN,
          "a 4 KiB MAP length is rejected (16 KiB granule)");
    request.length = NTASI_DART_CLIENT_PAGE_SIZE;
    request.physical_address = 0x103FFFF0000ull + 4096;
    CHECK(ntasi_dart_client_validate_request(&request, sizeof(request)) ==
              NTASI_DART_CLIENT_ERR_ALIGN,
          "a 4 KiB-aligned physical address is rejected");

    /*
     * The 42-bit PA ceiling. This is the check that distinguishes the Linux
     * value (GENMASK(37,10) with shift 4 => physical bit 41 is the top) from
     * m1n1's over-wide GENMASK(39,10), and it is the only thing standing
     * between an out-of-range physical address and a silently truncated PTE.
     */
    CHECK(NTASI_DART_CLIENT_PA_LIMIT == (1ull << 42),
          "the PA limit is 2^42");
    request.physical_address = NTASI_DART_CLIENT_PA_LIMIT;
    request.length = NTASI_DART_CLIENT_PAGE_SIZE;
    CHECK(ntasi_dart_client_validate_request(&request, sizeof(request)) ==
              NTASI_DART_CLIENT_ERR_PA_WIDTH,
          "a physical address at exactly 2^42 is rejected");
    /* The last legal page must still be accepted -- an off-by-one the other
     * way would refuse real memory. */
    request.physical_address =
        NTASI_DART_CLIENT_PA_LIMIT - NTASI_DART_CLIENT_PAGE_SIZE;
    CHECK(ntasi_dart_client_validate_request(&request, sizeof(request)) ==
              NTASI_DART_CLIENT_OK,
          "the last page below 2^42 is accepted");
    /* A range that starts in bounds but ends out of bounds must be rejected,
     * and the check must not itself overflow. */
    request.physical_address =
        NTASI_DART_CLIENT_PA_LIMIT - NTASI_DART_CLIENT_PAGE_SIZE;
    request.length = NTASI_DART_CLIENT_PAGE_SIZE * 2;
    CHECK(ntasi_dart_client_validate_request(&request, sizeof(request)) ==
              NTASI_DART_CLIENT_ERR_PA_WIDTH,
          "a range crossing 2^42 is rejected");

    /* Unknown permission flags are refused rather than silently granting RW. */
    ntasi_dart_client_request_init(&request, NTASI_DART_CLIENT_OP_MAP);
    request.token = 1;
    request.physical_address = 0x40000000ull;
    request.length = NTASI_DART_CLIENT_PAGE_SIZE;
    request.flags = 0x80000000u;
    CHECK(ntasi_dart_client_validate_request(&request, sizeof(request)) ==
              NTASI_DART_CLIENT_ERR_FLAGS,
          "an unrecognized map flag is rejected");
    request.flags = NTASI_DART_CLIENT_MAP_FLAG_NO_WRITE;
    CHECK(ntasi_dart_client_validate_request(&request, sizeof(request)) ==
              NTASI_DART_CLIENT_OK,
          "NO_WRITE is a recognized map flag");

    /* ---- UNMAP ---- */
    ntasi_dart_client_request_init(&request, NTASI_DART_CLIENT_OP_UNMAP);
    request.token = 1;
    request.iova = NTASI_DART_CLIENT_TABLE_IOVA_BASE;
    request.length = NTASI_DART_CLIENT_PAGE_SIZE;
    CHECK(ntasi_dart_client_validate_request(&request, sizeof(request)) ==
              NTASI_DART_CLIENT_OK,
          "a well-formed UNMAP validates");
    request.physical_address = 0x40000000ull;
    CHECK(ntasi_dart_client_validate_request(&request, sizeof(request)) ==
              NTASI_DART_CLIENT_ERR_RESERVED_FIELD,
          "UNMAP carrying a physical address is rejected");
}

/*
 * The client-side reply check. A provider bug or a forged reply must not get an
 * out-of-partition IOVA programmed into a device just because the call
 * "succeeded" -- both radios share SID 1, so an out-of-partition IOVA is
 * potentially the OTHER function's memory.
 */
static void
TestMapReplyValidation(void)
{
    struct ntasi_dart_client_reply reply;
    /* Bluetooth's usable window, as the provider reports it. */
    const uint64_t base = 0x21804000ull;
    const uint64_t length = 0x7f8000ull;

    memset(&reply, 0, sizeof(reply));
    reply.header.abi_version = NTASI_DART_CLIENT_ABI_VERSION;
    reply.header.size = (uint16_t)sizeof(reply);
    reply.header.opcode = NTASI_DART_CLIENT_OP_MAP;
    reply.core_status = NTASI_DART_CLIENT_OK;
    reply.iova = base;
    reply.length = NTASI_DART_CLIENT_PAGE_SIZE;

    CHECK(ntasi_dart_client_validate_map_reply(
              &reply, sizeof(reply), NTASI_DART_CLIENT_PAGE_SIZE, base,
              length) == NTASI_DART_CLIENT_OK,
          "an in-partition MAP reply is accepted");

    /* A length that does not match what was asked for. */
    CHECK(ntasi_dart_client_validate_map_reply(
              &reply, sizeof(reply), NTASI_DART_CLIENT_PAGE_SIZE * 2, base,
              length) == NTASI_DART_CLIENT_ERR_LENGTH,
          "a MAP reply whose length differs from the request is rejected");

    /* Below the partition -- i.e. inside the Wi-Fi function's window. */
    reply.iova = base - NTASI_DART_CLIENT_PAGE_SIZE;
    CHECK(ntasi_dart_client_validate_map_reply(
              &reply, sizeof(reply), NTASI_DART_CLIENT_PAGE_SIZE, base,
              length) == NTASI_DART_CLIENT_ERR_PARTITION,
          "an IOVA below the partition is rejected");

    /* Exactly at the end, and one page past it. */
    reply.iova = base + length - NTASI_DART_CLIENT_PAGE_SIZE;
    CHECK(ntasi_dart_client_validate_map_reply(
              &reply, sizeof(reply), NTASI_DART_CLIENT_PAGE_SIZE, base,
              length) == NTASI_DART_CLIENT_OK,
          "the last page of the partition is accepted");
    reply.iova = base + length;
    CHECK(ntasi_dart_client_validate_map_reply(
              &reply, sizeof(reply), NTASI_DART_CLIENT_PAGE_SIZE, base,
              length) == NTASI_DART_CLIENT_ERR_PARTITION,
          "an IOVA one page past the partition is rejected");

    /* A range that starts inside but runs off the end. */
    reply.iova = base + length - NTASI_DART_CLIENT_PAGE_SIZE;
    reply.length = NTASI_DART_CLIENT_PAGE_SIZE * 2;
    CHECK(ntasi_dart_client_validate_map_reply(
              &reply, sizeof(reply), NTASI_DART_CLIENT_PAGE_SIZE * 2, base,
              length) == NTASI_DART_CLIENT_ERR_PARTITION,
          "a range overrunning the partition end is rejected");

    /* A client that never learned its partition must refuse rather than
     * accept an unvalidatable IOVA. */
    reply.iova = base;
    reply.length = NTASI_DART_CLIENT_PAGE_SIZE;
    CHECK(ntasi_dart_client_validate_map_reply(
              &reply, sizeof(reply), NTASI_DART_CLIENT_PAGE_SIZE, base, 0) ==
              NTASI_DART_CLIENT_ERR_PARTITION,
          "a zero-length partition makes every MAP reply unvalidatable");

    /* A refusal must be passed through, not masked by the structural checks. */
    reply.core_status = NTASI_DART_CLIENT_ERR_NOT_READY;
    CHECK(ntasi_dart_client_validate_map_reply(
              &reply, sizeof(reply), NTASI_DART_CLIENT_PAGE_SIZE, base,
              length) == NTASI_DART_CLIENT_ERR_NOT_READY,
          "the provider's own refusal reason is returned unchanged");

    /* Every status code must have distinct, non-empty text: an operator reading
     * a log needs the reason, and a missing case would silently degrade to
     * "unrecognized status". */
    CHECK(strcmp(ntasi_dart_client_status_text(NTASI_DART_CLIENT_OK), "ok") == 0,
          "OK has text");
    CHECK(strstr(ntasi_dart_client_status_text(NTASI_DART_CLIENT_ERR_PA_WIDTH),
                 "42") != NULL,
          "the PA-width message names the 42-bit limit");
    CHECK(strcmp(ntasi_dart_client_status_text(-44),
                 "provider core: stale client token") == 0,
          "provider-core codes pass through to text");
}

/* ==========================================================================
 * Client page table
 * ========================================================================== */

/*
 * Re-derive the single-L2 geometry from first principles instead of trusting
 * the header's own constants. If the wireless window or the granule ever
 * changes, this is what notices.
 */
static void
TestClientTableGeometry(void)
{
    const uint64_t granule = 16u * 1024u;
    const uint64_t entries = 2048u;

    CHECK(NTASI_DART_CLIENT_PAGE_SIZE == granule, "granule is 16 KiB");
    CHECK(NTASI_DART_CLIENT_TABLE_ENTRIES == entries, "an L2 has 2048 entries");
    CHECK(entries * granule == 32u * 1024u * 1024u,
          "one L2 spans exactly 32 MiB");
    CHECK(NTASI_DART_CLIENT_TABLE_IOVA_LENGTH == entries * granule,
          "the client window is exactly one L2's worth");

    /* The L1 index is a consequence of the base, not an independent fact:
     * iova >> (14 + 11) == iova >> 25. */
    CHECK((NTASI_DART_CLIENT_TABLE_IOVA_BASE >> 25) ==
              NTASI_DART_CLIENT_TABLE_L1_INDEX,
          "L1 index is iova_base >> 25");
    CHECK(NTASI_DART_CLIENT_TABLE_L1_INDEX == 16u,
          "0x20000000 >> 25 is 16");
    /* The last byte of the window must live under the same L1 entry. */
    CHECK(((NTASI_DART_CLIENT_TABLE_IOVA_BASE +
            NTASI_DART_CLIENT_TABLE_IOVA_LENGTH - 1u) >> 25) ==
              NTASI_DART_CLIENT_TABLE_L1_INDEX,
          "the whole window is under one L1 entry");
    /* And must not collide with m1n1's MSI entry at L1[127]. */
    CHECK(NTASI_DART_CLIENT_TABLE_L1_INDEX != 127u,
          "the client L1 index does not collide with the MSI entry");

    /* The two wireless partitions must exactly tile the window. */
    CHECK(NTASI_DART_WIRELESS_WIFI_BASE == NTASI_DART_CLIENT_TABLE_IOVA_BASE,
          "Wi-Fi starts at the window base");
    CHECK(NTASI_DART_WIRELESS_WIFI_BASE + NTASI_DART_WIRELESS_WIFI_LENGTH ==
              NTASI_DART_WIRELESS_BLUETOOTH_BASE,
          "the partitions are contiguous");
    CHECK(NTASI_DART_WIRELESS_BLUETOOTH_BASE +
                  NTASI_DART_WIRELESS_BLUETOOTH_LENGTH ==
              NTASI_DART_CLIENT_TABLE_IOVA_BASE +
                  NTASI_DART_CLIENT_TABLE_IOVA_LENGTH,
          "the partitions exactly fill the window");
    /* Both RIDs share one SID: that is the whole reason there is one table. */
    CHECK(NTASI_DART_CLIENT_SID == NTASI_DART_WIRELESS_SID,
          "the shared-ABI SID matches the provider core's");
    CHECK(NTASI_DART_CLIENT_WIFI_RID == NTASI_DART_WIRELESS_WIFI_RID &&
              NTASI_DART_CLIENT_BLUETOOTH_RID ==
                  NTASI_DART_WIRELESS_BLUETOOTH_RID,
          "the shared-ABI RIDs match the provider core's");
}

/*
 * The L1 table descriptor. This pins the deliberate asymmetry documented in
 * AppleDartClientTableCore.h: m1n1's producer writes its L1 entry WITH the
 * subpage-end field (wlan_encode_pte, src/wireless_handoff.c), while Linux's
 * dart_install_table() writes it without. We follow m1n1, because m1n1 owns the
 * live L1 page we are adding an entry to.
 *
 * If this ever silently changed to the Linux form, the page would become
 * self-inconsistent and the difference would be invisible at runtime -- so it
 * is asserted here, including the exact expected bit pattern derived by hand.
 */
static void
TestClientTableL1Entry(void)
{
    /* A plausible client-L2 physical address: the real reservation base plus
     * the ABI's client-L2 offset. */
    const uint64_t l2Physical = 0x103FFFF0000ull + 0x8000ull;
    uint64_t entry = 0;

    CHECK(ntasi_dart_client_table_l1_entry(l2Physical, &entry) ==
              NTASI_DART_CLIENT_TABLE_OK,
          "a 16-KiB-aligned client L2 encodes");

    /*
     * Derive the expected value by hand, exactly as m1n1's wlan_encode_pte
     * does:
     *   FIELD_PREP(SP_END=GENMASK(51,40), 0xfff)
     * | FIELD_PREP(OFFSET=GENMASK(39,10), physical >> 14)
     * | VALID
     */
    {
        uint64_t expected = (0xfffull << 40) |
                            (((l2Physical >> 14) << 10) &
                             (((1ull << 40) - 1) & ~((1ull << 10) - 1))) |
                            1ull;

        CHECK(entry == expected,
              "the L1 descriptor matches m1n1's wlan_encode_pte bit for bit");
        /* Spelled out: the subpage-end field must be present. */
        CHECK(((entry >> 40) & 0xfffull) == 0xfffull,
              "the L1 descriptor carries SP_END=0xfff, matching m1n1");
        CHECK((entry & 1ull) == 1ull, "the L1 descriptor is valid");
    }

    /* Unaligned addresses must be refused, not rounded. */
    CHECK(ntasi_dart_client_table_l1_entry(l2Physical + 4096, &entry) ==
              NTASI_DART_CLIENT_TABLE_ERR_ALIGN,
          "an unaligned client L2 address is rejected");
    CHECK(ntasi_dart_client_table_l1_entry(l2Physical, NULL) ==
              NTASI_DART_CLIENT_TABLE_ERR_ARGUMENT,
          "a NULL output is rejected");
}

static void
TestClientTablePublishRetract(void)
{
    static uint64_t table[NTASI_DART_CLIENT_TABLE_ENTRIES];
    const uint64_t physical = 0x80000000ull;
    /* Start of Bluetooth's partition, one page in past its guard page. */
    const uint64_t iova = 0x21804000ull;
    size_t index = 0;
    uint64_t decoded = 0;

    memset(table, 0, sizeof(table));
    CHECK(ntasi_dart_client_table_is_pristine(table) ==
              NTASI_DART_CLIENT_TABLE_OK,
          "a zeroed table is pristine");
    CHECK(ntasi_dart_client_table_live_entries(table) == 0,
          "a zeroed table has no live entries");

    /* Index arithmetic, re-derived: the slot is (iova - base) / 16 KiB. */
    CHECK(ntasi_dart_client_table_entry_index(iova, &index) ==
              NTASI_DART_CLIENT_TABLE_OK,
          "the IOVA resolves to a slot");
    CHECK(index == (size_t)((iova - NTASI_DART_CLIENT_TABLE_IOVA_BASE) /
                            NTASI_DART_CLIENT_PAGE_SIZE),
          "the slot index is (iova - base) / granule");

    /* Publish four pages and check every one lands where it should, with the
     * right physical address -- decoded back out of the PTE rather than
     * assumed. */
    CHECK(ntasi_dart_client_table_publish(table, iova, physical,
                                          NTASI_DART_CLIENT_PAGE_SIZE * 4,
                                          0) == NTASI_DART_CLIENT_TABLE_OK,
          "a four-page publish succeeds");
    CHECK(ntasi_dart_client_table_live_entries(table) == 4,
          "exactly four entries went live");
    {
        size_t i;

        for (i = 0; i < 4; i++) {
            CHECK(ntasi_dart_pte_decode(&ntasi_dart_params_t8110,
                                        table[index + i], &decoded) ==
                      NTASI_DART_OK,
                  "each published PTE decodes");
            CHECK(decoded == physical + i * NTASI_DART_CLIENT_PAGE_SIZE,
                  "each PTE points at the right physical page");
            /* Leaf PTEs carry the subpage window too; without SP_END=0xfff the
             * device would only be allowed a sub-range of each page. */
            CHECK(((table[index + i] >> 40) & 0xfffull) == 0xfffull,
                  "each leaf PTE allows the whole page (SP_END=0xfff)");
        }
        /* Nothing outside the range was touched. */
        CHECK(table[index - 1] == 0 && table[index + 4] == 0,
              "neighbouring slots were left alone");
    }

    /* Re-publishing a live range must be refused, matching Linux's "We require
     * an unmap first". Silently overwriting would strand the old mapping. */
    CHECK(ntasi_dart_client_table_publish(table, iova, physical,
                                          NTASI_DART_CLIENT_PAGE_SIZE, 0) ==
              NTASI_DART_CLIENT_TABLE_ERR_OCCUPIED,
          "re-publishing a live IOVA is refused");
    /* An overlapping publish must be refused as a whole, changing nothing. */
    CHECK(ntasi_dart_client_table_publish(
              table, iova + NTASI_DART_CLIENT_PAGE_SIZE * 3, physical,
              NTASI_DART_CLIENT_PAGE_SIZE * 4, 0) ==
              NTASI_DART_CLIENT_TABLE_ERR_OCCUPIED,
          "a partially-overlapping publish is refused");
    CHECK(ntasi_dart_client_table_live_entries(table) == 4,
          "the refused overlapping publish changed nothing");

    /* Permission flags reach the PTE. */
    {
        static uint64_t protTable[NTASI_DART_CLIENT_TABLE_ENTRIES];

        memset(protTable, 0, sizeof(protTable));
        CHECK(ntasi_dart_client_table_publish(
                  protTable, iova, physical, NTASI_DART_CLIENT_PAGE_SIZE,
                  1ull << 2) == NTASI_DART_CLIENT_TABLE_OK,
              "a NO_WRITE publish succeeds");
        CHECK((protTable[index] & (1ull << 2)) != 0,
              "the NO_WRITE protection bit reaches the PTE");
    }

    /* Retract. A double retract must be a loud error, not a silent no-op, or
     * the provider's accounting would drift from the table. */
    CHECK(ntasi_dart_client_table_retract(table, iova,
                                          NTASI_DART_CLIENT_PAGE_SIZE * 4) ==
              NTASI_DART_CLIENT_TABLE_OK,
          "retracting the published range succeeds");
    CHECK(ntasi_dart_client_table_is_pristine(table) ==
              NTASI_DART_CLIENT_TABLE_OK,
          "the table is pristine again after retract");
    CHECK(ntasi_dart_client_table_retract(table, iova,
                                          NTASI_DART_CLIENT_PAGE_SIZE * 4) ==
              NTASI_DART_CLIENT_TABLE_ERR_NOT_MAPPED,
          "a double retract is refused");
}

static void
TestClientTableBounds(void)
{
    static uint64_t table[NTASI_DART_CLIENT_TABLE_ENTRIES];
    const uint64_t base = NTASI_DART_CLIENT_TABLE_IOVA_BASE;
    const uint64_t limit = base + NTASI_DART_CLIENT_TABLE_IOVA_LENGTH;
    size_t index = 0;

    memset(table, 0, sizeof(table));

    /* Below and above the window. */
    CHECK(ntasi_dart_client_table_entry_index(
              base - NTASI_DART_CLIENT_PAGE_SIZE, &index) ==
              NTASI_DART_CLIENT_TABLE_ERR_RANGE,
          "an IOVA below the window is out of range");
    CHECK(ntasi_dart_client_table_entry_index(limit, &index) ==
              NTASI_DART_CLIENT_TABLE_ERR_RANGE,
          "an IOVA at the window limit is out of range");
    /* The last valid page is in range. */
    CHECK(ntasi_dart_client_table_entry_index(
              limit - NTASI_DART_CLIENT_PAGE_SIZE, &index) ==
              NTASI_DART_CLIENT_TABLE_OK &&
              index == NTASI_DART_CLIENT_TABLE_ENTRIES - 1,
          "the last page maps to the last slot");

    /* A publish that would run past the end of the single L2 must be refused
     * rather than wrapping into slot 0 -- wrapping would map the device into
     * the other function's window. */
    CHECK(ntasi_dart_client_table_publish(
              table, limit - NTASI_DART_CLIENT_PAGE_SIZE, 0x80000000ull,
              NTASI_DART_CLIENT_PAGE_SIZE * 2, 0) ==
              NTASI_DART_CLIENT_TABLE_ERR_RANGE,
          "a publish running past the last slot is refused, not wrapped");
    CHECK(ntasi_dart_client_table_is_pristine(table) ==
              NTASI_DART_CLIENT_TABLE_OK,
          "the refused out-of-range publish changed nothing");

    /* Unaligned and zero-length requests. */
    CHECK(ntasi_dart_client_table_publish(table, base + 4096, 0x80000000ull,
                                          NTASI_DART_CLIENT_PAGE_SIZE, 0) ==
              NTASI_DART_CLIENT_TABLE_ERR_ALIGN,
          "an unaligned publish IOVA is refused");
    CHECK(ntasi_dart_client_table_publish(table, base, 0x80000000ull, 0, 0) ==
              NTASI_DART_CLIENT_TABLE_ERR_ARGUMENT,
          "a zero-length publish is refused");
    CHECK(ntasi_dart_client_table_publish(NULL, base, 0x80000000ull,
                                          NTASI_DART_CLIENT_PAGE_SIZE, 0) ==
              NTASI_DART_CLIENT_TABLE_ERR_ARGUMENT,
          "a NULL table is refused");

    /* An out-of-PA-range physical address must be refused by the encoder
     * rather than truncated into a valid-looking PTE. */
    CHECK(ntasi_dart_client_table_publish(table, base, 1ull << 45,
                                          NTASI_DART_CLIENT_PAGE_SIZE, 0) ==
              NTASI_DART_CLIENT_TABLE_ERR_RANGE,
          "a physical address beyond the PTE offset field is refused");
    CHECK(ntasi_dart_client_table_is_pristine(table) ==
              NTASI_DART_CLIENT_TABLE_OK,
          "the refused out-of-range physical publish changed nothing");
}

/*
 * The provider hands each client its USABLE window, not the raw partition:
 * the allocator core keeps a guard page at each end, so a client validating
 * against the raw partition would accept an IOVA the provider can never
 * actually return. This pins the relationship.
 */
static void
TestUsableWindowExcludesGuardPages(void)
{
    struct ntasi_dart_wireless_core core;
    struct ntasi_dart_wireless_allocation_storage records[8];
    uint8_t bitmap[NTASI_DART_WIRELESS_PAGE_BITMAP_BYTES];
    struct ntasi_dart_wireless_client_token token;
    struct ntasi_dart_wireless_client_stats stats;

    memset(&core, 0, sizeof(core));
    memset(records, 0, sizeof(records));
    memset(bitmap, 0, sizeof(bitmap));
    memset(&token, 0, sizeof(token));
    memset(&stats, 0, sizeof(stats));

    CHECK(ntasi_dart_wireless_init(&core, records, 8, bitmap) ==
              NTASI_DART_WIRELESS_OK,
          "the allocator core initializes");
    CHECK(ntasi_dart_wireless_acquire_client(&core, NTASI_DART_CLIENT_WIFI_RID,
                                             NTASI_DART_CLIENT_SID, &token) ==
              NTASI_DART_WIRELESS_OK,
          "the Wi-Fi client acquires");
    CHECK(ntasi_dart_wireless_get_client_stats(&core, token, &stats) ==
              NTASI_DART_WIRELESS_OK,
          "client stats are available");

    /* The usable window must be strictly inside the raw partition, by exactly
     * one guard page at each end. */
    CHECK(stats.usable_base == stats.partition_base + NTASI_DART_PAGE_SIZE,
          "the usable base skips the leading guard page");
    CHECK(stats.usable_base + stats.usable_length ==
              stats.partition_base + stats.partition_length -
                  NTASI_DART_PAGE_SIZE,
          "the usable window stops before the trailing guard page");
    CHECK(stats.usable_length == stats.partition_length -
                                     2u * NTASI_DART_PAGE_SIZE,
          "the usable window is the partition minus two guard pages");

    /* Every usable IOVA must resolve to a slot in the single client L2. */
    {
        size_t first = 0;
        size_t last = 0;

        CHECK(ntasi_dart_client_table_entry_index(stats.usable_base, &first) ==
                  NTASI_DART_CLIENT_TABLE_OK,
              "the first usable IOVA is inside the client table");
        CHECK(ntasi_dart_client_table_entry_index(
                  stats.usable_base + stats.usable_length -
                      NTASI_DART_CLIENT_PAGE_SIZE,
                  &last) == NTASI_DART_CLIENT_TABLE_OK,
              "the last usable IOVA is inside the client table");
        CHECK(last > first, "the usable window is non-empty");
    }

    /* And a reply at the raw partition base -- the guard page -- must be
     * refused when validated against the usable window the provider reports. */
    {
        struct ntasi_dart_client_reply reply;

        memset(&reply, 0, sizeof(reply));
        reply.header.abi_version = NTASI_DART_CLIENT_ABI_VERSION;
        reply.header.size = (uint16_t)sizeof(reply);
        reply.header.opcode = NTASI_DART_CLIENT_OP_MAP;
        reply.core_status = NTASI_DART_CLIENT_OK;
        reply.iova = stats.partition_base; /* the guard page */
        reply.length = NTASI_DART_CLIENT_PAGE_SIZE;
        CHECK(ntasi_dart_client_validate_map_reply(
                  &reply, sizeof(reply), NTASI_DART_CLIENT_PAGE_SIZE,
                  stats.usable_base, stats.usable_length) ==
                  NTASI_DART_CLIENT_ERR_PARTITION,
              "an IOVA on the guard page is refused against the usable window");
    }
}

/*
 * The provider-core codes travel through `core_status` unchanged and are then
 * PERSISTED in the endpoint drivers' telemetry records, so the two enums that
 * describe them must be the same numbers. They used to be a switch full of
 * bare integers in AppleDartClientAbi.c; if that copy had ever drifted, an
 * offline decoder would have printed a confident, wrong reason for a live
 * failure -- which is precisely how "the provider refused Bluetooth because
 * Wi-Fi already holds the stream" would be mis-stated.
 */
static void
TestProviderCoreStatusPassThroughIsExact(void)
{
    CHECK((int)NTASI_DART_CLIENT_ERR_CORE_ARGUMENT ==
              (int)NTASI_DART_WIRELESS_ERR_ARGUMENT,
          "core argument code matches");
    CHECK((int)NTASI_DART_CLIENT_ERR_CORE_ALIGN ==
              (int)NTASI_DART_WIRELESS_ERR_ALIGN,
          "core align code matches");
    CHECK((int)NTASI_DART_CLIENT_ERR_CORE_UNSUPPORTED ==
              (int)NTASI_DART_WIRELESS_ERR_UNSUPPORTED,
          "core unsupported code matches");
    CHECK((int)NTASI_DART_CLIENT_ERR_CORE_DUPLICATE ==
              (int)NTASI_DART_WIRELESS_ERR_DUPLICATE,
          "core duplicate code matches");
    CHECK((int)NTASI_DART_CLIENT_ERR_CORE_STALE_TOKEN ==
              (int)NTASI_DART_WIRELESS_ERR_STALE_TOKEN,
          "core stale-token code matches");
    CHECK((int)NTASI_DART_CLIENT_ERR_CORE_BUSY ==
              (int)NTASI_DART_WIRELESS_ERR_BUSY,
          "core busy code matches");
    CHECK((int)NTASI_DART_CLIENT_ERR_CORE_QUOTA ==
              (int)NTASI_DART_WIRELESS_ERR_QUOTA,
          "core quota code matches");
    CHECK((int)NTASI_DART_CLIENT_ERR_CORE_CAPACITY ==
              (int)NTASI_DART_WIRELESS_ERR_CAPACITY,
          "core capacity code matches");
    CHECK((int)NTASI_DART_CLIENT_ERR_CORE_STALE_HANDLE ==
              (int)NTASI_DART_WIRELESS_ERR_STALE_HANDLE,
          "core stale-handle code matches");
    CHECK((int)NTASI_DART_CLIENT_ERR_CORE_OWNER ==
              (int)NTASI_DART_WIRELESS_ERR_OWNER,
          "core owner code matches");
    CHECK((int)NTASI_DART_CLIENT_ERR_CORE_STATE ==
              (int)NTASI_DART_WIRELESS_ERR_STATE,
          "core state code matches");
    CHECK((int)NTASI_DART_CLIENT_ERR_CORE_TRANSITION ==
              (int)NTASI_DART_WIRELESS_ERR_TRANSITION,
          "core transition code matches");

    /* The transport codes must not collide with the pass-through range, or a
     * single core_status value would mean two different things. */
    CHECK((int)NTASI_DART_CLIENT_ERR_ABI_VERSION <
              (int)NTASI_DART_CLIENT_ERR_CORE_TRANSITION,
          "transport codes sit below the provider-core range");

    /* Every code a client can persist must render as something specific. */
    CHECK(strcmp(ntasi_dart_client_status_text(
                     NTASI_DART_CLIENT_ERR_CORE_DUPLICATE),
                 "unrecognized status") != 0,
          "the duplicate-client code has a name");
    CHECK(strcmp(ntasi_dart_client_status_text(NTASI_DART_CLIENT_OK),
                 "ok") == 0,
          "success is named");
}

/*
 * The consumer-side step codes. Their whole purpose is that step 6 (the IRP
 * never reached the provider) and step 9 (the provider answered and refused)
 * are different observations with opposite repairs, so every code must have a
 * distinct name and the two must never merge.
 */
static void
TestClientStepsAreNamedAndDistinct(void)
{
    int step;

    for (step = 0; step <= NTASI_DART_CLIENT_STEP_MAX; step++) {
        int other;

        CHECK(strcmp(ntasi_dart_client_step_text(step),
                     "unrecognized step") != 0,
              "every step code has a name");
        for (other = 0; other < step; other++)
            CHECK(strcmp(ntasi_dart_client_step_text(step),
                         ntasi_dart_client_step_text(other)) != 0,
                  "step names are distinct");
    }
    CHECK(strcmp(ntasi_dart_client_step_text(200), "unrecognized step") == 0,
          "an unknown step is not named");
    CHECK((int)NTASI_DART_CLIENT_STEP_ACQUIRE_TRANSPORT_FAILED !=
              (int)NTASI_DART_CLIENT_STEP_ACQUIRE_REFUSED,
          "a transport failure and a refusal are different codes");
    CHECK((int)NTASI_DART_CLIENT_STEP_MAX ==
              (int)NTASI_DART_CLIENT_STEP_ACQUIRED,
          "STEP_MAX still names the last step");
}

static void
TestClientTableMultiGenParams(void)
{
    static uint64_t table[NTASI_DART_CLIENT_TABLE_ENTRIES];
    uint64_t l1Entry = 0;
    uint64_t decoded = 0;
    size_t index = 0;
    const uint64_t iova = NTASI_DART_CLIENT_TABLE_IOVA_BASE;
    const uint64_t pa36 = UINT64_C(0x812344000);
    const uint64_t pa42 = UINT64_C(0x103ffff0000);

    /* T8020 L1 table PTE encodes 36-bit PA in bits [35:14] with VALID only
     * (NO leaf-only DISABLE_SP bit 1, NO SP_END). */
    CHECK(ntasi_dart_client_table_l1_entry_for_params(
              &ntasi_dart_params_t8020, pa36, &l1Entry) ==
              NTASI_DART_CLIENT_TABLE_OK,
          "T8020 L1 entry encodes for 36-bit PA");
    CHECK((l1Entry & NTASI_DART_PTE_DISABLE_SP) == 0 &&
              l1Entry == (pa36 | NTASI_DART_PTE_VALID) &&
              ntasi_dart_pte_decode(&ntasi_dart_params_t8020, l1Entry,
                                    &decoded) == NTASI_DART_OK &&
              decoded == pa36,
          "T8020 L1 entry is VALID-only table PTE without DISABLE_SP");
    CHECK(ntasi_dart_client_table_l1_entry_for_params(
              &ntasi_dart_params_t8020, UINT64_C(1) << 36, &l1Entry) ==
              NTASI_DART_CLIENT_TABLE_ERR_RANGE,
          "T8020 L1 entry rejects PA >= 2^36");
    CHECK(ntasi_dart_client_table_l1_entry_for_params(
              &ntasi_dart_params_t8020, pa42, &l1Entry) ==
              NTASI_DART_CLIENT_TABLE_ERR_RANGE,
          "T8020 L1 entry rejects 42-bit PA");

    /* T8020 leaf PTE carries DISABLE_SP + SP_END + VALID. */
    memset(table, 0, sizeof(table));
    CHECK(ntasi_dart_client_table_publish_for_params(
              &ntasi_dart_params_t8020, table, iova, pa36,
              NTASI_DART_CLIENT_PAGE_SIZE, 0) == NTASI_DART_CLIENT_TABLE_OK,
          "T8020 leaf publish succeeds for 36-bit PA");
    CHECK(ntasi_dart_client_table_entry_index(iova, &index) ==
              NTASI_DART_CLIENT_TABLE_OK &&
              (table[index] & NTASI_DART_PTE_DISABLE_SP) != 0 &&
              ntasi_dart_pte_decode(&ntasi_dart_params_t8020, table[index],
                                    &decoded) == NTASI_DART_OK &&
              decoded == pa36,
          "T8020 leaf PTE carries DISABLE_SP and decodes cleanly");

    /* T6000 L1 entry uses VALID only (no SP_END/DISABLE_SP) and accepts 42-bit PA. */
    CHECK(ntasi_dart_client_table_l1_entry_for_params(
              &ntasi_dart_params_t6000, pa42, &l1Entry) ==
              NTASI_DART_CLIENT_TABLE_OK &&
              (l1Entry & NTASI_DART_PTE_VALID) != 0 &&
              ((l1Entry >> 40) & 0xfffull) == 0 &&
              ntasi_dart_pte_decode(&ntasi_dart_params_t6000, l1Entry,
                                    &decoded) == NTASI_DART_OK &&
              decoded == pa42,
          "T6000 L1 entry encodes 42-bit PA with VALID only");

    /* T6000 encodes 42-bit leaf PA in bits [39:10] without DISABLE_SP. */
    memset(table, 0, sizeof(table));
    CHECK(ntasi_dart_client_table_publish_for_params(
              &ntasi_dart_params_t6000, table, iova, pa42,
              NTASI_DART_CLIENT_PAGE_SIZE, 0) == NTASI_DART_CLIENT_TABLE_OK,
          "T6000 publish succeeds for 42-bit PA");
    CHECK(ntasi_dart_client_table_entry_index(iova, &index) ==
              NTASI_DART_CLIENT_TABLE_OK &&
              ntasi_dart_pte_decode(&ntasi_dart_params_t6000, table[index],
                                    &decoded) == NTASI_DART_OK &&
              decoded == pa42,
          "T6000 published PTE decodes identically");
}

int
main(void)
{
    TestAbiLayout();
    TestRequestValidation();
    TestMapReplyValidation();
    TestProviderCoreStatusPassThroughIsExact();
    TestClientStepsAreNamedAndDistinct();
    TestClientTableGeometry();
    TestClientTableL1Entry();
    TestClientTablePublishRetract();
    TestClientTableBounds();
    TestClientTableMultiGenParams();
    TestUsableWindowExcludesGuardPages();

    if (failures != 0) {
        printf("apple-dart-client-abi: %d check(s) failed\n", failures);
        return 1;
    }
    printf("apple-dart-client-abi: wire ABI + client page-table contract "
           "passed\n");
    return 0;
}
