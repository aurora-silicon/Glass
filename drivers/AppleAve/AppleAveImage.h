/* SPDX-License-Identifier: MIT */
/*
 * AppleAveImage.h - Apple AVE 9003.78.0 (T8142 / 25G76) command layouts,
 * invariant default words, level tables, and CQ QP table.
 */
#ifndef APPLE_AVE_IMAGE_H_
#define APPLE_AVE_IMAGE_H_

typedef struct _AVE_WORD_RUN {
    uint32_t Off;
    uint16_t Count;
    uint32_t Val;
} AVE_WORD_RUN;

#define AVE_W(o, v)         { (o), 1u, (uint32_t)(v) }
#define AVE_RUN(o, n, v)    { (o), (n), (uint32_t)(v) }

#define AVE_F64_HI_1_0      0x3ff00000u
#define AVE_F64_HI_0_5      0x3fe00000u
#define AVE_F64_HI_M1_0     0xbff00000u

/* 9003.78.0 command sizes */
#define AVE_9003_H264_START_BYTES    0x3180u
#define AVE_9003_H264_PROC_BYTES     0x63d8u
#define AVE_9003_HEVC_START_BYTES    0x13f28u
#define AVE_9003_HEVC_PROC_BYTES     0xb1c0u
#define AVE_9003_HDR_BYTES           0x12c000u
#define AVE_9003_META_BYTES          0xc000u
#define AVE_9003_PROC_SUBTYPE        0x15u
#define AVE_9003_MAX_SLOTS           5u
#define AVE_9003_MCC_DSID            0x12u
#define AVE_9003_PROC_TIMEOUT_US     46400000ULL

/* 26B123 (9013.55.1 / macOS 27.2) counted command sizes */
#define AVE_26B123_H264_START_BYTES  0x3b40u
#define AVE_26B123_H264_PROC_BYTES   0x6e08u
#define AVE_26B123_HEVC_START_BYTES  0x13ee0u
#define AVE_26B123_HEVC_PROC_BYTES   0x78c8u
#define AVE_26B123_HDR_BYTES         0xec000u
#define AVE_26B123_META_BYTES        0x10000u
#define AVE_26B123_PROC_SUBTYPE      0x13u
#define AVE_26B123_MAX_SLOTS         7u
#define AVE_MAX_SLOTS_ALL            7u

/* Known 26B123 firmware TEXT CRC32s */
#define AVE_FW_TEXT_CRC_T6031_26B123 0xd9f7ebdfu
#define AVE_FW_TEXT_CRC_T8122_26B123 0x918d70d3u
#define AVE_FW_TEXT_CRC_T8132_26B123 0x99fc929au

/*
 * T8142 (M5) builds. macOS 27.0 (26A428) and 27.2 (26B123, AppleAVE2FW
 * 9013.55.1; 27.2.1 ships it unchanged) both preload TEXT 0x154000 / DATA
 * 0x12c000. The M5 27.2 build speaks 26A428's command layout, not the M3/M4
 * 26B123 one: Start as 26B123, Process 0x10 bytes shorter per codec. On top of
 * the 26B123 fields it takes the frame rate a second time in Start and a
 * low-delay word in HEVC Process; the 27.2 build also takes a bit rate and a
 * forced keyframe with every frame.
 */
#define AVE_FW_TEXT_CRC_T8142_26A428 0x8a3784bdu
#define AVE_FW_TEXT_CRC_T8142_26B123 0x24eb4625u
#define AVE_26A428_H264_PROC_BYTES   0x6df8u
#define AVE_26A428_HEVC_PROC_BYTES   0x78b8u

/* Common Start invariant words (9003.78.0) */
static const AVE_WORD_RUN g_AveStartCommon[] = {
    AVE_W(0x50u, 0x12c000u),
    AVE_W(0x94u, 0x36u),
    AVE_W(0x214u, 0x39du),
    AVE_W(0x218u, 0x18u),
    AVE_W(0x28cu, AVE_F64_HI_1_0),
    AVE_W(0x294u, AVE_F64_HI_0_5),
    AVE_W(0x2c4u, AVE_F64_HI_M1_0),
    AVE_W(0x2ccu, AVE_F64_HI_M1_0),
    AVE_W(0x2d0u, 1u),
    AVE_W(0x2e4u, 1u),
    AVE_RUN(0x2f4u, 3u, 1u),
    AVE_RUN(0x338u, 2u, 0xffffffffu),
    AVE_W(0xf58u, 0xc000u),
    AVE_W(0xf68u, 0xc000u),
    AVE_W(0xf78u, 0xc000u),
    AVE_W(0x13d8u, 0x4000u),
};

