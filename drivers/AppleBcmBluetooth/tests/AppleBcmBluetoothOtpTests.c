/* SPDX-License-Identifier: MIT */
#include "../AppleBcmBluetoothOtp.h"

#include <assert.h>
#include <string.h>

static size_t
BuildSysVendorOtp(uint8_t *Otp, const char *ChipParams, const char *BoardParams)
{
    size_t chipLen = strlen(ChipParams);
    size_t boardLen = strlen(BoardParams);
    size_t payloadLen = 4 + chipLen + 1 + boardLen + 1; /* header + 2 strings */
    size_t offset = 0;

    memset(Otp, 0, APPLE_BCM_BT_OTP_SIZE);
    Otp[offset++] = (uint8_t)APPLE_BCM_BT_OTP_TAG_SYS_VENDOR;
    Otp[offset++] = (uint8_t)payloadLen;
    Otp[offset++] = 0x08;
    Otp[offset++] = 0x00;
    Otp[offset++] = 0x00;
    Otp[offset++] = 0x00;
    memcpy(&Otp[offset], ChipParams, chipLen + 1);
    offset += chipLen + 1;
    memcpy(&Otp[offset], BoardParams, boardLen + 1);
    offset += boardLen + 1;
    return offset;
}

static void
TestParseOtpValid(void)
{
    uint8_t otp[APPLE_BCM_BT_OTP_SIZE];
    APPLE_BCM_BT_OTP_INFO info;

    BuildSysVendorOtp(otp, "s=c0", "V=u");
    assert(AppleBcmBtParseOtp(otp, sizeof(otp), &info));
    assert(strcmp(info.Stepping, "c0") == 0);
    assert(strcmp(info.Vendor, "u") == 0);
}

static void
TestParseOtpUppercaseSteppingIsLowered(void)
{
    uint8_t otp[APPLE_BCM_BT_OTP_SIZE];
    APPLE_BCM_BT_OTP_INFO info;

    BuildSysVendorOtp(otp, "s=C0", "V=u");
    assert(AppleBcmBtParseOtp(otp, sizeof(otp), &info));
    assert(strcmp(info.Stepping, "c0") == 0);
}

static void
TestParseOtpMultipleTokens(void)
{
    uint8_t otp[APPLE_BCM_BT_OTP_SIZE];
    APPLE_BCM_BT_OTP_INFO info;

    BuildSysVendorOtp(otp, "x=1 s=b0 y=2", "z=3 V=u w=4");
    assert(AppleBcmBtParseOtp(otp, sizeof(otp), &info));
    assert(strcmp(info.Stepping, "b0") == 0);
    assert(strcmp(info.Vendor, "u") == 0);
}

static void
TestParseOtpMissingStepping(void)
{
    uint8_t otp[APPLE_BCM_BT_OTP_SIZE];
    APPLE_BCM_BT_OTP_INFO info;

    BuildSysVendorOtp(otp, "x=1", "V=u");
    assert(!AppleBcmBtParseOtp(otp, sizeof(otp), &info));
}

static void
TestParseOtpMissingVendor(void)
{
    uint8_t otp[APPLE_BCM_BT_OTP_SIZE];
    APPLE_BCM_BT_OTP_INFO info;

    BuildSysVendorOtp(otp, "s=c0", "x=1");
    assert(!AppleBcmBtParseOtp(otp, sizeof(otp), &info));
}

static void
TestParseOtpWrongHeader(void)
{
    uint8_t otp[APPLE_BCM_BT_OTP_SIZE];
    APPLE_BCM_BT_OTP_INFO info;

    memset(otp, 0, sizeof(otp));
    otp[0] = (uint8_t)APPLE_BCM_BT_OTP_TAG_SYS_VENDOR;
    otp[1] = 6;
    otp[2] = 0x01; /* wrong header, not 0x00000008 */
    otp[3] = 0x00;
    otp[4] = 0x00;
    otp[5] = 0x00;
    assert(!AppleBcmBtParseOtp(otp, sizeof(otp), &info));
}

static void
TestParseOtpTruncatedLength(void)
{
    uint8_t otp[APPLE_BCM_BT_OTP_SIZE];
    APPLE_BCM_BT_OTP_INFO info;

    memset(otp, 0, sizeof(otp));
    otp[0] = (uint8_t)APPLE_BCM_BT_OTP_TAG_SYS_VENDOR;
    otp[1] = 0xf0; /* claims a length that overruns the fixed OTP window */
    assert(!AppleBcmBtParseOtp(otp, sizeof(otp), &info));
}

static void
TestParseOtpTooShort(void)
{
    APPLE_BCM_BT_OTP_INFO info;
    uint8_t small[4] = { 0 };

    assert(!AppleBcmBtParseOtp(small, sizeof(small), &info));
    assert(!AppleBcmBtParseOtp(NULL, 0, &info));
}

