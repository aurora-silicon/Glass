/* SPDX-License-Identifier: MIT */
#include "CentauriAwdl.h"
#include <string.h>

#define AWDL_METRIC 65u          /* in the election of the master */
#define AWDL_MASTER_PERIOD 110u  /* between two sync frames of a master */
#define AWDL_MARK_HEAD 39u       /* of 0xff04; the channels follow */

static uint32_t Get16(const uint8_t *P) { return P[0] | ((uint32_t)P[1] << 8); }

/* The first entry Tag with a length from Least to Most, or NULL. */
static const uint8_t *AwdlFind(const uint8_t *P, uint32_t Size, uint32_t Tag, uint32_t Least, uint32_t Most, uint32_t *Length) {
    while (Size >= 4u) {
        uint32_t length = Get16(P + 2);
        if (length > Size - 4u) break;
        if (Get16(P) == Tag && length >= Least && length <= Most) { *Length = length; return P + 4; }
        P += 4u + length; Size -= 4u + length;
    }
    return NULL;
}

void CenAwdlDefaults(CEN_AWDL *A, const uint8_t *Reply, uint32_t Size) {
    static const uint8_t network[6] = {0x00, 0x25, 0x00, 0xff, 0x94, 0x73}, none[6];
    const uint8_t *v;
    uint32_t length;
    memset(A, 0, sizeof(*A));
    A->Periods[2] = 16; A->Periods[4] = 4; A->Periods[5] = 3;
    if ((v = AwdlFind(Reply, Size, 0xfe09u, 1, 0xffffu, &length)) != NULL) A->Peers = v[0];
    if ((v = AwdlFind(Reply, Size, 0xff05u, 20, 0xffffu, &length)) != NULL) {
        A->Flags = v[0]; A->Id[0] = v[1]; A->Id[1] = v[2]; A->Reserved = v[4];
    }
    if ((v = AwdlFind(Reply, Size, 0xfe00u, 44, 0xffffu, &length)) != NULL) memcpy(A->Timing, v, sizeof(A->Timing));
    if ((v = AwdlFind(Reply, Size, 0xfe01u, 20, 0xffffu, &length)) != NULL) memcpy(A->Periods, v, sizeof(A->Periods));
    if ((v = AwdlFind(Reply, Size, 0xff04u, 4, 72, &length)) != NULL) {
        A->MarkLength = (uint8_t)(length < AWDL_MARK_HEAD ? length : AWDL_MARK_HEAD);
        memcpy(A->Mark, v, A->MarkLength);
    }
    if ((v = AwdlFind(Reply, Size, 0x00bfu, 2, sizeof(A->Vht), &length)) != NULL && v[0] == 191) {
        A->VhtLength = (uint8_t)length;
        memcpy(A->Vht, v, length);
    }
    A->Timing[1] = 0xba; A->Timing[2] = A->Timing[3] = 0;
    A->Timing[8] = 1;  /* synchronize */
    A->Timing[9] = 2;  /* with whoever wins the election */
    A->Timing[16] = 0; /* no other master's times follow */
    A->Periods[0] = A->Periods[1] = 1; /* master-indication and sync frames on */
    if (!memcmp(A->Periods + 6, none, sizeof(none))) memcpy(A->Periods + 6, network, sizeof(network));
    A->Periods[12] = AWDL_MASTER_PERIOD; A->Periods[13] = A->Periods[14] = A->Periods[15] = 0;
    (void)CenAwdlFollow(A, 0);
}

/* The lower channel of a 40-MHz pair in the 5-GHz band. */
static int AwdlLower(uint8_t Channel) {
    return (Channel >= 36 && Channel <= 140 && (Channel - 36) % 8 == 0) || Channel == 149 || Channel == 157;
}

/* The radio is on one channel at a time. So a station in the 2.4-GHz band gives
 * the sequence its channel; with one on a 5-GHz channel that a sequence can have,
 * only slot 8 goes to channel 6, where idle neighbours listen. Without either:
 * channels 6 and 149, and four slots for the station. */