/* H.264 Start invariant words (9003.78.0) */
static const AVE_WORD_RUN g_AveH264Start[] = {
    AVE_RUN(0xc0u, 5u, 1u),
    AVE_W(0x370u, 2u),
    AVE_W(0x258cu, 3u),
    AVE_W(0x2594u, 1u),
    AVE_W(0x2598u, 8u),
    AVE_W(0x25a4u, 0x100u),
    AVE_W(0x25ccu, 1u),
    AVE_W(0x25d4u, 1u),
    AVE_W(0x26dcu, 4u),
    AVE_W(0x26f8u, 0x15u),
    AVE_RUN(0x2704u, 2u, 1u),
    AVE_W(0x2734u, 1u),
    AVE_W(0x2738u, 0x10u),
    AVE_W(0x27c0u, 8u),
    AVE_W(0x2940u, 1u),
    AVE_W(0x2970u, 0x100000u),
    AVE_RUN(0x2974u, 239u, 0x100010u),
    AVE_W(0x2d30u, 0x10u),
    AVE_W(0x2d34u, 1u),
    AVE_W(0x2d3cu, 2u),
    AVE_RUN(0x2d54u, 2u, 1u),
    AVE_W(0x2d5cu, 0x1000000u),
    AVE_W(0x2d60u, 5u),
    AVE_W(0x2d68u, 1u),
    AVE_RUN(0x2d6cu, 3u, 2u),
    AVE_W(0x2dc8u, 1u),
    AVE_W(0x3020u, 1u),
    AVE_RUN(0x3004u, 7u, 0xfffffff3u),
    AVE_RUN(0x302cu, 7u, 0xfffffff3u),
    AVE_W(0x3048u, 1u),
    AVE_W(0x3150u, 1u),
    AVE_W(0x3158u, 1u),
};

/* HEVC Start invariant words (9003.78.0) */
static const AVE_WORD_RUN g_AveHevcStart[] = {
    AVE_W(0xc0u, 2u),
    AVE_RUN(0xc4u, 4u, 1u),
    AVE_W(0x370u, 0x2000002u),
    AVE_W(0x1358u, 0x4000u),
    AVE_W(0x2588u, 2u),
    AVE_W(0x2594u, 1u),
    AVE_W(0x2598u, 8u),
    AVE_W(0x25a4u, 0x100u),
    AVE_W(0x25ccu, 1u),
    AVE_W(0x25d4u, 1u),
    AVE_W(0x26dcu, 4u),
    AVE_RUN(0x26f8u, 2u, 0x15u),
    AVE_W(0x2700u, 2u),
    AVE_RUN(0x2704u, 2u, 1u),
    AVE_W(0x2710u, 1u),
    AVE_W(0x2734u, 1u),
    AVE_W(0x2738u, 0x10u),
    AVE_W(0x27c0u, 8u),
    AVE_W(0x2920u, 0x101u),
    AVE_W(0x292cu, 1u),
    AVE_W(0x2934u, 1u),
    AVE_W(0x295cu, 0x1010001u),
    AVE_W(0x2960u, 0x01000101u),
    AVE_W(0x2964u, 1u),
    AVE_RUN(0x2a8cu, 7u, 0x1010101u),
    AVE_W(0x2aa8u, 0x101u),
    AVE_W(0x2abcu, 0x1010101u),
    AVE_W(0x2ac0u, 0x101u),
    AVE_RUN(0x2e38u, 7u, 4u),
    AVE_W(0x3298u, 1001u),
    AVE_W(0x329cu, 24000u),
    AVE_W(0x58f8u, 1u),
    AVE_W(0x5900u, 1u),
    AVE_W(0x5928u, 0x1010001u),
    AVE_W(0x592cu, 0x01000000u),
    AVE_W(0x5930u, 1u),
    AVE_W(0x5aacu, 1u),
    AVE_W(0x5ae0u, 7u),
    AVE_RUN(0x5ae8u, 7u, 4u),
    AVE_W(0x5b40u, 2u),
    AVE_W(0x5b48u, 3u),
    AVE_W(0x5b4cu, 1u),
    AVE_W(0x5b54u, 1u),
    AVE_W(0x7400u, 0x100u),
    AVE_RUN(0x7404u, 2u, 7u),
    AVE_W(0x740cu, 1u),
    AVE_W(0x7414u, 1u),
    AVE_W(0x749cu, 1u),
    AVE_W(0x74b0u, 0x100u),
    AVE_W(0x74b4u, 5u),
    AVE_W(0x74bcu, 1u),
    AVE_RUN(0x74c0u, 3u, 2u),
    AVE_W(0x74f0u, 1001u),
    AVE_W(0x74f4u, 24000u),
    AVE_W(0x7500u, 0x101u),
    AVE_W(0x7504u, 1u),
    AVE_W(0x7508u, 3u),
    AVE_W(0x750cu, 5u),
    AVE_RUN(0x7510u, 3u, 0x17u),
    AVE_RUN(0x7524u, 2u, 0xbebbu),
    AVE_W(0x7558u, 0x100u),
    AVE_W(0x960cu, 2u),
    AVE_RUN(0x9614u, 7u, 0xfffffff3u),
    AVE_RUN(0x9634u, 7u, 0xfffffff3u),
    AVE_W(0x9654u, 0x100u),
    AVE_W(0x9e64u, 0x10000u),
    AVE_W(0xb734u, 2u),
    AVE_W(0xb774u, 1u),
    AVE_RUN(0x13ef4u, 2u, 1u),
    AVE_W(0x13f00u, 1u),
};

