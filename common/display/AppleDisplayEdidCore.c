/* SPDX-License-Identifier: MIT */
/* See AppleDisplayEdidCore.h for provenance and the byte-exactness contract. */

#include "AppleDisplayEdidCore.h"

/* Descriptor block offsets (EDID 1.4). */
#define EDID_DTD1  54u
#define EDID_DESC2 72u
#define EDID_DESC3 90u
#define EDID_DESC4 108u

static void put8(uint8_t *edid, size_t off, uint8_t v)
{
    edid[off] = v;
}

int asi_disp_edid_build_at_refresh(uint32_t width, uint32_t height,
                                     uint32_t width_mm, uint32_t height_mm,
                                     uint32_t refresh_hz,
                                     uint8_t out[ASI_DISP_EDID_SIZE])
{
    static const char name[] = ASI_DISP_EDID_NAME "\n"; /* 12 bytes used */
    struct asi_disp_timing t;
    uint32_t checksum = 0;
    size_t i;
    int rc;

    if (out == NULL)
        return ASI_DISP_ERR_ARGUMENT;

    /* The DTD reuses Mu's reduced-blanking arithmetic.  mu_rb() enforces the
     * 12-bit active/blanking limits; the EDID-only 16-bit clock check is
     * applied separately below because the native WDDM/DCP timing is wider. */
    rc = asi_disp_timing_mu_rb(width, height, refresh_hz, &t);
    if (rc != ASI_DISP_OK)
        return rc;
    /* EDID 1.4 stores the pixel clock in a 16-bit 10-kHz field.  The native
     * 120 Hz J414s WDDM mode is intentionally advertised through VidPN/DCP;
     * the synthetic compatibility EDID remains the firmware's 60 Hz block. */
    if (t.pclk_10khz > 0xFFFFu)
        return ASI_DISP_ERR_RANGE;
    if (width_mm == 0 || height_mm == 0 || width_mm > 0xFFFu || height_mm > 0xFFFu)
        return ASI_DISP_ERR_RANGE;
    /* Byte 21/22 store centimetres in 8 bits (SimpleFbDxe.c:211-212). */
    if ((width_mm + 5u) / 10u > 0xFFu || (height_mm + 5u) / 10u > 0xFFu)
        return ASI_DISP_ERR_RANGE;

    for (i = 0; i < ASI_DISP_EDID_SIZE; i++)
        out[i] = 0;

    /* Header: 00 FF FF FF FF FF FF 00 (SimpleFbDxe.c:201). */
    for (i = 1; i <= 6; i++)
        put8(out, i, 0xFF);

    /* Identity (SimpleFbDxe.c:203-206). */
    put8(out, 8, ASI_DISP_EDID_VENDOR_BYTE0);
    put8(out, 9, ASI_DISP_EDID_VENDOR_BYTE1);
    put8(out, 10, (uint8_t)(ASI_DISP_EDID_PRODUCT & 0xFFu));
    put8(out, 11, (uint8_t)(ASI_DISP_EDID_PRODUCT >> 8));
    /* Serial bytes 12-15 stay zero. */
    put8(out, 16, 0);  /* week unspecified (SimpleFbDxe.c:207) */
    put8(out, 17, 33); /* 1990 + 33 = 2023 (SimpleFbDxe.c:208) */
    put8(out, 18, 1);  /* EDID 1.4 (SimpleFbDxe.c:209-210) */
    put8(out, 19, 4);

    /* Basic display parameters (SimpleFbDxe.c:211-215). */
    put8(out, 20, 0x95); /* digital + DisplayPort; see header quirk note */
    put8(out, 21, (uint8_t)((width_mm + 5u) / 10u));
    put8(out, 22, (uint8_t)((height_mm + 5u) / 10u));
    put8(out, 23, 120);  /* gamma 2.2 */
    put8(out, 24, 0x02); /* preferred timing is native */

    /* Stock sRGB chromaticity block (SimpleFbDxe.c:217-220). */
    {
        static const uint8_t srgb[10] = {0xEE, 0x91, 0xA3, 0x54, 0x4C,
                                         0x99, 0x26, 0x0F, 0x50, 0x54};
        for (i = 0; i < sizeof(srgb); i++)
            put8(out, 25 + i, srgb[i]);
    }

    /* No established timings (35-37 zero); standard timings unused
     * (0x0101 pairs, SimpleFbDxe.c:222-226). */
    for (i = 38; i < 54; i++)
        put8(out, i, 0x01);

    /* Detailed timing descriptor 1 (SimpleFbDxe.c:227-244). */
    {
        uint8_t *dtd = out + EDID_DTD1;

        dtd[0] = (uint8_t)(t.pclk_10khz & 0xFFu);
        dtd[1] = (uint8_t)((t.pclk_10khz >> 8) & 0xFFu);
        dtd[2] = (uint8_t)(t.hactive & 0xFFu);
        dtd[3] = (uint8_t)(t.hblank & 0xFFu);
        dtd[4] = (uint8_t)((((uint32_t)t.hactive >> 8) << 4) |
                           (((uint32_t)t.hblank >> 8) & 0xFu));
        dtd[5] = (uint8_t)(t.vactive & 0xFFu);
        dtd[6] = (uint8_t)(t.vblank & 0xFFu);
        dtd[7] = (uint8_t)((((uint32_t)t.vactive >> 8) << 4) |
                           (((uint32_t)t.vblank >> 8) & 0xFu));
        dtd[8] = (uint8_t)t.hfront;
        dtd[9] = (uint8_t)t.hsync;
        dtd[10] = (uint8_t)(((uint32_t)t.vfront << 4) | t.vsync);
        dtd[11] = 0;
        dtd[12] = (uint8_t)(width_mm & 0xFFu);
        dtd[13] = (uint8_t)(height_mm & 0xFFu);
        dtd[14] = (uint8_t)(((width_mm >> 8) << 4) | ((height_mm >> 8) & 0xFu));
        /* 15/16 borders stay zero. */
        dtd[17] = 0x1E; /* digital separate sync, +h +v */
    }

    /* Descriptor 2: monitor name (SimpleFbDxe.c:246-249): tag 0xFC, 13-byte
     * text = "Apple Panel\n" then space padding. */
    put8(out, EDID_DESC2 + 3, 0xFC);
    for (i = 0; i < 13; i++)
        put8(out, EDID_DESC2 + 5 + i, 0x20);
    for (i = 0; i < sizeof(name) - 1; i++)
        put8(out, EDID_DESC2 + 5 + i, (uint8_t)name[i]);

    /* Descriptors 3 and 4: dummy (SimpleFbDxe.c:251-253). */
    put8(out, EDID_DESC3 + 3, 0x10);
    put8(out, EDID_DESC4 + 3, 0x10);

    /* No extensions; checksum (SimpleFbDxe.c:255-259). */
    put8(out, 126, 0);
    for (i = 0; i < ASI_DISP_EDID_SIZE - 1u; i++)
        checksum += out[i];
    put8(out, 127, (uint8_t)((0x100u - (checksum & 0xFFu)) & 0xFFu));
    return ASI_DISP_OK;
}

