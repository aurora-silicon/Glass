/* SPDX-License-Identifier: MIT */
#include "../AppleDisplayEdidCore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-display-edid: FAIL: %s\n", what);
        exit(1);
    }
}

static void check_bytes(const uint8_t *got, const uint8_t *want, size_t len,
                        const char *what)
{
    if (memcmp(got, want, len) != 0) {
        printf("apple-display-edid: FAIL: %s (byte mismatch)\n", what);
        for (size_t i = 0; i < len; i++)
            printf("  [%3zu] got 0x%02x want 0x%02x%s\n", i, got[i], want[i],
                   got[i] != want[i] ? "  <--" : "");
        exit(1);
    }
}

/*
 * The full expected 128-byte block, computed by an INDEPENDENT Python
 * transcription of Mu's SimpleFbBuildEdid (SimpleFbDxe.c:184-257, Mu clone
 * mu-j414s-10core-alias37 commit 62e52ef) for the J414s arguments
 * (3024, 1964, 302, 196) -- SimpleFbDxe.c:369.  This is the byte-exactness
 * contract with the firmware EDID: any divergence here means Windows would
 * see a DIFFERENT monitor when the KMD replaces BasicDisplay, which is a
 * bug by definition.  sha256 of this block:
 * 80967368d3f26c4b4f066412d7b082c512e073c650518c04ce377b0109e56874.
 */
static const uint8_t j414s_expected[ASI_DISP_EDID_SIZE] = {
    0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x06, 0x10, 0x14, 0x14, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x21, 0x01, 0x04, 0x95, 0x1E, 0x14, 0x78, 0x02, 0xEE, 0x91, 0xA3, 0x54, 0x4C, 0x99, 0x26,
    0x0F, 0x50, 0x54, 0x00, 0x00, 0x00, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0xA0, 0x90, 0xD0, 0x50, 0xB0, 0xAC, 0x18, 0x70, 0x18, 0x20,
    0x36, 0x00, 0x2E, 0xC4, 0x10, 0x00, 0x00, 0x1E, 0x00, 0x00, 0x00, 0xFC, 0x00, 0x41, 0x70, 0x70,
    0x6C, 0x65, 0x20, 0x50, 0x61, 0x6E, 0x65, 0x6C, 0x0A, 0x20, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x13,
};

static void test_j414s_byte_exact(void)
{
    uint8_t edid[ASI_DISP_EDID_SIZE];

    memset(edid, 0xA5, sizeof(edid));
    check(asi_disp_edid_build_j414s(edid) == ASI_DISP_OK, "build ok");
    check_bytes(edid, j414s_expected, sizeof(edid), "J414s EDID == firmware EDID");
}

static void test_validate(void)
{
    uint8_t edid[ASI_DISP_EDID_SIZE];

    check(asi_disp_edid_build_j414s(edid) == ASI_DISP_OK, "build ok");
    check(asi_disp_edid_validate(edid, sizeof(edid)) == ASI_DISP_OK,
          "self-validate");
    check(asi_disp_edid_validate(NULL, sizeof(edid)) == ASI_DISP_ERR_ARGUMENT,
          "NULL edid");
    check(asi_disp_edid_validate(edid, 127) == ASI_DISP_ERR_RANGE, "short edid");

    edid[127] ^= 1;
    check(asi_disp_edid_validate(edid, sizeof(edid)) == ASI_DISP_ERR_RANGE,
          "bad checksum");
    edid[127] ^= 1;
    edid[0] = 1;
    check(asi_disp_edid_validate(edid, sizeof(edid)) == ASI_DISP_ERR_RANGE,
          "bad header");
}

static void test_identity(void)
{
    uint8_t edid[ASI_DISP_EDID_SIZE];
    char vendor[4];
    char hwid[32];
    char name[16];
    uint16_t product;

    check(asi_disp_edid_build_j414s(edid) == ASI_DISP_OK, "build ok");

    check(asi_disp_edid_vendor(edid, sizeof(edid), vendor) == ASI_DISP_OK,
          "vendor ok");
    check(strcmp(vendor, "APP") == 0, "vendor APP");

    check(asi_disp_edid_product(edid, sizeof(edid), &product) == ASI_DISP_OK,
          "product ok");
    check(product == 0x1414, "product 0x1414");

    check(asi_disp_edid_monitor_hwid(edid, sizeof(edid), hwid, sizeof(hwid)) ==
              ASI_DISP_OK,
          "hwid ok");
    check(strcmp(hwid, "DISPLAY\\APP1414") == 0, "monitor HWID DISPLAY\\APP1414");
    check(asi_disp_edid_monitor_hwid(edid, sizeof(edid), hwid, 15) ==
              ASI_DISP_ERR_RANGE,
          "hwid capacity gate");

    check(asi_disp_edid_name(edid, sizeof(edid), name, sizeof(name)) ==
              ASI_DISP_OK,
          "name ok");
    check(strcmp(name, "Apple Panel") == 0, "name Apple Panel");
}

