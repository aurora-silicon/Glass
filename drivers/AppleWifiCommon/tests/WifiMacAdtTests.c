/* SPDX-License-Identifier: MIT */
/*
 * Failure-mode tests for AppleWifiCommon MAC / BD_ADDR validation & live-ADT
 * resolution (FM-42.1 through FM-42.4):
 *   - FM-42.1: rejects all-zero, broadcast (ff:..:ff), multicast (byte[0] & 1),
 *              wrong length, NULL, and Broadcom dummy 93:76:00:... (both HCI
 *              wire order and reversed display order 43:xx:xx:00:76:93).
 *   - FM-42.2: strict precedence Registry override -> Live ADT -> fail-closed;
 *              corrupt/invalid explicit registry value fails closed instead of
 *              silently falling back to ADT.
 *   - FM-42.3: ADT /arm-io/wlan & /arm-io/bluetooth take precedence over
 *              /chosen/mac-address-{wifi,bluetooth}0, ignore sibling nodes and
 *              unpopulated template properties (rawSize bit 31), and fall back
 *              to /chosen if /arm-io/<node> carries an invalid MAC.
 *   - FM-42.4: 6-byte display <-> HCI wire byte-order reversal works for both
 *              separate buffers and in-place aliasing.
 */
#include "../WifiMacAdt.h"

#include <stdio.h>
#include <string.h>

static int gFailures = 0;

static void
Check(int Condition, const char *Message)
{
    if (!Condition) {
        fprintf(stderr, "FAIL: %s\n", Message);
        gFailures++;
    }
}

struct adt_tree {
    uint8_t bytes[4096];
    uint32_t length;
};

static void
PutU32(struct adt_tree *t, uint32_t v)
{
    for (unsigned i = 0u; i < 4u; ++i) {
        t->bytes[t->length++] = (uint8_t)(v >> (i * 8u));
    }
}

static void
BeginNode(struct adt_tree *t, uint32_t nprops, uint32_t nchildren)
{
    PutU32(t, nprops);
    PutU32(t, nchildren);
}

static void
PutPropRaw(struct adt_tree *t, const char *name, const void *data,
           uint32_t size, uint32_t rawFlags)
{
    memset(t->bytes + t->length, 0, 32u);
    memcpy(t->bytes + t->length, name, strlen(name));
    t->length += 32u;
    PutU32(t, size | rawFlags);
    if (size != 0u) {
        memcpy(t->bytes + t->length, data, size);
    }
    t->length += (size + 3u) & ~3u;
}

static void
PutProp(struct adt_tree *t, const char *name, const void *data, uint32_t size)
{
    PutPropRaw(t, name, data, size, 0u);
}