int asi_disp_edid_build_j414s(uint8_t out[ASI_DISP_EDID_SIZE])
{
    return asi_disp_edid_build_at_refresh(
        ASI_DISP_J414S_WIDTH, ASI_DISP_J414S_HEIGHT,
        ASI_DISP_J414S_WIDTH_MM, ASI_DISP_J414S_HEIGHT_MM, 60u, out);
}

int asi_disp_edid_build(uint32_t width, uint32_t height, uint32_t width_mm,
                          uint32_t height_mm, uint8_t out[ASI_DISP_EDID_SIZE])
{
    return asi_disp_edid_build_at_refresh(width, height, width_mm, height_mm,
                                            60u, out);
}

int asi_disp_edid_build_sdr10(uint32_t width, uint32_t height,
                              uint32_t width_mm, uint32_t height_mm,
                              uint8_t out[ASI_DISP_EDID_SIZE])
{
    int rc = asi_disp_edid_build(width, height, width_mm, height_mm, out);
    if (rc != ASI_DISP_OK)
        return rc;
    /* Only the input depth changes; compensate the checksum by its delta. */
    out[127] = (uint8_t)(out[127] + out[20] - 0xb5u);
    out[20] = 0xb5u;
    return ASI_DISP_OK;
}

static uint8_t edid_cta_max_lum_code(uint32_t nits)
{
    /* CTA-861-G: L = 50 * 2^(CV / 32). Common panel targets exact/nearest. */
    if (nits >= 1600u) return 160u; /* 50 * 2^5 = 1600.0 nits exact */
    if (nits >= 1000u) return 138u; /* 993.3 nits */
    if (nits >= 600u)  return 115u; /* 603.4 nits */
    if (nits >= 500u)  return 106u; /* 496.7 nits */
    return 96u;                     /* 400.0 nits */
}