static void test_dtd_roundtrip(void)
{
    uint8_t edid[ASI_DISP_EDID_SIZE];
    struct asi_disp_timing edid_timing;
    struct asi_disp_timing parsed;
    uint32_t wmm;
    uint32_t hmm;

    check(asi_disp_edid_build_j414s(edid) == ASI_DISP_OK, "build ok");
    check(asi_disp_timing_mu_rb(ASI_DISP_J414S_WIDTH,
                                  ASI_DISP_J414S_HEIGHT, 60u,
                                  &edid_timing) == ASI_DISP_OK,
          "EDID compatibility timing ok");
    check(asi_disp_edid_dtd_parse(edid, sizeof(edid), &parsed, &wmm, &hmm) ==
              ASI_DISP_OK,
          "parse ok");

    check(parsed.pclk_10khz == edid_timing.pclk_10khz, "pclk roundtrip");
    check(parsed.hactive == edid_timing.hactive &&
              parsed.hblank == edid_timing.hblank,
          "h roundtrip");
    check(parsed.hfront == edid_timing.hfront &&
              parsed.hsync == edid_timing.hsync,
          "h porch roundtrip");
    check(parsed.vactive == edid_timing.vactive &&
              parsed.vblank == edid_timing.vblank,
          "v roundtrip");
    check(parsed.vfront == edid_timing.vfront &&
              parsed.vsync == edid_timing.vsync,
          "v porch roundtrip");
    check(parsed.hpol_positive && parsed.vpol_positive, "polarity roundtrip");
    check(wmm == 302 && hmm == 196, "mm roundtrip");
}

/* An extension leaked into SDR can make Windows offer PQ before the panel
 * is ready. Both profiles must preserve the GOP timing and monitor identity. */
static void test_j416s_color_profiles(void)
{
    uint8_t sdr[128], hdr[256], boot[128];
    for (unsigned cropped = 0; cropped < 2; ++cropped) {
        uint32_t h = cropped ? 2160u : 2234u;
        check(asi_disp_edid_build(3456, h, 345, 223, boot) == ASI_DISP_OK &&
              asi_disp_edid_build_sdr10(3456, h, 345, 223, sdr) == ASI_DISP_OK &&
              asi_disp_edid_build_hdr_p3(3456, h, 345, 223, 1600, 1000, hdr) ==
                  ASI_DISP_OK, "both 16-inch GOP rasters support advanced color");
        check(asi_disp_edid_validate(sdr, sizeof(sdr)) == ASI_DISP_OK &&
              sdr[20] == 0xb5 && !sdr[126], "10-bit SDR without HDR metadata");
        check_bytes(sdr + 8, boot + 8, 10, "SDR identity");
        check_bytes(hdr + 8, boot + 8, 10, "HDR identity");
        check_bytes(sdr + 54, boot + 54, 18, "SDR compatibility timing");
        check_bytes(hdr + 54, boot + 54, 18, "HDR compatibility timing");
        check(hdr[20] == 0xb5 && hdr[126] == 1 && hdr[128] == 2 &&
              hdr[137] == 6 && hdr[138] == 5 && hdr[139] == 1 &&
              hdr[140] == 160 && hdr[141] == 138,
              "PQ metadata separates peak and full-screen luminance");
        for (size_t block = 0; block < 256; block += 128) {
            unsigned sum = 0;
            for (size_t i = 0; i < 128; ++i)
                sum += hdr[block + i];
            check(!(sum & 255u), "valid HDR EDID block checksum");
        }
    }
}

static void test_range_gates(void)
{
    uint8_t edid[ASI_DISP_EDID_SIZE];

    check(asi_disp_edid_build(0, 1964, 302, 196, edid) == ASI_DISP_ERR_RANGE,
          "zero width");
    check(asi_disp_edid_build(3024, 1964, 0, 196, edid) == ASI_DISP_ERR_RANGE,
          "zero mm");
    check(asi_disp_edid_build(3024, 1964, 0x1000, 196, edid) ==
              ASI_DISP_ERR_RANGE,
          "mm > 12 bits");
    check(asi_disp_edid_build(4096, 1964, 302, 196, edid) == ASI_DISP_ERR_RANGE,
          "width > 12 bits");
    check(asi_disp_edid_build(3024, 1964, 302, 196, NULL) ==
              ASI_DISP_ERR_ARGUMENT,
          "NULL out");
    check(asi_disp_edid_build_at_refresh(
              ASI_DISP_J414S_WIDTH, ASI_DISP_J414S_HEIGHT,
              ASI_DISP_J414S_WIDTH_MM, ASI_DISP_J414S_HEIGHT_MM, 120u,
              edid) == ASI_DISP_ERR_RANGE,
          "120 Hz pixel clock is not representable in EDID 1.4");
}

int main(void)
{
    test_j414s_byte_exact();
    test_validate();
    test_identity();
    test_dtd_roundtrip();
    test_range_gates();
    test_j416s_color_profiles();
    printf("apple-display-edid: OK\n");
    return 0;
}