static void
TestValidatorsAndReverse(void)
{
    const uint8_t validWifi[6] = { 0x60, 0x3e, 0x5f, 0x11, 0x22, 0x33 };
    const uint8_t validBt[6] = { 0xa4, 0x83, 0xe7, 0xaa, 0xbb, 0xcc };
    const uint8_t zeroMac[6] = { 0, 0, 0, 0, 0, 0 };
    const uint8_t bcastMac[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
    const uint8_t mcastMac[6] = { 0x01, 0x3e, 0x5f, 0x11, 0x22, 0x33 };
    const uint8_t bcmDummyWire4388[6] = { 0x93, 0x76, 0x00, 0x12, 0x88, 0x43 };
    const uint8_t bcmDummyWire4378[6] = { 0x93, 0x76, 0x00, 0x99, 0x78, 0x43 };
    const uint8_t bcmDummyDisp4388[6] = { 0x43, 0x88, 0x12, 0x00, 0x76, 0x93 };
    uint8_t rev[6];

    Check(AppleWifiMacIsValidUnicast(validWifi) == 1, "valid Wi-Fi MAC accepted");
    Check(AppleWifiBtAddrIsValid(validBt) == 1, "valid BT BD_ADDR accepted");
    Check(AppleWifiMacIsValidUnicast(NULL) == 0, "NULL Wi-Fi MAC rejected");
    Check(AppleWifiBtAddrIsValid(NULL) == 0, "NULL BT BD_ADDR rejected");
    Check(AppleWifiMacIsValidUnicast(zeroMac) == 0, "all-zero Wi-Fi MAC rejected");
    Check(AppleWifiBtAddrIsValid(zeroMac) == 0, "all-zero BT BD_ADDR rejected");
    Check(AppleWifiMacIsValidUnicast(bcastMac) == 0, "broadcast Wi-Fi MAC rejected");
    Check(AppleWifiBtAddrIsValid(bcastMac) == 0, "all-FF BT BD_ADDR rejected");
    Check(AppleWifiMacIsValidUnicast(mcastMac) == 0, "multicast Wi-Fi MAC rejected");
    Check(AppleWifiBtAddrIsValid(mcastMac) == 0, "multicast BT BD_ADDR rejected");

    Check(AppleWifiMacIsBroadcomDummy(bcmDummyWire4388) == 1, "93:76:00:xx:88:43 detected as dummy");
    Check(AppleWifiMacIsBroadcomDummy(bcmDummyWire4378) == 1, "93:76:00:xx:78:43 detected as dummy");
    Check(AppleWifiMacIsBroadcomDummy(bcmDummyDisp4388) == 1, "43:88:xx:00:76:93 detected as dummy");
    Check(AppleWifiMacIsBroadcomDummy(validBt) == 0, "valid BT address not dummy");
    Check(AppleWifiBtAddrIsValid(bcmDummyWire4388) == 0, "Broadcom wire dummy rejected by BT validator");
    Check(AppleWifiBtAddrIsValid(bcmDummyDisp4388) == 0, "Broadcom display dummy rejected by BT validator");
    Check(AppleWifiMacIsValidUnicast(bcmDummyWire4388) == 0, "Broadcom wire dummy rejected by Wi-Fi validator");

    AppleWifiReverseMac6(validBt, rev);
    Check(rev[0] == 0xcc && rev[1] == 0xbb && rev[2] == 0xaa &&
              rev[3] == 0xe7 && rev[4] == 0x83 && rev[5] == 0xa4,
          "reverse display -> HCI wire order");
    AppleWifiReverseMac6(rev, rev);
    Check(memcmp(rev, validBt, 6u) == 0, "in-place reverse round-trip");

    /* Dual-boot LAA BD_ADDR derivation */
    {
        uint8_t uaa[6] = { 0x60, 0x3e, 0x5f, 0x7a, 0xdd, 0xaf };
        const uint8_t uaaExpected[6] = { 0x62, 0x3e, 0x5f, 0x7a, 0xdd, 0xaf };
        uint8_t laa[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
        const uint8_t laaExpected[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x54 };

        AppleWifiBtDeriveWindowsAddr(uaa);
        Check(memcmp(uaa, uaaExpected, 6u) == 0 && AppleWifiBtAddrIsValid(uaa),
              "factory UAA BT MAC sets LAA bit 0x02 for dual-boot isolation");

        AppleWifiBtDeriveWindowsAddr(laa);
        Check(memcmp(laa, laaExpected, 6u) == 0 && AppleWifiBtAddrIsValid(laa),
              "already-LAA BT MAC flips LSB of last octet to stay distinct");
    }
}

static void
TestAdtAndPrecedence(void)
{
    const uint8_t regWifi[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
    const uint8_t regBt[6] = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee };
    const uint8_t wlanMac[6] = { 0x60, 0x3e, 0x5f, 0x11, 0x22, 0x33 };
    const uint8_t chosenWifi[6] = { 0x60, 0x3e, 0x5f, 0x44, 0x55, 0x66 };
    const uint8_t btMac[6] = { 0x60, 0x3e, 0x5f, 0x77, 0x88, 0x99 };
    const uint8_t btMacWin[6] = { 0x62, 0x3e, 0x5f, 0x77, 0x88, 0x99 };
    const uint8_t chosenBt[6] = { 0x60, 0x3e, 0x5f, 0xaa, 0xbb, 0xcc };
    const uint8_t fillmoreMac[8] = { 0x84, 0xac, 0x16, 0x00, 0x07, 0x1d, 0x2f, 0x46 };
    const uint8_t dummyMac[6] = { 0x93, 0x76, 0x00, 0x12, 0x88, 0x43 };
    const uint8_t zeroMac[6] = { 0, 0, 0, 0, 0, 0 };
    uint8_t out[6];
    APPLE_WIFI_MAC_SOURCE src = APPLE_WIFI_MAC_SRC_NONE;

    /* 1. Full ADT with both /arm-io/{wlan,bluetooth} and /chosen + sibling fillmore */
    {
        struct adt_tree t;
        memset(&t, 0, sizeof(t));
        BeginNode(&t, 1u, 2u);
        PutProp(&t, "name", "device-tree", sizeof("device-tree"));
        BeginNode(&t, 3u, 0u);
        PutProp(&t, "name", "chosen", sizeof("chosen"));
        PutProp(&t, "mac-address-wifi0", chosenWifi, sizeof(chosenWifi));
        PutProp(&t, "mac-address-bluetooth0", chosenBt, sizeof(chosenBt));
        BeginNode(&t, 1u, 3u);
        PutProp(&t, "name", "arm-io", sizeof("arm-io"));
        BeginNode(&t, 2u, 0u);
        PutProp(&t, "name", "bluetooth", sizeof("bluetooth"));
        PutProp(&t, "local-mac-address", btMac, sizeof(btMac));
        BeginNode(&t, 2u, 0u);
        PutProp(&t, "name", "fillmore", sizeof("fillmore"));
        PutProp(&t, "local-mac-address", fillmoreMac, sizeof(fillmoreMac));
        BeginNode(&t, 2u, 0u);
        PutProp(&t, "name", "wlan", sizeof("wlan"));
        PutProp(&t, "local-mac-address", wlanMac, sizeof(wlanMac));

        /* Direct ADT queries prefer /arm-io/{wlan,bluetooth} over /chosen */
        Check(AppleWifiAdtQueryWifiMac(t.bytes, t.length, out) == 1 &&
                  memcmp(out, wlanMac, 6u) == 0,
              "ADT Wi-Fi prefers /arm-io/wlan");
        Check(AppleWifiAdtQueryBtMac(t.bytes, t.length, out) == 1 &&
                  memcmp(out, btMac, 6u) == 0,
              "ADT BT prefers /arm-io/bluetooth");

        /* Registry valid overrides live ADT */
        Check(AppleWifiResolveMac(1, regWifi, 6u, t.bytes, t.length, 0, out, &src) ==
                      APPLE_WIFI_MAC_OK &&
                  src == APPLE_WIFI_MAC_SRC_REGISTRY &&
                  memcmp(out, regWifi, 6u) == 0,
              "Wi-Fi registry override wins over ADT");
        Check(AppleWifiResolveMac(1, regBt, 6u, t.bytes, t.length, 1, out, &src) ==
                      APPLE_WIFI_MAC_OK &&
                  src == APPLE_WIFI_MAC_SRC_REGISTRY &&
                  memcmp(out, regBt, 6u) == 0,
              "BT registry override wins over ADT");

        /* Registry present but INVALID fails closed (does NOT fall back to ADT!) */
        memset(out, 0x55, sizeof(out));
        Check(AppleWifiResolveMac(1, dummyMac, 6u, t.bytes, t.length, 1, out, &src) ==
                      APPLE_WIFI_MAC_ERR_INVALID_REGISTRY &&
                  src == APPLE_WIFI_MAC_SRC_NONE &&
                  memcmp(out, zeroMac, 6u) == 0,
              "invalid BT registry dummy fails closed without falling back to ADT");
        Check(AppleWifiResolveMac(1, regWifi, 5u, t.bytes, t.length, 0, out, &src) ==
                      APPLE_WIFI_MAC_ERR_INVALID_REGISTRY &&
                  src == APPLE_WIFI_MAC_SRC_NONE,
              "truncated Wi-Fi registry override fails closed");

        /* Explicit BT registry override with a factory UAA MAC stays verbatim */
        Check(AppleWifiResolveMac(1, btMac, 6u, t.bytes, t.length, 1, out, &src) ==
                      APPLE_WIFI_MAC_OK &&
                  src == APPLE_WIFI_MAC_SRC_REGISTRY &&
                  memcmp(out, btMac, 6u) == 0,
              "BT registry override preserves factory UAA MAC verbatim");

        /* Registry absent falls back to live ADT (Wi-Fi keeps factory MAC; BT sets LAA bit) */
        Check(AppleWifiResolveMac(0, NULL, 0u, t.bytes, t.length, 0, out, &src) ==
                      APPLE_WIFI_MAC_OK &&
                  src == APPLE_WIFI_MAC_SRC_LIVE_ADT &&
                  memcmp(out, wlanMac, 6u) == 0,
              "Wi-Fi absent registry falls back to live ADT factory MAC");
        Check(AppleWifiResolveMac(0, NULL, 0u, t.bytes, t.length, 1, out, &src) ==
                      APPLE_WIFI_MAC_OK &&
                  src == APPLE_WIFI_MAC_SRC_LIVE_ADT &&
                  memcmp(out, btMacWin, 6u) == 0,
              "BT absent registry derives dual-boot LAA BD_ADDR from live ADT");
    }

    /* 2. Invalid /arm-io/bluetooth (dummy or template bit 31) falls back to /chosen */
    {
        struct adt_tree t;
        memset(&t, 0, sizeof(t));
        BeginNode(&t, 1u, 2u);
        PutProp(&t, "name", "device-tree", sizeof("device-tree"));
        BeginNode(&t, 2u, 0u);
        PutProp(&t, "name", "chosen", sizeof("chosen"));
        PutProp(&t, "mac-address-bluetooth0", chosenBt, sizeof(chosenBt));
        BeginNode(&t, 1u, 1u);
        PutProp(&t, "name", "arm-io", sizeof("arm-io"));
        BeginNode(&t, 2u, 0u);
        PutProp(&t, "name", "bluetooth", sizeof("bluetooth"));
        PutPropRaw(&t, "local-mac-address", btMac, sizeof(btMac), 0x80000000u);

        Check(AppleWifiAdtQueryBtMac(t.bytes, t.length, out) == 1 &&
                  memcmp(out, chosenBt, 6u) == 0,
              "template-flagged /arm-io/bluetooth ignored, falls back to /chosen");
    }
    {
        struct adt_tree t;
        memset(&t, 0, sizeof(t));
        BeginNode(&t, 1u, 2u);
        PutProp(&t, "name", "device-tree", sizeof("device-tree"));
        BeginNode(&t, 2u, 0u);
        PutProp(&t, "name", "chosen", sizeof("chosen"));
        PutProp(&t, "mac-address-bluetooth0", chosenBt, sizeof(chosenBt));
        BeginNode(&t, 1u, 1u);
        PutProp(&t, "name", "arm-io", sizeof("arm-io"));
        BeginNode(&t, 2u, 0u);
        PutProp(&t, "name", "bluetooth", sizeof("bluetooth"));
        PutProp(&t, "local-mac-address", dummyMac, sizeof(dummyMac));

        Check(AppleWifiAdtQueryBtMac(t.bytes, t.length, out) == 1 &&
                  memcmp(out, chosenBt, 6u) == 0,
              "Broadcom dummy in /arm-io/bluetooth ignored, falls back to /chosen");
    }

    /* 3. Both registry and ADT missing -> fails closed with zeroed output */
    memset(out, 0xAA, sizeof(out));
    Check(AppleWifiResolveMac(0, NULL, 0u, NULL, 0u, 0, out, &src) ==
                  APPLE_WIFI_MAC_ERR_MISSING &&
              src == APPLE_WIFI_MAC_SRC_NONE &&
              memcmp(out, zeroMac, 6u) == 0,
          "Wi-Fi missing registry + missing ADT fails closed");
    memset(out, 0xAA, sizeof(out));
    Check(AppleWifiResolveMac(0, NULL, 0u, NULL, 0u, 1, out, &src) ==
                  APPLE_WIFI_MAC_ERR_MISSING &&
              src == APPLE_WIFI_MAC_SRC_NONE &&
              memcmp(out, zeroMac, 6u) == 0,
          "BT missing registry + missing ADT fails closed");

    /* 4. Real Centauri N1 ADT shape (T8142/T6050/T8152):
     *    NO /arm-io/wlan; Wi-Fi MAC lives at /arm-io/apcie0/pci-bridge0/centauri-alpha,
     *    while sibling Ethernet lan0/lan-10gb/aqc-a nodes carry other local-mac-address
     *    properties that must NEVER be mistaken for Wi-Fi. */
    {
        const uint8_t n1WifiMac[6] = { 0xbc, 0xd0, 0x74, 0x12, 0x34, 0x56 };
        const uint8_t lanMac[6] = { 0x3c, 0x06, 0x30, 0x99, 0x88, 0x77 };
        const uint8_t n1BtBdAddrLsb[6] = { 0xcc, 0xbb, 0xaa, 0x74, 0xd0, 0xbc };
        const uint8_t n1BtExpected[6] = { 0xbc, 0xd0, 0x74, 0xaa, 0xbb, 0xcc };
        struct adt_tree t;

        memset(&t, 0, sizeof(t));
        BeginNode(&t, 1u, 1u);
        PutProp(&t, "name", "device-tree", sizeof("device-tree"));
        BeginNode(&t, 1u, 2u);
        PutProp(&t, "name", "arm-io", sizeof("arm-io"));
        /* Sibling i2c1/aqc-a Ethernet must be ignored */
        BeginNode(&t, 1u, 1u);
        PutProp(&t, "name", "i2c1", sizeof("i2c1"));
        BeginNode(&t, 2u, 0u);
        PutProp(&t, "name", "aqc-a", sizeof("aqc-a"));
        PutProp(&t, "local-mac-address", lanMac, sizeof(lanMac));
        /* apcie0 with pci-bridge0 (centauri-alpha + centauri-beta) and pci-bridge2 (lan-10gb) */
        BeginNode(&t, 1u, 2u);
        PutProp(&t, "name", "apcie0", sizeof("apcie0"));
        BeginNode(&t, 1u, 2u);
        PutProp(&t, "name", "pci-bridge0", sizeof("pci-bridge0"));
        BeginNode(&t, 2u, 0u);
        PutProp(&t, "name", "centauri-alpha", sizeof("centauri-alpha"));
        PutProp(&t, "local-mac-address", n1WifiMac, sizeof(n1WifiMac));
        BeginNode(&t, 2u, 0u);
        PutProp(&t, "name", "centauri-beta", sizeof("centauri-beta"));
        PutProp(&t, "local-bd-address", n1BtBdAddrLsb, sizeof(n1BtBdAddrLsb));
        BeginNode(&t, 1u, 1u);
        PutProp(&t, "name", "pci-bridge2", sizeof("pci-bridge2"));
        BeginNode(&t, 2u, 0u);
        PutProp(&t, "name", "lan-10gb", sizeof("lan-10gb"));
        PutProp(&t, "local-mac-address", lanMac, sizeof(lanMac));

        Check(AppleWifiAdtQueryWifiMac(t.bytes, t.length, out) == 1 &&
                  memcmp(out, n1WifiMac, 6u) == 0,
              "Centauri N1 extracts Wi-Fi MAC from /arm-io/apcie0/pci-bridge0/centauri-alpha");
        Check(AppleAdtQueryWifiMac(t.bytes, t.length, out) == 1 &&
                  memcmp(out, n1WifiMac, 6u) == 0,
              "AppleAdtQueryWifiMac matches centauri-alpha without reading lan-10gb");
        Check(AppleWifiAdtQueryBtMac(t.bytes, t.length, out) == 1 &&
                  memcmp(out, n1BtExpected, 6u) == 0,
              "BT local-bd-address on centauri-beta reversed to display/network order");
        {
            const uint8_t n1BtWinExpected[6] = { 0xbe, 0xd0, 0x74, 0xaa, 0xbb, 0xcc };
            Check(AppleWifiResolveMac(0, NULL, 0u, t.bytes, t.length, 1, out, &src) ==
                          APPLE_WIFI_MAC_OK &&
                      src == APPLE_WIFI_MAC_SRC_LIVE_ADT &&
                      memcmp(out, n1BtWinExpected, 6u) == 0,
                  "Centauri N1 BT resolve derives dual-boot LAA BD_ADDR");
            Check(AppleWifiResolveMac(0, NULL, 0u, t.bytes, t.length, 0, out, &src) ==
                          APPLE_WIFI_MAC_OK &&
                      src == APPLE_WIFI_MAC_SRC_LIVE_ADT &&
                      memcmp(out, n1WifiMac, 6u) == 0,
                  "Centauri N1 Wi-Fi resolve keeps factory MAC unchanged");
        }
    }

    /* 5. Dual-die Ultra /arm-io0/{wlan,bluetooth} + Broadcom dummy/template
     *    fallback from Wi-Fi device node to /chosen/mac-address-wifi0 */
    {
        struct adt_tree t;

        memset(&t, 0, sizeof(t));
        BeginNode(&t, 1u, 2u);
        PutProp(&t, "name", "device-tree", sizeof("device-tree"));
        BeginNode(&t, 2u, 0u);
        PutProp(&t, "name", "chosen", sizeof("chosen"));
        PutProp(&t, "mac-address-wifi0", chosenWifi, sizeof(chosenWifi));
        BeginNode(&t, 1u, 2u);
        PutProp(&t, "name", "arm-io0", sizeof("arm-io0"));
        BeginNode(&t, 2u, 0u);
        PutProp(&t, "name", "wlan", sizeof("wlan"));
        PutProp(&t, "local-mac-address", dummyMac, sizeof(dummyMac));
        BeginNode(&t, 2u, 0u);
        PutProp(&t, "name", "bluetooth", sizeof("bluetooth"));
        PutProp(&t, "local-mac-address", btMac, sizeof(btMac));

        Check(AppleWifiAdtQueryWifiMac(t.bytes, t.length, out) == 1 &&
                  memcmp(out, chosenWifi, 6u) == 0,
              "Broadcom dummy in /arm-io0/wlan falls back to /chosen/mac-address-wifi0");
        Check(AppleWifiAdtQueryBtMac(t.bytes, t.length, out) == 1 &&
                  memcmp(out, btMac, 6u) == 0,
              "Dual-die Ultra /arm-io0/bluetooth resolves BT BD_ADDR");
    }
    {
        struct adt_tree t;

        memset(&t, 0, sizeof(t));
        BeginNode(&t, 1u, 2u);
        PutProp(&t, "name", "device-tree", sizeof("device-tree"));
        BeginNode(&t, 2u, 0u);
        PutProp(&t, "name", "chosen", sizeof("chosen"));
        PutProp(&t, "mac-address-wifi0", chosenWifi, sizeof(chosenWifi));
        BeginNode(&t, 1u, 1u);
        PutProp(&t, "name", "arm-io", sizeof("arm-io"));
        BeginNode(&t, 2u, 0u);
        PutProp(&t, "name", "wlan", sizeof("wlan"));
        PutPropRaw(&t, "local-mac-address", wlanMac, sizeof(wlanMac), 0x80000000u);

        Check(AppleWifiAdtQueryWifiMac(t.bytes, t.length, out) == 1 &&
                  memcmp(out, chosenWifi, 6u) == 0,
              "Template-flagged /arm-io/wlan ignored, falls back to /chosen/mac-address-wifi0");
    }
}

int
main(void)
{
    TestValidatorsAndReverse();
    TestAdtAndPrecedence();
    if (gFailures != 0) {
        fprintf(stderr, "WifiMacAdtTests: %d failure(s)\n", gFailures);
        return 1;
    }
    printf("WifiMacAdtTests: all failure-mode checks passed\n");
    return 0;
}
