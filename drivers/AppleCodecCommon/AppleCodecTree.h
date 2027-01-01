/* SPDX-License-Identifier: MIT */
/*
 * Where an engine is, read from the Apple device tree of the Mac it runs on:
 * the register windows of a node below /arm-io, its DART generation, and the
 * power switches (plus parent chains) behind its gates across M1-M5 PMGR1
 * layouts (ps-regs, ps-groups, u8/u16 IDs, multi-bank reg, multi-die).
 * PMGR2 (M6 / T8152) fails closed until PSD service resolution is wired.
 *
 * Pure C11 with no Windows types here, so the exact same code runs in kernel
 * drivers and host E2E tests.
 */
#ifndef APPLE_CODEC_TREE_H
#define APPLE_CODEC_TREE_H

#include <stdint.h>

#include "AppleDartCommon.h"

#define CODEC_TREE_WINDOWS          24u
#define CODEC_TREE_GATES            4u
#define CODEC_TREE_COMPAT_MAX       64u
#define CODEC_TREE_POWER_CHAIN_MAX  16u
#define CODEC_TREE_DART_MIN_BYTES   0x4000u
#define CODEC_TREE_DART_MAX_BYTES   0x100000u

typedef struct _CODEC_TREE_NODE {
    uint32_t Windows;
    uint32_t Gates;
    uint32_t HardwareVersion;                   /* 0 if absent */
    uint32_t DartGen;                           /* enum apple_dart_gen from compatible */
    uint64_t Address[CODEC_TREE_WINDOWS];       /* as the CPU sees it; 0: in no range of /arm-io */
    uint64_t Bytes[CODEC_TREE_WINDOWS];
    uint32_t Gate[CODEC_TREE_GATES];
    char Compatible[CODEC_TREE_COMPAT_MAX];     /* first compatible string, NUL-terminated */
} CODEC_TREE_NODE;

/*
 * Resolved hardware placement for one codec block (one engine or shared engine
 * group, its DART, and its PMGR power switches + parent domains).
 *
 * Power and SecondPower hold exact 4-byte-aligned physical addresses of the
 * PMGR PS registers (NOT restricted to a single 4 KiB page or single PMGR bank).
 * Parents[0..ParentCount-1] lists unique non-virtual ancestor PS registers in
 * parent-first order that must be ensured ACTIVE before powering on Power or
 * SecondPower, and must never be powered off by this driver.
 */
typedef struct _CODEC_PLACE {
    uint64_t Power;                             /* exact PA of Gate[0] PS reg */
    uint64_t SecondPower;                       /* exact PA of Gate[1] PS reg, 0: none */
    uint32_t ParentCount;
    uint64_t Parents[CODEC_TREE_POWER_CHAIN_MAX];
    uint32_t DartGen;                           /* enum apple_dart_gen */
    uint32_t DartBytes;
    uint64_t Dart;
} CODEC_PLACE;

/* 1 when /arm-io/<Name> is there and has registers. */
int CodecTreeNode(const uint8_t *Tree, uint32_t Bytes, const char *Name, CODEC_TREE_NODE *Node);

/* Tries candidate node names under /arm-io in order; returns 1 on first match. */
int CodecTreeFirstNode(const uint8_t *Tree, uint32_t Bytes, const char *const *Names, uint32_t NameCount,
                       CODEC_TREE_NODE *Node, uint32_t *MatchedIndex);

/* Address of a node's window, 0 when it is not there or shorter than Bytes. */
uint64_t CodecTreeWindow(const CODEC_TREE_NODE *Node, uint32_t Number, uint64_t Bytes);

/*
 * Physical address of the power switch behind a gate, 0: unknown/invalid.
 * Supports PMGR1 ps-regs (M1-M4 base, u8 & u16 IDs), PMGR1 ps-groups (M4 Pro-M5
 * Pro/Max), multi-bank PMGR reg arrays, and multi-die gate IDs (bits 31:28).
 * Virtual wrappers resolve through parent[0]. PMGR2 (M6 / T8152) peripheral
 * gates use PSD service IDs rather than pmgr-child/devices IDs and fail closed
 * (returning 0) until native PMGR2 PSD resolution is implemented.
 */
uint64_t CodecTreePower(const uint8_t *Tree, uint32_t Bytes, uint32_t Gate);

/*
 * Resolves a gate into an ordered parent-first chain of physical PMGR PS
 * register addresses: [ancestor_0, ..., ancestor_{k-1}, target_switch].
 * Returns the number of entries written (>= 1 on success, 0 on failure).
 * The final entry OutAddresses[Count - 1] is always the target's own switch
 * (identical to CodecTreePower).
 */
uint32_t CodecTreePowerChain(const uint8_t *Tree, uint32_t Bytes, uint32_t Gate,
                             uint64_t *OutAddresses, uint32_t MaxAddresses);

/*
 * Resolves /arm-io/<Engine> and /arm-io/<Dart> into Node and Place.
 * Returns 1 on success, 0 if any required node, DART aperture/compatible, or
 * primary power switch is missing or invalid. If the engine advertises a second
 * power gate (Node->Gates > 1), it is resolved into Place->SecondPower even when
 * it lies on a different 4 KiB page or different PMGR bank from Place->Power.
 */
int CodecTreeResolvePlace(const uint8_t *Tree, uint32_t Bytes, const char *Engine, const char *Dart,
                          CODEC_TREE_NODE *Node, CODEC_PLACE *Place);

#endif
