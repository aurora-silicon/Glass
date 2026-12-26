/* SPDX-License-Identifier: MIT */
/*
 * Host test for AppleCodecTree.c with a small device tree made here.
 *   clang -fsanitize=address,undefined -Icommon/adt -Idrivers/AppleCodecCommon \
 *     drivers/AppleCodecCommon/tests/AppleCodecTreeTests.c drivers/AppleCodecCommon/AppleCodecTree.c -o tree-tests
 */
#include "AppleCodecTree.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t g_Tree[8192];
static uint32_t g_Bytes;
static unsigned g_Bad;

static void Expect(const char *What, uint64_t Got, uint64_t Want)
{
    if (Got != Want) {
        g_Bad++;
        printf("BAD %s: %llx, not %llx\n", What, (unsigned long long)Got, (unsigned long long)Want);
    }
}

static void Put(const void *Data, uint32_t Bytes)
{
    memcpy(g_Tree + g_Bytes, Data, Bytes);
    g_Bytes += Bytes;
}

static void Node(uint32_t Properties, uint32_t Children)
{
    Put(&Properties, 4);
    Put(&Children, 4);
}

static void Property(const char *Name, const void *Data, uint32_t Bytes)
{
    char Field[32] = { 0 };

    strncpy(Field, Name, sizeof(Field) - 1);
    Put(Field, sizeof(Field));
    Put(&Bytes, 4);
    Put(Data, Bytes);
    g_Bytes = (g_Bytes + 3u) & ~3u;
}

static void Device(uint8_t *Record, uint16_t Id, uint16_t Parent, uint16_t Offset, uint8_t Base, int Virtual)
{
    memset(Record, 0, 48);
    Record[0] = Virtual ? 0x10 : 0;
    memcpy(Record + 4, &Parent, 2);
    memcpy(Record + 16, &Offset, 2);
    Record[18] = Base;
    memcpy(Record + 26, &Id, 2);
}

static void Build(int PsRegs)
{
    const uint64_t Ranges[] = { 0x80000000, 0x280000000, 0x80000000, 0x100000000, 0x300000000, 0x200000000 };
    const uint64_t Pmgr[] = { 0x80700000, 0x1000, 0x88280000, 0x1000 };
    const uint64_t Engine[] = { 0x101000000, 0x4000, 0x100000000, 0x1000000, 0x900000000, 0x4000 };
    const uint32_t Gates[] = { 0x14c, 0x50 }, Clock = 0x50;
    uint8_t Devices[7][48];

    g_Bytes = 0;
    Device(Devices[0], 0x40, 0x39, 0x2a0, 0, 0);
    Device(Devices[1], 0x14c, 0x40, 0, 0, 1);
    Device(Devices[2], 0x50, 0x41, 0x320, 0, 0);
    Device(Devices[3], 0x60, 0, 0x10, 1, 0);            /* on a page this code does not know */
    Device(Devices[4], 0x61, 0x61, 0, 0, 1);            /* its own parent */
    Device(Devices[5], 0x62, 0, 0x1000, 0, 0);          /* behind the end */
    Device(Devices[6], 0x63, 0x70, 0, 0, 1);            /* no such parent */
    Node(1, 1);
    Property("name", "device-tree", 12);
    Node(2, 3);
    Property("name", "arm-io", 7);
    Property("ranges", Ranges, sizeof(Ranges));
    Node(PsRegs ? 4 : 3, 0);
    Property("name", "pmgr", 5);
    Property("reg", Pmgr, sizeof(Pmgr));
    Property("devices", Devices, sizeof(Devices));
    if (PsRegs) {
        Property("ps-regs", Gates, 8);
    }
    Node(4, 0);
    Property("name", "apr", 4);
    Property("reg", Engine, sizeof(Engine));
    Property("clock-gates", &Clock, 4);
    Property("power-gates", Gates, sizeof(Gates));
    Node(2, 0);
    Property("name", "apr2", 5);
    Property("clock-gates", &Clock, 4);
}

int main(void)
{
    CODEC_TREE_NODE Found;
    uint32_t i, k;

    Build(0);
    Expect("node", (uint64_t)CodecTreeNode(g_Tree, g_Bytes, "apr", &Found), 1);
    Expect("windows", Found.Windows, 3);
    Expect("first window", CodecTreeWindow(&Found, 0, 0x4000), 0x301000000);
    Expect("second window", CodecTreeWindow(&Found, 1, 0x1000000), 0x300000000);
    Expect("window too short", CodecTreeWindow(&Found, 0, 0x4001), 0);
    Expect("window in no range", CodecTreeWindow(&Found, 2, 4), 0);
    Expect("window not there", CodecTreeWindow(&Found, 3, 4), 0);
    Expect("gates", Found.Gates, 2);
    Expect("power gates go first", Found.Gate[0], 0x14c);
    Expect("switch of the parent", CodecTreePower(g_Tree, g_Bytes, 0x14c), 0x2807002a0);
    Expect("own switch", CodecTreePower(g_Tree, g_Bytes, 0x50), 0x280700320);
    Expect("unknown page", CodecTreePower(g_Tree, g_Bytes, 0x60), 0);
    Expect("circle", CodecTreePower(g_Tree, g_Bytes, 0x61), 0);
    Expect("behind the end", CodecTreePower(g_Tree, g_Bytes, 0x62), 0);
    Expect("lost parent", CodecTreePower(g_Tree, g_Bytes, 0x63), 0);
    Expect("unknown gate", CodecTreePower(g_Tree, g_Bytes, 0x99), 0);
    Expect("node without registers", (uint64_t)CodecTreeNode(g_Tree, g_Bytes, "apr2", &Found), 0);
    Expect("no node", (uint64_t)CodecTreeNode(g_Tree, g_Bytes, "ap", &Found), 0);

    /* Cut and damaged trees: the sanitizer sees a read outside. */
    srand(1);
    for (i = 0; i < 50000u; i++) {
        const uint32_t Bytes = (i & 3u) ? g_Bytes : (uint32_t)rand() % g_Bytes;
        uint8_t *Copy = malloc(Bytes + 1u);

        memcpy(Copy, g_Tree, Bytes);
        for (k = 0; Bytes != 0u && k < 1u + i % 9u; k++) {
            Copy[(uint32_t)rand() % Bytes] = (uint8_t)rand();
        }
        Copy = realloc(Copy, Bytes ? Bytes : 1u);
        (void)CodecTreeNode(Copy, Bytes, "apr", &Found);
        (void)CodecTreePower(Copy, Bytes, 0x14c);
        free(Copy);
    }

    Build(1);
    Expect("other layout", CodecTreePower(g_Tree, g_Bytes, 0x50), 0);
    printf("%s, %u wrong\n", g_Bad ? "FAIL" : "PASS", g_Bad);
    return g_Bad != 0u;
}
