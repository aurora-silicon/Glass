/* SPDX-License-Identifier: MIT */
/*
 * Where an engine is, read from the Apple device tree of the Mac it runs on:
 * the register windows of a node below /arm-io and the power switch behind
 * its gate. No Windows types here, so that the same code is tested on a host.
 */
#ifndef APPLE_CODEC_TREE_H
#define APPLE_CODEC_TREE_H

#include <stdint.h>

#define CODEC_TREE_WINDOWS      24u
#define CODEC_TREE_GATES        4u

typedef struct _CODEC_TREE_NODE {
    uint32_t Windows;
    uint32_t Gates;
    uint64_t Address[CODEC_TREE_WINDOWS];       /* as the CPU sees it; 0: in no range of /arm-io */
    uint64_t Bytes[CODEC_TREE_WINDOWS];
    uint32_t Gate[CODEC_TREE_GATES];
} CODEC_TREE_NODE;

/* 1 when /arm-io/<Name> is there and has registers. */
int CodecTreeNode(const uint8_t *Tree, uint32_t Bytes, const char *Name, CODEC_TREE_NODE *Node);

/* Address of a node's window, 0 when it is not there or shorter than Bytes. */
uint64_t CodecTreeWindow(const CODEC_TREE_NODE *Node, uint32_t Number, uint64_t Bytes);

/* Physical address of the power switch behind a gate, 0: unknown. A gate without a switch of its own has its parent's. */
uint64_t CodecTreePower(const uint8_t *Tree, uint32_t Bytes, uint32_t Gate);

#endif