/* HEVC Start low-delay P reference picture sets (when B-frames are off) */
static const AVE_WORD_RUN g_AveHevcStartLowDelay[] = {
    AVE_W(0xe120u, 4u), AVE_W(0xe154u, 4u), AVE_W(0xe17cu, 0x01010101u),
    AVE_W(0xe1dcu, 4u), AVE_W(0xe1e4u, 0x01010101u),
    AVE_W(0xe204u, 0xffffffffu), AVE_W(0xe208u, 0xfffffffeu),
    AVE_W(0xe20cu, 0xfffffffdu), AVE_W(0xe210u, 0xfffffffcu),
    AVE_W(0xe244u, 1u), AVE_W(0xe248u, 2u), AVE_W(0xe24cu, 3u), AVE_W(0xe250u, 4u),
    AVE_W(0xe284u, 4u), AVE_W(0xe2b8u, 1u), AVE_W(0xe2e0u, 1u),
    AVE_W(0xe340u, 1u), AVE_W(0xe348u, 1u),
    AVE_W(0xe368u, 0xffffffffu), AVE_W(0xe3a8u, 1u), AVE_W(0xe3e8u, 1u),
    AVE_W(0xe41cu, 2u), AVE_W(0xe444u, 0x101u), AVE_W(0xe4a4u, 2u), AVE_W(0xe4acu, 0x101u),
    AVE_W(0xe4ccu, 0xffffffffu), AVE_W(0xe4d0u, 0xfffffffeu),
    AVE_W(0xe50cu, 1u), AVE_W(0xe510u, 2u), AVE_W(0xe54cu, 2u),
    AVE_W(0xe580u, 3u), AVE_W(0xe5a8u, 0x10101u), AVE_W(0xe608u, 3u), AVE_W(0xe610u, 0x10101u),
    AVE_W(0xe630u, 0xffffffffu), AVE_W(0xe634u, 0xfffffffeu), AVE_W(0xe638u, 0xfffffffdu),
    AVE_W(0xe670u, 1u), AVE_W(0xe674u, 2u), AVE_W(0xe678u, 3u), AVE_W(0xe6b0u, 3u),
};