int CenAwdlFollow(CEN_AWDL *A, uint8_t Station) {
    uint8_t slots[CEN_AWDL_SLOTS], master = 6;
    unsigned i;
    int changed;
    if (Station && Station <= 14) master = Station;
    for (i = 0; i < CEN_AWDL_SLOTS; ++i) {
        if (AwdlLower(Station)) slots[i] = i == 8 ? 6 : Station;
        else if (!(i & 4)) slots[i] = master;
        else slots[i] = i >= 12 && master != Station ? 149 : 0;
    }
    changed = A->Master != master || memcmp(A->Slots, slots, sizeof(slots)) != 0;
    A->Master = master;
    memcpy(A->Slots, slots, sizeof(slots));
    return changed;
}

/* ------------------------------------------------------------- building */
typedef struct _AWDL_OUT { uint8_t *At; } AWDL_OUT;
static void Put(AWDL_OUT *O, const void *P, uint32_t Size) { memcpy(O->At, P, Size); O->At += Size; }
static void Put8(AWDL_OUT *O, uint32_t V) { *O->At++ = (uint8_t)V; }
static void Put16(AWDL_OUT *O, uint32_t V) { Put8(O, V); Put8(O, V >> 8); }
static void Put32(AWDL_OUT *O, uint32_t V) { Put16(O, V); Put16(O, V >> 16); }
static void Zeros(AWDL_OUT *O, uint32_t Size) { memset(O->At, 0, Size); O->At += Size; }
static void Entry(AWDL_OUT *O, uint32_t Tag, uint32_t Length) { Put16(O, Tag); Put16(O, Length); }
static void AirEntry(AWDL_OUT *O, uint32_t Type, uint32_t Length) { Put8(O, Type); Put16(O, Length); }

static void PutElection(AWDL_OUT *O, const CEN_AWDL *A) {
    Entry(O, 0xff05u, 19);
    Put8(O, A->Flags); Put(O, A->Id, 2);
    Put8(O, 0); /* distance from the top master, which is this interface */
    Put8(O, A->Reserved);
    Put(O, A->Address, 6); Put32(O, AWDL_METRIC);
    Put32(O, AWDL_METRIC);
}
static void PutTiming(AWDL_OUT *O, const CEN_AWDL *A) {
    Entry(O, 0xfe00u, sizeof(A->Timing));
    Put(O, A->Timing, 10); Put(O, A->Address, 6); Put(O, A->Timing + 16, sizeof(A->Timing) - 16);
}
static void PutPeriods(AWDL_OUT *O, const CEN_AWDL *A) {
    Entry(O, 0xfe01u, sizeof(A->Periods));
    Put(O, A->Periods, sizeof(A->Periods));
}
/* The firmware's own value with the channels behind it. One that is too short for
 * that goes back as it came, and is left out if there was none. */
static void PutMark(AWDL_OUT *O, const CEN_AWDL *A) {
    uint8_t *value = O->At + 4;
    unsigned i;
    if (!A->MarkLength) return;
    Entry(O, 0xff04u, A->MarkLength < AWDL_MARK_HEAD ? A->MarkLength : AWDL_MARK_HEAD + 2u * CEN_AWDL_SLOTS);
    Put(O, A->Mark, A->MarkLength);
    value[3] = A->Master;
    if (A->MarkLength < AWDL_MARK_HEAD) return;
    memset(value + 17, 3, 4);
    value[34] = 1;
    for (i = 0; i < CEN_AWDL_SLOTS; ++i) {
        uint8_t c = A->Slots[i];
        if (AwdlLower(c)) { Put8(O, 0x1d); Put8(O, c + 2u); } /* 40 MHz: the channel between the two */
        else if (c && c <= 14) { Put8(O, 0x2b); Put8(O, c); }
        else Put16(O, 0);
    }
}
static void PutSequence(AWDL_OUT *O, const CEN_AWDL *A) {
    unsigned i;
    Entry(O, 0xff12u, 6 + 2 * CEN_AWDL_SLOTS);
    Put8(O, CEN_AWDL_SLOTS - 1); Put8(O, 3); Put8(O, 0); Put8(O, 3); Put16(O, 0xffff);
    for (i = 0; i < CEN_AWDL_SLOTS; ++i) {
        uint8_t c = A->Slots[i];
        Put8(O, c); Put8(O, !c ? 0 : c <= 14 ? 81u : 128u); /* its operating class */
    }
}
/* What the firmware appends to the frames it sends: to the sync frames, or to the
 * master-indication frames. */
