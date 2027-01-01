/* SPDX-License-Identifier: MIT */
/*
 * Shared Desk View capability & optical intrinsics KS property ABI between
 * AppleIsp.sys (kernel mode) and AuroraCameraMft.dll (user mode).
 *
 * Strictly integer / fixed-point (zero float/double) so kernel-mode translation
 * units compiled under /kernel and -mgeneral-regs-only never emit FP/SIMD.
 * User-mode consumers convert the scaled integers into floating-point intrinsics.
 */
#ifndef NTASI_APPLE_ISP_DESKVIEW_CAPS_H
#define NTASI_APPLE_ISP_DESKVIEW_CAPS_H

#include <stdint.h>

/*
 * Private KS property set for Desk View capability & optics handshake:
 * {0D5B2F22-9E31-4F7A-9C2E-4B1F1C9A5D80}
 */
#define NTASI_ISP_STATIC_PROPSETID_DeskView                                        \
    0x0D5B2F22L, 0x9E31, 0x4F7A, 0x9C, 0x2E, 0x4B, 0x1F, 0x1C, 0x9A, 0x5D, 0x80

#define NTASI_ISP_DESKVIEW_PROPSET_GUID_INIT                                       \
    { 0x0D5B2F22u, 0x9E31u, 0x4F7Au,                                               \
      { 0x9Cu, 0x2Eu, 0x4Bu, 0x1Fu, 0x1Cu, 0x9Au, 0x5Du, 0x80u } }

#define NTASI_ISP_PROPERTY_DESKVIEW_CAPS        0u

#define NTASI_ISP_DESKVIEW_CAPS_VERSION         1u

/* NTASI_ISP_DESKVIEW_CAPS.Flags */
#define NTASI_ISP_DESKVIEW_FLAG_SUPPORTED       (1u << 0)
#define NTASI_ISP_DESKVIEW_FLAG_HW_TILE_GDC     (1u << 1)
#define NTASI_ISP_DESKVIEW_FLAG_HAS_INTRINSICS  (1u << 2)

/* Fixed-point scale denominators (converted to double in user mode only). */
#define NTASI_ISP_DESKVIEW_SCALE_MILLI          1000
#define NTASI_ISP_DESKVIEW_SCALE_MICRO          1000000

/* Default T8142 / J813 IMX958 active-sensor optical & overhead plane model. */
#define NTASI_ISP_J813_DESK_SENSOR_W            3040u
#define NTASI_ISP_J813_DESK_SENSOR_H            2880u
#define NTASI_ISP_J813_DESK_FOCAL_MILLI_PX      980000u  /* 980.000 px */
#define NTASI_ISP_J813_DESK_RADIAL_K1_MICRO     240000   /* +0.240000  */
#define NTASI_ISP_J813_DESK_RADIUS_LIMIT_MPX    1605000u /* 1605.000 px */
#define NTASI_ISP_J813_DESK_TILT_UP_MILLI_DEG   15000    /* +15.000 deg */
#define NTASI_ISP_J813_DESK_Z_NEAR_MICRO        900000u  /* 0.900000 H */
#define NTASI_ISP_J813_DESK_Z_FAR_MICRO         2500000u /* 2.500000 H */

typedef struct _NTASI_ISP_DESKVIEW_CAPS {
    uint32_t Version;            /* NTASI_ISP_DESKVIEW_CAPS_VERSION */
    uint32_t Size;               /* sizeof(NTASI_ISP_DESKVIEW_CAPS) */
    uint32_t Flags;              /* NTASI_ISP_DESKVIEW_FLAG_* bitmask */
    uint32_t Reserved;           /* 0 */
    uint32_t SensorW;            /* full active sensor width, pixels */
    uint32_t SensorH;            /* full active sensor height, pixels */
    uint32_t FocalMilliPx;       /* focal length, 1/1000 px */
    int32_t  RadialK1Micro;      /* signed radial k1, 1/1000000 */
    uint32_t RadiusLimitMilliPx; /* valid radial projection limit, 1/1000 px */
    int32_t  TiltUpMilliDeg;     /* upward camera tilt, millidegrees */
    uint32_t ZNearMicro;         /* desk near plane (units of height H), 1/1000000 */
    uint32_t ZFarMicro;          /* desk far plane (units of height H), 1/1000000 */
} NTASI_ISP_DESKVIEW_CAPS, *PNTASI_ISP_DESKVIEW_CAPS;

#if defined(__cplusplus)
static_assert(sizeof(NTASI_ISP_DESKVIEW_CAPS) == 48u, "NTASI_ISP_DESKVIEW_CAPS size");
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(NTASI_ISP_DESKVIEW_CAPS) == 48u, "NTASI_ISP_DESKVIEW_CAPS size");
#endif

#endif /* NTASI_APPLE_ISP_DESKVIEW_CAPS_H */