int asi_disp_edid_build_hdr_p3(uint32_t width, uint32_t height,
                               uint32_t width_mm, uint32_t height_mm,
                               uint32_t peak_nits, uint32_t max_fall_nits,
                               uint8_t out[ASI_DISP_EDID_HDR_SIZE])
{
    /* Display P3 (DCI-P3 D65) CIE 1931 chromaticity in EDID 10-bit fixed point:
     * R=(0.680, 0.320), G=(0.265, 0.690), B=(0.150, 0.060), W=(0.3127, 0.3290). */
    static const uint8_t p3_d65[10] = {
        0x0Fu, 0x91u, 0xAEu, 0x52u, 0x43u, 0xB0u, 0x26u, 0x0Fu, 0x50u, 0x54u
    };
    uint8_t *ext;
    uint32_t sum;
    size_t i;
    int rc;

    if (out == NULL)
        return ASI_DISP_ERR_ARGUMENT;
    rc = asi_disp_edid_build_at_refresh(width, height, width_mm, height_mm,
                                        60u, out);
    if (rc != ASI_DISP_OK)
        return rc;

    /* Upgrade base block for 10 bpc DisplayPort + Display P3 + 1 CTA extension. */
    put8(out, 20, 0xB5u); /* digital, 10 bpc (011), DisplayPort (0101) */
    for (i = 0; i < sizeof(p3_d65); i++)
        put8(out, 25u + i, p3_d65[i]);
    put8(out, 126, 1u);   /* 1 CTA-861 extension block */
    sum = 0;
    for (i = 0; i < ASI_DISP_EDID_SIZE - 1u; i++)
        sum += out[i];
    put8(out, 127, (uint8_t)((0x100u - (sum & 0xFFu)) & 0xFFu));

    /* CTA-861 Rev 3 extension block (bytes 128..255). */
    ext = out + ASI_DISP_EDID_SIZE;
    for (i = 0; i < ASI_DISP_EDID_SIZE; i++)
        ext[i] = 0;
    ext[0] = 0x02u; /* CTA-861 extension tag */
    ext[1] = 0x03u; /* Revision 3 */
    ext[2] = 15u;   /* DTD start offset (data blocks occupy bytes 4..14) */
    ext[3] = 0x00u; /* flags / 0 native DTDs in extension */

    /* Extended Tag 0x05: Colorimetry Data Block (BT2020_RGB + BT2020_YCC + DCI-P3). */
    ext[4] = 0xE3u; /* Tag 7 (Extended), length 3 */
    ext[5] = 0x05u; /* Colorimetry */
    ext[6] = 0xC0u; /* BT2020_RGB | BT2020_YCC */
    ext[7] = 0x80u; /* DCI-P3 */

    /* Extended Tag 0x06: HDR Static Metadata Data Block (SDR + ST 2084 PQ). */
    ext[8]  = 0xE6u; /* Tag 7 (Extended), length 6 */
    ext[9]  = 0x06u; /* HDR Static Metadata */
    ext[10] = 0x05u; /* ET_0 (SDR) | ET_2 (SMPTE ST 2084 PQ) */
    ext[11] = 0x01u; /* SM_0 (Static Metadata Type 1) */
    ext[12] = edid_cta_max_lum_code(peak_nits);
    ext[13] = edid_cta_max_lum_code(max_fall_nits);
    ext[14] = 5u;    /* ~0.006 nits mini-LED local-dimming black level */

    sum = 0;
    for (i = 0; i < ASI_DISP_EDID_SIZE - 1u; i++)
        sum += ext[i];
    ext[127] = (uint8_t)((0x100u - (sum & 0xFFu)) & 0xFFu);
    return ASI_DISP_OK;
}

int asi_disp_edid_validate(const uint8_t *edid, size_t len)
{
    static const uint8_t header[8] = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};
    uint32_t sum = 0;
    size_t i;

    if (edid == NULL)
        return ASI_DISP_ERR_ARGUMENT;
    if (len < ASI_DISP_EDID_SIZE)
        return ASI_DISP_ERR_RANGE;
    for (i = 0; i < sizeof(header); i++) {
        if (edid[i] != header[i])
            return ASI_DISP_ERR_RANGE;
    }
    if (edid[18] != 1 || edid[19] != 4)
        return ASI_DISP_ERR_RANGE;
    if (edid[126] != 0)
        return ASI_DISP_ERR_RANGE;
    for (i = 0; i < ASI_DISP_EDID_SIZE; i++)
        sum += edid[i];
    if ((sum & 0xFFu) != 0)
        return ASI_DISP_ERR_RANGE;
    return ASI_DISP_OK;
}

int asi_disp_edid_vendor(const uint8_t *edid, size_t len, char out[4])
{
    uint32_t packed;
    size_t i;

    if (edid == NULL || out == NULL)
        return ASI_DISP_ERR_ARGUMENT;
    if (len < 10)
        return ASI_DISP_ERR_RANGE;
    packed = ((uint32_t)edid[8] << 8) | edid[9];
    for (i = 0; i < 3; i++) {
        uint32_t letter = (packed >> (10u - 5u * i)) & 0x1Fu;

        if (letter < 1 || letter > 26)
            return ASI_DISP_ERR_RANGE;
        out[i] = (char)('A' + letter - 1);
    }
    out[3] = '\0';
    return ASI_DISP_OK;
}