static void
TestParseOtpSkipsUnrelatedTagsFirst(void)
{
    uint8_t otp[APPLE_BCM_BT_OTP_SIZE];
    size_t offset;

    memset(otp, 0, sizeof(otp));
    otp[0] = (uint8_t)APPLE_BCM_BT_OTP_TAG_CIS;
    otp[1] = 4;
    otp[2] = 0xaa;
    otp[3] = 0xbb;
    otp[4] = 0xcc;
    otp[5] = 0xdd;
    offset = 6;
    {
        uint8_t tail[APPLE_BCM_BT_OTP_SIZE];
        APPLE_BCM_BT_OTP_INFO info;
        size_t sysVendorLen = BuildSysVendorOtp(tail, "s=c0", "V=u");

        memcpy(&otp[offset], tail, sysVendorLen);
        assert(AppleBcmBtParseOtp(otp, sizeof(otp), &info));
        assert(strcmp(info.Stepping, "c0") == 0);
    }
}

static void
TestTranslateVendorToken(void)
{
    char out[8];

    assert(AppleBcmBtTranslateVendorToken("u", out, sizeof(out)));
    assert(strcmp(out, "USI") == 0);
    assert(!AppleBcmBtTranslateVendorToken("z", out, sizeof(out)));
    assert(!AppleBcmBtTranslateVendorToken("U", out, sizeof(out))); /* case-sensitive */
    assert(!AppleBcmBtTranslateVendorToken("u", out, 2));
}

static void
TestBuildFirmwareNames(void)
{
    char primary[80];
    char fallback[80];

    assert(AppleBcmBtBuildFirmwareNames("c0", "USI", "bin", primary,
                                        sizeof(primary), fallback,
                                        sizeof(fallback)));
    assert(strcmp(primary, "brcm/brcmbt4388c0-apple,tokara-USI.bin") == 0);
    assert(strcmp(fallback, "brcm/brcmbt4388c0-apple,tokara.bin") == 0);

    assert(AppleBcmBtBuildFirmwareNames("c0", "USI", "ptb", primary,
                                        sizeof(primary), fallback,
                                        sizeof(fallback)));
    assert(strcmp(primary, "brcm/brcmbt4388c0-apple,tokara-USI.ptb") == 0);
    assert(strcmp(fallback, "brcm/brcmbt4388c0-apple,tokara.ptb") == 0);

    assert(!AppleBcmBtBuildFirmwareNames("", "USI", "bin", primary,
                                         sizeof(primary), fallback,
                                         sizeof(fallback)));
    assert(!AppleBcmBtBuildFirmwareNames("c0", "USI", "bin", primary, 4,
                                         fallback, sizeof(fallback)));

    /* Per-chip firmware naming (BCM4378 / BCM4387 / BCM4388). */
    assert(AppleBcmBtBuildFirmwareNamesForChip(0x4378u, "apple,tonga", "b1",
                                               "USI", "bin", primary,
                                               sizeof(primary), fallback,
                                               sizeof(fallback)));
    assert(strcmp(primary, "brcm/brcmbt4378b1-apple,tonga-USI.bin") == 0);
    assert(strcmp(fallback, "brcm/brcmbt4378b1-apple,tonga.bin") == 0);

    assert(AppleBcmBtBuildFirmwareNamesForChip(0x4387u, "apple,maldives", "c2",
                                               "MUR", "ptb", primary,
                                               sizeof(primary), fallback,
                                               sizeof(fallback)));
    assert(strcmp(primary, "brcm/brcmbt4387c2-apple,maldives-MUR.ptb") == 0);
    assert(strcmp(fallback, "brcm/brcmbt4387c2-apple,maldives.ptb") == 0);

    assert(!AppleBcmBtBuildFirmwareNamesForChip(0u, "apple,tokara", "c0",
                                                "USI", "bin", primary,
                                                sizeof(primary), fallback,
                                                sizeof(fallback)));
}

static void
TestPlaceholderBdAddr(void)
{
    uint8_t placeholder[6] = { 0x93, 0x76, 0x00, 0x12, 0x72, 0x5f };
    uint8_t real[6] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66 };
    uint8_t wrongChip[6] = { 0x93, 0x76, 0x00, 0x12, 0xaa, 0xbb };

    assert(AppleBcmBtIsPlaceholderBdAddr(placeholder, 0x5f72));
    assert(!AppleBcmBtIsPlaceholderBdAddr(real, 0x5f72));
    assert(!AppleBcmBtIsPlaceholderBdAddr(wrongChip, 0x5f72));
    assert(!AppleBcmBtIsPlaceholderBdAddr(NULL, 0x5f72));
}

static void
TestBuildSetBdAddrPayload(void)
{
    uint8_t addr[6] = { 1, 2, 3, 4, 5, 6 };
    uint8_t payload[6] = { 0 };

    AppleBcmBtBuildSetBdAddrPayload(addr, payload);
    assert(memcmp(addr, payload, 6) == 0);
}

int
main(void)
{
    TestParseOtpValid();
    TestParseOtpUppercaseSteppingIsLowered();
    TestParseOtpMultipleTokens();
    TestParseOtpMissingStepping();
    TestParseOtpMissingVendor();
    TestParseOtpWrongHeader();
    TestParseOtpTruncatedLength();
    TestParseOtpTooShort();
    TestParseOtpSkipsUnrelatedTagsFirst();
    TestTranslateVendorToken();
    TestBuildFirmwareNames();
    TestPlaceholderBdAddr();
    TestBuildSetBdAddrPayload();
    return 0;
}