/* H.264 Process invariant words (9003.78.0) */
static const AVE_WORD_RUN g_AveH264Process[] = {
    AVE_W(0x99cu, 1u),
    AVE_W(0x9a8u, 2u),
    AVE_W(0x9bcu, 1u),
    AVE_W(0x9d4u, 1u),
    AVE_W(0xeb4u, 1u),
    AVE_W(0x12bcu, 0xffffffffu),
    AVE_W(0x29fcu, 0xffffffffu),
    AVE_W(0x6238u, 5u),
    AVE_W(0x6278u, 14400000u),
};

/* HEVC Process invariant words (9003.78.0) */
static const AVE_WORD_RUN g_AveHevcProcess[] = {
    AVE_W(0x9a8u, 1u),
    AVE_W(0x9b8u, 2u),
    AVE_W(0xab8u, 0x10100u),
    AVE_W(0xb44u, 0x10000u),
    AVE_RUN(0xb4cu, 2u, 5u),
    AVE_RUN(0xd70u, 2u, 0xffffffffu),
    AVE_W(0xd7cu, 1u),
    AVE_W(0x74ccu, 0xffffffffu),
    AVE_W(0x74d0u, 0x100u),
    AVE_W(0x74e0u, 1u),
    AVE_W(0xad08u, 5u),
    AVE_W(0xad3cu, 0x403e0000u),
    AVE_W(0xad48u, 14400000u),
    AVE_W(0xad68u, 0xffffffffu),
};

/* Constant-quality QP table indexed by quality 0..100 */
static const uint8_t g_AveCqQp[101] = {
    48, 48, 48, 48, 48, 48, 48, 48, 48, 48, 48, 47, 47, 47, 46, 46, 46, 45, 45, 44,
    44, 44, 43, 43, 43, 42, 42, 42, 41, 41, 40, 40, 40, 39, 39, 39, 38, 38, 37, 37,
    37, 36, 36, 35, 35, 35, 34, 34, 33, 33, 33, 32, 32, 31, 31, 30, 30, 29, 29, 29,
    28, 28, 27, 27, 26, 26, 25, 25, 24, 24, 23, 23, 22, 22, 21, 21, 20, 20, 19, 18,
    18, 17, 17, 16, 15, 15, 14, 13, 12, 11, 10,  9,  8,  7,  6,  5,  4,  3,  2,  1,
     0,
};

typedef struct _AVE_LEVEL_LIMIT {
    uint32_t MaxFs;
    uint64_t MaxRate;
    uint32_t MaxKbps;
} AVE_LEVEL_LIMIT;

static const AVE_LEVEL_LIMIT g_AveH264Levels[17] = {
    {    99u,    1485ULL,     64u }, {    99u,    1485ULL,    128u },
    {   396u,    3000ULL,    192u }, {   396u,    6000ULL,    384u },
    {   396u,   11880ULL,    768u }, {   396u,   11880ULL,   2000u },
    {   792u,   19800ULL,   4000u }, {  1620u,   20250ULL,   4000u },
    {  1620u,   40500ULL,  10000u }, {  3600u,  108000ULL,  14000u },
    {  5120u,  216000ULL,  20000u }, {  8192u,  245760ULL,  20000u },
    {  8192u,  245760ULL,  50000u }, {  8704u,  522240ULL,  50000u },
    { 22080u,  589824ULL, 135000u }, { 36864u,  983040ULL, 240000u },
    { 36864u, 2073600ULL, 240000u },
};

static const AVE_LEVEL_LIMIT g_AveHevcLevels[9] = {
    {   36864u,    552960ULL,   128u }, {  122880u,   3686400ULL,  1500u },
    {  245760u,   7372800ULL,  3000u }, {  552960u,  16588800ULL,  6000u },
    {  983040u,  33177600ULL, 10000u }, { 2228224u,  66846720ULL, 12000u },
    { 2228224u, 133693440ULL, 20000u }, { 8912896u, 267386880ULL, 25000u },
    { 8912896u, 534773760ULL, 40000u },
};

/* 9003.78.0 Start tile descriptor base offsets (8 pairs of {main, aux}, stride 0x10) */
static const uint32_t g_Ave9003TileOffs[8] = {
    0x1410u, 0x1430u, 0x1490u, 0x14b0u,
    0x1510u, 0x1530u, 0x1590u, 0x15b0u,
};

