/* SPDX-License-Identifier: MIT */
#pragma once
/* What the N1's firmware is told about its second interface, AWDL: the bytes of
 * the commands that start it and keep it running. The interface is its own master;
 * it knows no other device yet.
 *
 * No Windows calls and no locks. The driver's order:
 *
 *   CenAwdlDefaults  with the answer to command 8, once per firmware load
 *   Address, Country set by the driver
 *   CenAwdlFollow    whenever the station's channel may have changed
 *   CenAwdlBuild     for each command
 *
 * Entries of a command are a 16-bit tag, a 16-bit length and the value, without
 * padding; entries of a frame template have an 8-bit type instead of the tag.
 * Everything is little endian. */
#include <stdint.h>

#define CEN_AWDL_SLOTS 16u       /* of the channel sequence */
#define CEN_AWDL_REFRESH_MS 3150u /* the firmware wants its values again this often */
#define CEN_AWDL_ROOM 512u       /* for CenAwdlBuild; the templates, its longest, take 312 */

typedef struct _CEN_AWDL {
    uint8_t Address[6];  /* of the interface */
    uint8_t Country[2];
    uint8_t Peers;       /* how many the firmware can have; 0: it has no such interface */
    uint8_t Master;      /* the channel its master-indication frames go out on */
    uint8_t Slots[CEN_AWDL_SLOTS]; /* a channel each; 0 leaves the time to the station */
    /* From the firmware's start values, or the ones used without them. */
    uint8_t Flags, Id[2], Reserved;
    uint8_t Timing[43], Periods[20];
    uint8_t Mark[39], MarkLength;
    uint8_t Vht[16], VhtLength;
} CEN_AWDL;

enum {
    CenAwdlStart,    /* command 2 */
    /* command 12, each */
    CenAwdlSequence,
    CenAwdlConstant,
    CenAwdlFrames,
    CenAwdlElection,
    CenAwdlPeriods
};

#ifdef __cplusplus
extern "C" {
#endif
/* Clears Address and Country. */
void CenAwdlDefaults(CEN_AWDL *A, const uint8_t *Reply, uint32_t Size);
/* Station: its channel, 0 without a link. 1 if this changed the sequence. */
int CenAwdlFollow(CEN_AWDL *A, uint8_t Station);
uint32_t CenAwdlBuild(const CEN_AWDL *A, unsigned What, uint8_t Out[CEN_AWDL_ROOM]);
#ifdef __cplusplus
}
#endif