int asi_disp_edid_product(const uint8_t *edid, size_t len, uint16_t *out)
{
    if (edid == NULL || out == NULL)
        return ASI_DISP_ERR_ARGUMENT;
    if (len < 12)
        return ASI_DISP_ERR_RANGE;
    *out = (uint16_t)(edid[10] | ((uint16_t)edid[11] << 8));
    return ASI_DISP_OK;
}

int asi_disp_edid_monitor_hwid(const uint8_t *edid, size_t len, char *out,
                                 size_t out_cap)
{
    static const char hex[] = "0123456789ABCDEF";
    static const char prefix[] = "DISPLAY\\";
    char vendor[4];
    uint16_t product;
    size_t pos = 0;
    size_t i;
    int rc;

    if (out == NULL)
        return ASI_DISP_ERR_ARGUMENT;
    if (out_cap < sizeof(prefix) - 1 + 3 + 4 + 1)
        return ASI_DISP_ERR_RANGE;
    rc = asi_disp_edid_vendor(edid, len, vendor);
    if (rc != ASI_DISP_OK)
        return rc;
    rc = asi_disp_edid_product(edid, len, &product);
    if (rc != ASI_DISP_OK)
        return rc;

    for (i = 0; i < sizeof(prefix) - 1; i++)
        out[pos++] = prefix[i];
    for (i = 0; i < 3; i++)
        out[pos++] = vendor[i];
    for (i = 0; i < 4; i++)
        out[pos++] = hex[(product >> (12u - 4u * i)) & 0xFu];
    out[pos] = '\0';
    return ASI_DISP_OK;
}

int asi_disp_edid_dtd_parse(const uint8_t *edid, size_t len,
                              struct asi_disp_timing *timing, uint32_t *width_mm,
                              uint32_t *height_mm)
{
    const uint8_t *dtd;
    uint32_t pclk;

    if (edid == NULL || timing == NULL || width_mm == NULL || height_mm == NULL)
        return ASI_DISP_ERR_ARGUMENT;
    if (len < EDID_DTD1 + 18u)
        return ASI_DISP_ERR_RANGE;
    dtd = edid + EDID_DTD1;
    pclk = (uint32_t)dtd[0] | ((uint32_t)dtd[1] << 8);
    if (pclk == 0)
        return ASI_DISP_ERR_RANGE; /* not a timing descriptor */

    timing->pclk_10khz = pclk;
    timing->hactive = (uint16_t)(dtd[2] | (((uint16_t)dtd[4] >> 4) << 8));
    timing->hblank = (uint16_t)(dtd[3] | (((uint16_t)dtd[4] & 0xFu) << 8));
    timing->vactive = (uint16_t)(dtd[5] | (((uint16_t)dtd[7] >> 4) << 8));
    timing->vblank = (uint16_t)(dtd[6] | (((uint16_t)dtd[7] & 0xFu) << 8));
    timing->hfront = (uint16_t)(dtd[8] | (((uint16_t)dtd[11] >> 6) << 8));
    timing->hsync = (uint16_t)(dtd[9] | ((((uint16_t)dtd[11] >> 4) & 0x3u) << 8));
    timing->vfront =
        (uint16_t)((dtd[10] >> 4) | ((((uint16_t)dtd[11] >> 2) & 0x3u) << 4));
    timing->vsync = (uint16_t)((dtd[10] & 0xFu) | (((uint16_t)dtd[11] & 0x3u) << 4));
    timing->hpol_positive = (dtd[17] & 0x02u) != 0;
    timing->vpol_positive = (dtd[17] & 0x04u) != 0;
    *width_mm = (uint32_t)dtd[12] | (((uint32_t)dtd[14] >> 4) << 8);
    *height_mm = (uint32_t)dtd[13] | (((uint32_t)dtd[14] & 0xFu) << 8);
    return asi_disp_timing_validate(timing);
}

int asi_disp_edid_name(const uint8_t *edid, size_t len, char *out, size_t out_cap)
{
    const uint8_t *desc;
    size_t n = 0;
    size_t i;

    if (edid == NULL || out == NULL)
        return ASI_DISP_ERR_ARGUMENT;
    if (out_cap < 14 || len < EDID_DESC2 + 18u)
        return ASI_DISP_ERR_RANGE;
    desc = edid + EDID_DESC2;
    if (desc[0] != 0 || desc[1] != 0 || desc[2] != 0 || desc[3] != 0xFC)
        return ASI_DISP_ERR_RANGE;
    for (i = 0; i < 13; i++) {
        uint8_t c = desc[5 + i];

        if (c == 0x0A)
            break;
        out[n++] = (char)c;
    }
    while (n > 0 && out[n - 1] == ' ')
        n--;
    out[n] = '\0';
    return ASI_DISP_OK;
}