/* 26A428 / 26B123 counted Start tile descriptor base offsets */
static const uint32_t g_Ave26b123TileOffs[8] = {
    0x1bb8u, 0x1bd8u, 0x1db8u, 0x1dd8u,
    0x1bf8u, 0x1c18u, 0x1df8u, 0x1e18u,
};

/* H.264 Start invariant words (26A428 / 26B123 counted layout) */
static const AVE_WORD_RUN g_Ave26b123H264Start[] = {
    AVE_W(0x3ac4u, 0x10001u),
    AVE_W(0x3820u, 1u),
    AVE_W(0x50u, 0xec000u),
    AVE_W(0x90u, 0x2u),
    AVE_W(0xb10u, 0x10000u),
    AVE_W(0xb20u, 0x10000u),
    AVE_W(0xb30u, 0x10000u),
    AVE_W(0xdb8u, 0x2u),
    AVE_W(0xfe0u, 0x2u),
    AVE_W(0x19b8u, 0x1u),
    AVE_W(0x1a00u, 0x1u),
    AVE_W(0x1a48u, 0x1u),
    AVE_W(0x1a58u, 0x4000u),
    AVE_W(0x1bb0u, 0x4u),
    AVE_W(0x1bb4u, 0x8u),
    AVE_W(0x31f0u, 0x1000u),
    AVE_W(0x320cu, 0x1eu),
    AVE_W(0x321cu, 0x36u),
    AVE_W(0x3234u, 0x8u),
    AVE_RUN(0x3248u, 4u, 0x1u),
    AVE_W(0x3258u, 0x1u),
    AVE_W(0x325cu, 0xffffffffu),
    AVE_W(0x3298u, 0x1u),
    AVE_W(0x35f4u, 0x39du),
    AVE_W(0x35f8u, 0x18u),
    AVE_W(0x3600u, 0x1eu),
    AVE_W(0x366cu, 0x3ff00000u),
    AVE_W(0x3674u, 0x3fe00000u),
    AVE_W(0x36f4u, 0xbff00000u),
    AVE_W(0x36fcu, 0xbff00000u),
    AVE_W(0x3700u, 0x1u),
    AVE_RUN(0x3714u, 3u, 0x1u),
    AVE_W(0x3728u, 0x1u),
    AVE_RUN(0x372cu, 2u, 0x1u),
    AVE_W(0x373cu, 0x7u),
    AVE_RUN(0x3780u, 2u, 0xffffffffu),
    AVE_W(0x37c0u, 0x1u),
    AVE_W(0x37c4u, 0x80800u),
    AVE_W(0x37ccu, 0x60005u),
    AVE_W(0x37d8u, 0x1000000u),
    AVE_W(0x37dcu, 0x5u),
    AVE_W(0x37e0u, 0x20100u),
    AVE_W(0x37e4u, 0x20002u),
    AVE_W(0x3810u, 0x1010100u),
    AVE_W(0x3814u, 0x1a1a0000u),
    AVE_W(0x3818u, 0xf3f3f300u),
    AVE_W(0x381cu, 0xf3f3f3f3u),
    AVE_W(0x3824u, 0xf3f30000u),
    AVE_W(0x3828u, 0xf3f3f3f3u),
    AVE_W(0x382cu, 0x1f3u),
    AVE_W(0x3834u, 0x100u),
    AVE_W(0x3838u, 0x1u),
    AVE_W(0x383cu, 0x8u),
    AVE_W(0x3848u, 0x100u),
    AVE_W(0x3860u, 0x1u),
    AVE_W(0x3864u, 0x4u),
    AVE_W(0x3874u, 0x15u),
    AVE_W(0x3884u, 0x1u),
    AVE_W(0x393cu, 0x8u),
    AVE_W(0x3aa4u, 0x1u),
    AVE_W(0x3ab0u, 0x20001u),
    AVE_W(0x3ad0u, 0x1000000u),
    AVE_W(0x3ad4u, 0x5u),
    AVE_W(0x3ad8u, 0x20100u),
    AVE_W(0x3adcu, 0x20002u),
    AVE_W(0x3b00u, 0xf3000000u),
    AVE_W(0x3b04u, 0xf3f3f3f3u),
    AVE_W(0x3b08u, 0x1f3f3u),
    AVE_W(0x3b10u, 0xf3f3f3f3u),
    AVE_W(0x3b14u, 0x1f3f3f3u),
    AVE_W(0x3b1cu, 0x1u),
};