static void PutFrame(AWDL_OUT *O, const CEN_AWDL *A, uint32_t Tag, int Indication) {
    static const uint8_t ht[20] = {0, 0, 0x6f, 0x88, 0x1b, 0xff, 0xff, 0, 0, 0, 0, 0, 0, 0, 0, 0x96, 0, 1, 0, 0};
    uint8_t *head = O->At;
    uint32_t map = 0;
    unsigned i;
    O->At += 4;
    if (!Indication) { AirEntry(O, 0x06, 9); Zeros(O, 9); } /* no services */
    AirEntry(O, 0x18, 40); /* the election: top master, parent, distance, metrics */
    Put(O, A->Address, 6); Put(O, A->Address, 6); Zeros(O, 4); Put32(O, 0);
    Put32(O, AWDL_METRIC); Put32(O, AWDL_METRIC); Zeros(O, 12);
    for (i = 0; i < CEN_AWDL_SLOTS; ++i) map |= A->Slots[i] == 6 ? 1u : A->Slots[i] == 44 ? 2u : A->Slots[i] == 149 ? 4u : 0u;
    AirEntry(O, 0x0c, 47); /* the data path: which fields are valid, country, common channels, address */
    Put16(O, 0xab23u); Put(O, A->Country, 2); Put8(O, 0); Put16(O, map ? map : 1u); Zeros(O, 8);
    Put(O, A->Address, 6); Put16(O, 4); Zeros(O, 4); Put16(O, 0x21); Zeros(O, 18);
    AirEntry(O, 0x07, sizeof(ht)); Put(O, ht, sizeof(ht));
    if (A->VhtLength) { AirEntry(O, 0x11, A->VhtLength); Put(O, A->Vht, A->VhtLength); }
    AirEntry(O, 0x15, 2); Put8(O, 0xa2); Put8(O, 1); /* protocol version */
    if (Indication) { AirEntry(O, 0x06, 9); Zeros(O, 9); }
    {
        AWDL_OUT h = {head};
        Entry(&h, Tag, (uint32_t)(O->At - head) - 4u);
    }
}

uint32_t CenAwdlBuild(const CEN_AWDL *A, unsigned What, uint8_t Out[CEN_AWDL_ROOM]) {
    AWDL_OUT o = {Out};
    switch (What) {
    case CenAwdlStart:
        Put16(&o, 0x0602); Zeros(&o, 3);
        Entry(&o, 0xfe08u, 3); Zeros(&o, 3);
        PutElection(&o, A); PutTiming(&o, A); PutPeriods(&o, A); PutMark(&o, A);
        break;
    case CenAwdlSequence: PutSequence(&o, A); PutMark(&o, A); break;
    case CenAwdlConstant: Entry(&o, 0xfe0au, 2); Put8(&o, 0x6e); Put8(&o, 1); break;
    case CenAwdlFrames: PutFrame(&o, A, 0xfe02u, 0); PutFrame(&o, A, 0xfe03u, 1); break;
    case CenAwdlElection: PutElection(&o, A); PutTiming(&o, A); PutMark(&o, A); break;
    case CenAwdlPeriods: PutPeriods(&o, A); PutMark(&o, A); break;
    default: break;
    }
    return (uint32_t)(o.At - Out);
}