/* HEVC Start invariant words (26A428 / 26B123 counted layout) */
static const AVE_WORD_RUN g_Ave26b123HevcStart[] = {
    AVE_W(0x3a60u, 0x01000101u),
    AVE_W(0x6530u, 0x01000000u),
    AVE_W(0x50u, 0xec000u),
    AVE_W(0x68u, 0x2u),
    AVE_W(0x90u, 0x2u),
    AVE_W(0x94u, 0x5u),
    AVE_W(0xb10u, 0x10000u),
    AVE_W(0xb20u, 0x10000u),
    AVE_W(0xb30u, 0x10000u),
    AVE_W(0xb40u, 0x10000u),
    AVE_W(0xb50u, 0x10000u),
    AVE_W(0xdb8u, 0x2u),
    AVE_W(0xdbcu, 0x5u),
    AVE_W(0xfe0u, 0x2u),
    AVE_W(0xfe4u, 0x5u),
    AVE_W(0x19b8u, 0x1u),
    AVE_W(0x19c8u, 0x4000u),
    AVE_W(0x1a00u, 0x1u),
    AVE_W(0x1a48u, 0x1u),
    AVE_W(0x1a58u, 0x4000u),
    AVE_RUN(0x1bb0u, 2u, 0x4u),
    AVE_W(0x31f0u, 0x1000u),
    AVE_W(0x320cu, 0x1eu),
    AVE_W(0x321cu, 0x36u),
    AVE_W(0x3248u, 0x2u),
    AVE_RUN(0x324cu, 4u, 0x1u),
    AVE_RUN(0x325cu, 2u, 0xffffffffu),
    AVE_W(0x3298u, 0x1u),
    AVE_W(0x35f0u, 0xau),
    AVE_W(0x35f4u, 0x39du),
    AVE_W(0x35f8u, 0x18u),
    AVE_W(0x3600u, 0x1eu),
    AVE_W(0x366cu, 0x3ff00000u),
    AVE_W(0x3674u, 0x3fe00000u),
    AVE_W(0x36dcu, 0x1u),
    AVE_RUN(0x36e0u, 2u, 0x3u),
    AVE_W(0x36e8u, 0x1eu),
    AVE_W(0x36f4u, 0xbff00000u),
    AVE_W(0x36fcu, 0xbff00000u),
    AVE_W(0x3700u, 0x1u),
    AVE_RUN(0x3714u, 3u, 0x1u),
    AVE_W(0x3728u, 0x1u),
    AVE_RUN(0x372cu, 2u, 0x1u),
    AVE_W(0x373cu, 0x7u),
    AVE_W(0x3764u, 0x4u),
    AVE_RUN(0x3780u, 2u, 0xffffffffu),
    AVE_W(0x37b8u, 0x100u),
    AVE_W(0x37bcu, 0x1u),
    AVE_W(0x37c4u, 0x4u),
    AVE_W(0x37ccu, 0x100u),
    AVE_W(0x37e4u, 0x1u),
    AVE_W(0x37e8u, 0x4u),
    AVE_RUN(0x37f8u, 2u, 0x15u),
    AVE_W(0x3800u, 0x2u),
    AVE_W(0x3804u, 0x2u),
    AVE_W(0x3808u, 0x1u),
    AVE_W(0x38c0u, 0x8u),
    AVE_W(0x3a20u, 0x10100u),
    AVE_W(0x3a2cu, 0x1u),
    AVE_W(0x3a34u, 0x1u),
    AVE_W(0x3a5cu, 0x1010001u),
    AVE_W(0x3a64u, 0x1u),
    AVE_RUN(0x3b8cu, 7u, 0x1010101u),
    AVE_W(0x3ba8u, 0x101u),
    AVE_W(0x3bbcu, 0x1010101u),
    AVE_W(0x3bc0u, 0x101u),
    AVE_RUN(0x4940u, 7u, 0x4u),
    AVE_W(0x495cu, 0x2u),
    AVE_W(0x4da0u, 0x3e9u),
    AVE_W(0x4da4u, 0x5dc0u),
    AVE_W(0x64fcu, 0x1u),
    AVE_W(0x6504u, 0x1u),
    AVE_W(0x652cu, 0x1010001u),
    AVE_W(0x6534u, 0x1u),
    AVE_W(0x66b0u, 0x1u),
    AVE_W(0x66e4u, 0x7u),
    AVE_RUN(0x66ecu, 7u, 0x4u),
    AVE_W(0x6708u, 0x2u),
    AVE_W(0x6744u, 0x2u),
    AVE_W(0x674cu, 0x3u),
    AVE_W(0x6750u, 0x1u),
    AVE_W(0x6758u, 0x1u),
    AVE_W(0x8004u, 0x100u),
    AVE_RUN(0x8008u, 2u, 0x7u),
    AVE_W(0x8010u, 0x1u),
    AVE_W(0x8018u, 0x1u),
    AVE_W(0x80a0u, 0x1u),
    AVE_W(0x80b4u, 0x100u),
    AVE_W(0x80b8u, 0x5u),
    AVE_W(0x80c0u, 0x1u),
    AVE_RUN(0x80c4u, 3u, 0x2u),
    AVE_W(0x80f4u, 0x3e9u),
    AVE_W(0x80f8u, 0x5dc0u),
    AVE_W(0x8104u, 0x101u),
    AVE_W(0x8108u, 0x1u),
    AVE_W(0x810cu, 0x3u),
    AVE_W(0x8110u, 0x5u),
    AVE_RUN(0x8114u, 3u, 0x17u),
    AVE_RUN(0x8128u, 2u, 0xbebbu),
    AVE_W(0x815cu, 0x100u),
    AVE_W(0x9de8u, 0x10000u),
    AVE_W(0x9df4u, 0x2u),
    AVE_RUN(0x9dfcu, 7u, 0xfffffff3u),
    AVE_RUN(0x9e1cu, 7u, 0xfffffff3u),
    AVE_W(0x9e3cu, 0x100u),
    AVE_W(0xa64cu, 0x10000u),
    AVE_W(0xbf10u, 0x2u),
    AVE_W(0xbf50u, 0x1u),
    AVE_RUN(0x13eacu, 2u, 0x1u),
    AVE_W(0x13eb8u, 0x1u),
};

/* H.264 Process invariant words (26A428 / 26B123 counted layout) */
static const AVE_WORD_RUN g_Ave26b123H264Process[] = {
    AVE_W(0xdc0u, 0x1u),
    AVE_W(0x1328u, 0x1eu),
    AVE_W(0x25e4u, 0x1u),
    AVE_W(0x25ecu, 0x1u),
    AVE_W(0x29dcu, 0xffffffffu),
    AVE_W(0x5660u, 0x5u),
    AVE_W(0x575cu, 0x403e0000u),
    AVE_W(0x5768u, 0xdbba00u),
    AVE_W(0x58b8u, 0x10000u),
    AVE_W(0x58c8u, 0x4000u),
};

/* HEVC Process invariant words (26A428 / 26B123 counted layout) */
static const AVE_WORD_RUN g_Ave26b123HevcProcess[] = {
    AVE_W(0x9a4u, 0x1u),
    AVE_W(0x9acu, 0x2u),
    AVE_W(0xaa8u, 0x10100u),
    AVE_W(0xb30u, 0x10000u),
    AVE_RUN(0xb38u, 2u, 0x5u),
    AVE_W(0x1568u, 0x1u),
    AVE_W(0x1ad0u, 0x1eu),
    AVE_W(0x3184u, 0xffffffffu),
    AVE_W(0x3194u, 0x1u),
    AVE_W(0x5e08u, 0x5u),
    AVE_W(0x5f04u, 0x403e0000u),
    AVE_W(0x5f10u, 0xdbba00u),
    AVE_W(0x5f48u, 0xffffffffu),
    AVE_W(0x6060u, 0x10000u),
    AVE_W(0x6070u, 0x4000u),
};

static const uint8_t g_AveH264LevelIdc[17] = {
    10u, 9u, 11u, 12u, 13u, 20u, 21u, 22u, 30u,
    31u, 32u, 40u, 41u, 42u, 50u, 51u, 52u,
};

#endif /* APPLE_AVE_IMAGE_H_ */
