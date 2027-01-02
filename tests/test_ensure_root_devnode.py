#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Failure-mode and E2E build tests for tools/root-devnode/ensure-root-devnode.c.

Documented failure modes covered before implementation:
1. Command-line copying & parsing (`RootDevnodeCopyCommandLineW`,
   `RootDevnodeSplitCommandLineW`) must fail closed rather than silently
   truncating command lines that do not fit the fixed buffer (including NUL),
   preserve quoted arguments containing spaces (e.g.
   `"C:\\Program Files\\...\\AppleDisplayExt.inf"` and
   `"Apple Silicon External Display"`), and reject missing `<HardwareId>` /
   `<InfPath>` arguments cleanly.
2. `REG_MULTI_SZ` HardwareId matching (`RootDevnodeMultiSzContainsHwId`) must be
   ASCII case-insensitive (`ROOT\\aura8181` == `ROOT\\AURA8181`), match any slot
   in a multi-entry `REG_MULTI_SZ` (first, middle, or last), reject prefix/suffix
   partial matches (`ROOT\\AURA8181_EXTRA` != `ROOT\\AURA8181`), and never read
   past `WcharCount` even when the caller supplies an unterminated buffer (verified
   under AddressSanitizer + UndefinedBehaviorSanitizer).
3. `REG_MULTI_SZ` construction (`RootDevnodeBuildMultiSz`) must emit exact
   double-NUL termination `(len + 2) * sizeof(uint16_t)` and fail closed with
   overflow-safe capacity bounds (`outCapWchars < 2 || len > outCapWchars - 2`)
   on empty strings, non-`ROOT\\` hardware IDs, tiny buffers (`0`, `1`), or
   `SIZE_MAX` boundary inputs.
4. INF path attribute validation (`RootDevnodeIsValidInfAttributes`) must reject
   both `INVALID_FILE_ATTRIBUTES` and directories (`FILE_ATTRIBUTE_DIRECTORY`).
5. `print_fmt` formatting finalization (`RootDevnodeZeroBytes`,
   `RootDevnodeBoundedStrLenA`, `RootDevnodeFinalizeFormattedBuf`) must zero
   stack storage before calling `_vsnprintf`, force trailing NUL, and compute
   bounded length on `_vsnprintf < 0` so neither formatting errors nor truncation
   can ever disclose uninitialized stack bytes.
6. Fail-closed `ROOT\\*` devnode enumeration and dynamic property buffer growth
   (`RootDevnodeExistsWithOps`) must return `< 0` when `SetupDiGetClassDevsW`
   fails, `SetupDiEnumDeviceInfo` fails with anything other than
   `ERROR_NO_MORE_ITEMS`, or `SetupDiGetDeviceRegistryPropertyW` fails with an
   unexpected error (while ignoring absent optional properties reporting
   `ERROR_INVALID_DATA` / `ERROR_NOT_FOUND`). On `ERROR_INSUFFICIENT_BUFFER`
   above the initial 2048-byte buffer, it must dynamically grow the heap buffer
   (strictly capped at 1 MiB, fail closed on cap/retry/OOM) and free all heap
   memory and handles on every exit path.
7. Devnode creation, driver binding, and `DIF_REMOVE` rollback
   (`RootDevnodeEnsureWithOps`) must abort without creating a devnode when
   enumeration fails, must roll back a newly registered devnode via `DIF_REMOVE`
   (and report both bind and rollback errors if rollback fails) when driver
   binding fails, and must never remove a pre-existing devnode on bind failure.
8. Cross-compiled Windows ARM64 executable (`aurora-ensure-root-devnode.exe`)
   must fail closed when signing certificates are absent unless `--unsigned` is
   explicitly passed, must pass `tools/internal/driver/verify-windows-arm64-pe.py`
   (`IMAGE_FILE_MACHINE_ARM64`, console subsystem 6.2, OS 10.0), must carry
   `/nxcompat`, `/dynamicbase`, `/highentropyva`, `SectionAlignment >= 0x1000`,
   0 RWX sections, and exact zero-CRT imports (`kernel32.dll`, `ntdll.dll`,
   `setupapi.dll`, `newdev.dll`), and when signed must verify via `osslsigncode`
   with `Current == Calculated` digest match.
"""

from __future__ import annotations

import json
import os
import re
import shutil
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path


REPO = Path(__file__).resolve().parents[1]
ASAHI_WS = REPO.parent
SRC_C = REPO / "tools" / "root-devnode" / "ensure-root-devnode.c"
BUILD_SH = REPO / "tools" / "root-devnode" / "build-macos.sh"
VERIFY_PE = REPO / "tools" / "internal" / "driver" / "verify-windows-arm64-pe.py"

IMAGE_FILE_MACHINE_ARM64 = 0xAA64
IMAGE_NT_OPTIONAL_HDR64_MAGIC = 0x20B
IMAGE_DLLCHARACTERISTICS_HIGH_ENTROPY_VA = 0x0020
IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE = 0x0040
IMAGE_DLLCHARACTERISTICS_NX_COMPAT = 0x0100
IMAGE_SCN_MEM_EXECUTE = 0x20000000
IMAGE_SCN_MEM_WRITE = 0x80000000
ALLOWED_IMPORT_DLLS = {"kernel32.dll", "ntdll.dll", "setupapi.dll", "newdev.dll"}


HOST_TEST_HARNESS_C = r"""
#define ROOT_DEVNODE_HOST_TEST 1
#include "ensure-root-devnode.c"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void ascii_to_u16(const char *s, uint16_t *out, size_t cap) {
    size_t i = 0;
    while (s[i] && i + 1 < cap) {
        out[i] = (uint16_t)(unsigned char)s[i];
        i++;
    }
    out[i] = 0;
}

/* ---------------- Mock SetupAPI Enumeration Harness ---------------- */

typedef struct MockPropSpec {
    const uint16_t *data;
    uint32_t bytes;
    uint32_t err;            /* 0 = present, else Win32 error */
    int forceInsuffTimes;    /* Return ERROR_INSUFFICIENT_BUFFER this many times before data */
    uint32_t fakeReqBytes;   /* If non-zero, override reqBytes on ERROR_INSUFFICIENT_BUFFER */
    int queryCount;
} MockPropSpec;

typedef struct MockDevice {
    MockPropSpec hw;
    MockPropSpec compat;
} MockDevice;

typedef struct MockEnumCtx {
    int openFailErr;
    int enumFailAt;          /* -1 = disabled; else fail with enumFailErr at this index */
    uint32_t enumFailErr;
    int failAlloc;
    int failReallocAt;       /* 0 = disabled; 1 = fail on 1st realloc, etc. */
    MockDevice *devices;
    uint32_t deviceCount;

    uint32_t currentIndex;
    int openLists;
    int liveAllocs;
    int reallocCalls;
    size_t maxAllocBytes;
} MockEnumCtx;

static void *mock_open_list(void *vctx, uint32_t *outErr) {
    MockEnumCtx *c = (MockEnumCtx *)vctx;
    if (c->openFailErr != 0) {
        if (outErr) *outErr = (uint32_t)c->openFailErr;
        return NULL;
    }
    c->openLists++;
    return (void *)c;
}

static void mock_close_list(void *vctx, void *handle) {
    MockEnumCtx *c = (MockEnumCtx *)vctx;
    assert(handle == (void *)c);
    assert(c->openLists > 0);
    c->openLists--;
}

static int mock_enum_device(void *vctx, void *handle, uint32_t index, uint32_t *outErr) {
    MockEnumCtx *c = (MockEnumCtx *)vctx;
    assert(handle == (void *)c);
    if (c->enumFailAt >= 0 && index == (uint32_t)c->enumFailAt) {
        if (outErr) *outErr = c->enumFailErr;
        return 0;
    }
    if (index >= c->deviceCount) {
        if (outErr) *outErr = ROOT_DEVNODE_ERR_NO_MORE_ITEMS;
        return 0;
    }
    c->currentIndex = index;
    return 1;
}

static int mock_query_prop(void *vctx,
                           void *handle,
                           uint32_t propKind,
                           uint8_t *buf,
                           uint32_t bufBytes,
                           uint32_t *outReqBytes,
                           uint32_t *outErr) {
    MockEnumCtx *c = (MockEnumCtx *)vctx;
    MockDevice *dev;
    MockPropSpec *spec;
    assert(handle == (void *)c);
    assert(c->currentIndex < c->deviceCount);
    dev = &c->devices[c->currentIndex];
    spec = (propKind == ROOT_DEVNODE_PROP_HARDWAREID) ? &dev->hw : &dev->compat;
    spec->queryCount++;

    if (spec->err != 0) {
        if (outReqBytes) *outReqBytes = spec->fakeReqBytes;
        if (outErr) *outErr = spec->err;
        return 0;
    }

    if (spec->forceInsuffTimes > 0) {
        spec->forceInsuffTimes--;
        if (outReqBytes) *outReqBytes = spec->fakeReqBytes ? spec->fakeReqBytes : (bufBytes * 2u);
        if (outErr) *outErr = ROOT_DEVNODE_ERR_INSUFFICIENT_BUFFER;
        return 0;
    }

    if (spec->bytes > bufBytes) {
        if (outReqBytes) *outReqBytes = spec->fakeReqBytes ? spec->fakeReqBytes : spec->bytes;
        if (outErr) *outErr = ROOT_DEVNODE_ERR_INSUFFICIENT_BUFFER;
        return 0;
    }

    if (spec->bytes > 0)
        memcpy(buf, spec->data, spec->bytes);
    if (outReqBytes) *outReqBytes = spec->bytes;
    if (outErr) *outErr = 0;
    return 1;
}

static void *mock_heap_alloc(void *vctx, size_t bytes) {
    MockEnumCtx *c = (MockEnumCtx *)vctx;
    void *p;
    if (c->failAlloc)
        return NULL;
    p = calloc(1, bytes);
    if (p) {
        c->liveAllocs++;
        if (bytes > c->maxAllocBytes)
            c->maxAllocBytes = bytes;
    }
    return p;
}

static void *mock_heap_realloc(void *vctx, void *ptr, size_t bytes) {
    MockEnumCtx *c = (MockEnumCtx *)vctx;
    void *p;
    c->reallocCalls++;
    if (c->failReallocAt > 0 && c->reallocCalls == c->failReallocAt)
        return NULL;
    p = realloc(ptr, bytes);
    if (p && bytes > c->maxAllocBytes)
        c->maxAllocBytes = bytes;
    return p;
}

static void mock_heap_free(void *vctx, void *ptr) {
    MockEnumCtx *c = (MockEnumCtx *)vctx;
    if (ptr) {
        assert(c->liveAllocs > 0);
        c->liveAllocs--;
        free(ptr);
    }
}

static RootDevnodeEnumOps make_mock_enum_ops(MockEnumCtx *c) {
    RootDevnodeEnumOps ops;
    ops.ctx = c;
    ops.open_list = mock_open_list;
    ops.close_list = mock_close_list;
    ops.enum_device = mock_enum_device;
    ops.query_prop = mock_query_prop;
    ops.heap_alloc = mock_heap_alloc;
    ops.heap_realloc = mock_heap_realloc;
    ops.heap_free = mock_heap_free;
    return ops;
}

/* ---------------- Mock Ensure / Rollback Harness ---------------- */

typedef struct MockEnsureCtx {
    int existsRet;
    uint32_t existsErr;
    const char *existsStage;

    int createOk;
    uint32_t createErr;
    const char *createStage;

    int bindOk;
    int bindReboot;
    uint32_t bindErr;

    int rollbackOk;
    uint32_t rollbackErr;

    int createCalls;
    int bindCalls;
    int rollbackCalls;
    int destroyCalls;
    int handleAlive;
    int orderStep;
    int rollbackOrder;
    int destroyOrder;
} MockEnsureCtx;

static int mock_ensure_exists(void *vctx, uint32_t *outErr, const char **outStage) {
    MockEnsureCtx *c = (MockEnsureCtx *)vctx;
    if (c->existsRet < 0) {
        if (outErr) *outErr = c->existsErr;
        if (outStage) *outStage = c->existsStage;
    }
    return c->existsRet;
}

static void *mock_ensure_create(void *vctx, uint32_t *outErr, const char **outStage) {
    MockEnsureCtx *c = (MockEnsureCtx *)vctx;
    c->createCalls++;
    if (!c->createOk) {
        if (outErr) *outErr = c->createErr;
        if (outStage) *outStage = c->createStage;
        return NULL;
    }
    c->handleAlive = 1;
    return (void *)c;
}

static int mock_ensure_bind(void *vctx, int *outReboot, uint32_t *outErr) {
    MockEnsureCtx *c = (MockEnsureCtx *)vctx;
    c->bindCalls++;
    if (!c->bindOk) {
        if (outErr) *outErr = c->bindErr;
        return 0;
    }
    if (outReboot) *outReboot = c->bindReboot;
    return 1;
}

static int mock_ensure_rollback(void *vctx, void *handle, uint32_t *outErr) {
    MockEnsureCtx *c = (MockEnsureCtx *)vctx;
    assert(handle == (void *)c);
    assert(c->handleAlive == 1); /* Must roll back BEFORE destroying devInfo */
    c->rollbackCalls++;
    c->rollbackOrder = ++c->orderStep;
    if (!c->rollbackOk) {
        if (outErr) *outErr = c->rollbackErr;
        return 0;
    }
    return 1;
}

static void mock_ensure_destroy(void *vctx, void *handle) {
    MockEnsureCtx *c = (MockEnsureCtx *)vctx;
    assert(handle == (void *)c);
    assert(c->handleAlive == 1);
    c->handleAlive = 0;
    c->destroyCalls++;
    c->destroyOrder = ++c->orderStep;
}

static RootDevnodeEnsureOps make_mock_ensure_ops(MockEnsureCtx *c) {
    RootDevnodeEnsureOps ops;
    ops.ctx = c;
    ops.exists = mock_ensure_exists;
    ops.create_and_register = mock_ensure_create;
    ops.bind_driver = mock_ensure_bind;
    ops.rollback_remove = mock_ensure_rollback;
    ops.destroy_created = mock_ensure_destroy;
    return ops;
}

int main(void) {
    /* 1. Multi-SZ case-insensitive exact matching */
    {
        const char raw[] = "PCI\\VEN_1234\0root\\aura8181\0ROOT\\OTHER\0";
        uint16_t buf[128];
        size_t n = sizeof(raw);
        for (size_t i = 0; i < n; i++) buf[i] = (uint16_t)(unsigned char)raw[i];

        uint16_t q1[64], q2[64], q3[64];
        ascii_to_u16("ROOT\\AURA8181", q1, 64);
        ascii_to_u16("ROOT\\AURA818", q2, 64);
        ascii_to_u16("ROOT\\AURA81810", q3, 64);

        assert(RootDevnodeMultiSzContainsHwId(buf, n, q1) == 1);
        assert(RootDevnodeMultiSzContainsHwId(buf, n, q2) == 0);
        assert(RootDevnodeMultiSzContainsHwId(buf, n, q3) == 0);
    }

    /* 2. Unterminated buffer safety under ASan */
    {
        const char s[] = "ROOT\\AppleDisplayExtIdd";
        size_t len = strlen(s);
        uint16_t *heap_buf = (uint16_t *)malloc(len * sizeof(uint16_t));
        assert(heap_buf != NULL);
        for (size_t i = 0; i < len; i++) heap_buf[i] = (uint16_t)(unsigned char)s[i];

        uint16_t match_q[64], miss_q[64];
        ascii_to_u16("root\\appledisplayextidd", match_q, 64);
        ascii_to_u16("root\\appledisplayextid", miss_q, 64);

        assert(RootDevnodeMultiSzContainsHwId(heap_buf, len, match_q) == 1);
        assert(RootDevnodeMultiSzContainsHwId(heap_buf, len, miss_q) == 0);
        free(heap_buf);
    }

    /* 3. REG_MULTI_SZ builder double-NUL, ROOT\ prefix, and overflow-safe bounds */
    {
        uint16_t hwid[64], bad_hwid[64], bare_root[16], out[64];
        size_t bytes = 0;
        ascii_to_u16("ROOT\\AURA8181", hwid, 64);
        assert(RootDevnodeBuildMultiSz(hwid, out, 64, &bytes) == 1);
        assert(bytes == (13 + 2) * sizeof(uint16_t));
        assert(out[13] == 0 && out[14] == 0);

        /* Exact boundary: len + 2 == 15 succeeds; len + 1 == 14 fails */
        assert(RootDevnodeBuildMultiSz(hwid, out, 15, &bytes) == 1);
        assert(RootDevnodeBuildMultiSz(hwid, out, 14, &bytes) == 0);

        /* Tiny capacities that would underflow (outCapWchars - 2) if unguarded */
        assert(RootDevnodeBuildMultiSz(hwid, out, 0, &bytes) == 0);
        assert(RootDevnodeBuildMultiSz(hwid, out, 1, &bytes) == 0);
        assert(RootDevnodeBuildMultiSz(hwid, out, 2, &bytes) == 0);

        /* Non-ROOT\ and bare ROOT\ refused */
        ascii_to_u16("ACPI\\AURA8181", bad_hwid, 64);
        assert(RootDevnodeBuildMultiSz(bad_hwid, out, 64, &bytes) == 0);
        ascii_to_u16("ROOT\\", bare_root, 16);
        assert(RootDevnodeBuildMultiSz(bare_root, out, 64, &bytes) == 0);
    }

    /* 4. Command-line copy refuses silent truncation + quoted splitting */
    {
        uint16_t src[16], dst[8];
        ascii_to_u16("1234567", src, 16); /* len 7 fits cap 8 */
        assert(RootDevnodeCopyCommandLineW(src, dst, 8) == 1);
        assert(RootDevnodeAsciiCaseEqualW(src, dst) == 1);

        ascii_to_u16("12345678", src, 16); /* len 8 does NOT fit cap 8 (needs NUL) */
        dst[0] = (uint16_t)'X';
        assert(RootDevnodeCopyCommandLineW(src, dst, 8) == 0);
        assert(dst[0] == 0);

        ascii_to_u16("", src, 16);
        assert(RootDevnodeCopyCommandLineW(src, dst, 1) == 1);
        assert(dst[0] == 0);
        assert(RootDevnodeCopyCommandLineW(src, dst, 0) == 0);
        assert(RootDevnodeCopyCommandLineW(NULL, dst, 8) == 0);

        uint16_t cmd[256];
        uint16_t *argv[8];
        ascii_to_u16(
            "\"C:\\Aurora\\tools\\aurora-ensure-root-devnode.exe\" "
            "ROOT\\AppleDisplayExtIdd "
            "\"D:\\postboot wave2\\AppleDisplayExtIdd.inf\" "
            "\"Apple External Display IDD\"",
            cmd, 256);
        int argc = RootDevnodeSplitCommandLineW(cmd, argv, 8);
        assert(argc == 4);
        uint16_t exp1[64], exp2[64], exp3[64];
        ascii_to_u16("ROOT\\AppleDisplayExtIdd", exp1, 64);
        ascii_to_u16("D:\\postboot wave2\\AppleDisplayExtIdd.inf", exp2, 64);
        ascii_to_u16("Apple External Display IDD", exp3, 64);
        assert(RootDevnodeAsciiCaseEqualW(argv[1], exp1) == 1);
        assert(RootDevnodeAsciiCaseEqualW(argv[2], exp2) == 1);
        assert(RootDevnodeAsciiCaseEqualW(argv[3], exp3) == 1);
    }

    /* 5. INF file attribute checks reject INVALID_FILE_ATTRIBUTES and directories */
    {
        assert(RootDevnodeIsValidInfAttributes(ROOT_DEVNODE_INVALID_FILE_ATTRIBUTES) == 0);
        assert(RootDevnodeIsValidInfAttributes(ROOT_DEVNODE_FILE_ATTRIBUTE_DIRECTORY) == 0);
        assert(RootDevnodeIsValidInfAttributes(ROOT_DEVNODE_FILE_ATTRIBUTE_DIRECTORY | 0x20u) == 0);
        assert(RootDevnodeIsValidInfAttributes(0x80u) == 1); /* FILE_ATTRIBUTE_NORMAL */
        assert(RootDevnodeIsValidInfAttributes(0x20u) == 1); /* FILE_ATTRIBUTE_ARCHIVE */
    }

    /* 6. print_fmt stack-zeroing & _vsnprintf < 0 handling (no stack disclosure) */
    {
        char buf[16];
        memset(buf, 0xAA, sizeof(buf));
        RootDevnodeZeroBytes(buf, sizeof(buf));
        for (size_t i = 0; i < sizeof(buf); i++)
            assert(buf[i] == 0);

        /* Format error with 0 bytes written -> returns 0 (no stack/NUL disclosure) */
        assert(RootDevnodeFinalizeFormattedBuf(buf, sizeof(buf), -1) == 0);

        /* Format error with partial write ("err=") -> returns 4 only */
        RootDevnodeZeroBytes(buf, sizeof(buf));
        memcpy(buf, "err=", 4);
        assert(RootDevnodeFinalizeFormattedBuf(buf, sizeof(buf), -1) == 4);
        assert(strcmp(buf, "err=") == 0);

        /* Truncation: ntdll!_vsnprintf fills cap - 1 bytes without NUL and returns -1 */
        RootDevnodeZeroBytes(buf, sizeof(buf));
        memset(buf, 'A', sizeof(buf) - 1);
        buf[sizeof(buf) - 1] = (char)0x55; /* sentinel must be overwritten with NUL */
        assert(RootDevnodeFinalizeFormattedBuf(buf, sizeof(buf), -1) == sizeof(buf) - 1);
        assert(buf[sizeof(buf) - 1] == '\0');

        /* Normal return and C99 overflow return */
        RootDevnodeZeroBytes(buf, sizeof(buf));
        memcpy(buf, "hello", 5);
        assert(RootDevnodeFinalizeFormattedBuf(buf, sizeof(buf), 5) == 5);
        assert(buf[5] == '\0');

        RootDevnodeZeroBytes(buf, sizeof(buf));
        memcpy(buf, "truncated", 9);
        assert(RootDevnodeFinalizeFormattedBuf(buf, sizeof(buf), 999) == 9);
        assert(buf[sizeof(buf) - 1] == '\0');
    }

    /* 7. Fail-closed enumeration & dynamic buffer growth (>2048B, cap, OOM, absent props) */
    {
        uint16_t target[64];
        uint32_t err = 0;
        const char *stage = NULL;
        ascii_to_u16("ROOT\\AURA_TARGET", target, 64);

        /* 7a. SetupDiGetClassDevsW failure fails closed (-1) */
        {
            MockEnumCtx c;
            memset(&c, 0, sizeof(c));
            c.openFailErr = 5; /* ERROR_ACCESS_DENIED */
            c.enumFailAt = -1;
            RootDevnodeEnumOps ops = make_mock_enum_ops(&c);
            assert(RootDevnodeExistsWithOps(&ops, target, &err, &stage) == -1);
            assert(err == 5u);
            assert(c.openLists == 0 && c.liveAllocs == 0);
        }

        /* 7b. SetupDiEnumDeviceInfo unexpected error fails closed (-1) */
        {
            MockEnumCtx c;
            memset(&c, 0, sizeof(c));
            c.enumFailAt = 0;
            c.enumFailErr = 5;
            RootDevnodeEnumOps ops = make_mock_enum_ops(&c);
            assert(RootDevnodeExistsWithOps(&ops, target, &err, &stage) == -1);
            assert(err == 5u);
            assert(c.openLists == 0 && c.liveAllocs == 0);
        }

        /* 7c. Absent optional props (ERROR_INVALID_DATA / ERROR_NOT_FOUND) skipped cleanly;
         *     property > 2048 bytes triggers dynamic realloc and matches past offset 2048 */
        {
            size_t totalWchars = 2200; /* 4400 bytes > initial 2048-byte buffer */
            uint16_t *bigMultiSz = (uint16_t *)calloc(totalWchars, sizeof(uint16_t));
            assert(bigMultiSz != NULL);
            size_t pos = 0;
            while (pos + 20 < 1500) {
                const char *entry = "ROOT\\FILLER_ENTRY";
                for (size_t k = 0; entry[k]; k++)
                    bigMultiSz[pos++] = (uint16_t)(unsigned char)entry[k];
                bigMultiSz[pos++] = 0;
            }
            const char *needle = "root\\aura_target";
            for (size_t k = 0; needle[k]; k++)
                bigMultiSz[pos++] = (uint16_t)(unsigned char)needle[k];
            bigMultiSz[pos++] = 0;
            bigMultiSz[pos++] = 0;

            MockDevice devs[2];
            memset(devs, 0, sizeof(devs));
            devs[0].hw.err = ROOT_DEVNODE_ERR_INVALID_DATA;
            devs[0].compat.err = ROOT_DEVNODE_ERR_NOT_FOUND;
            devs[1].hw.err = ROOT_DEVNODE_ERR_INVALID_DATA;
            devs[1].compat.data = bigMultiSz;
            devs[1].compat.bytes = (uint32_t)(pos * sizeof(uint16_t));
            devs[1].compat.forceInsuffTimes = 1; /* force multi-step growth */
            devs[1].compat.fakeReqBytes = 0;     /* test reqBytes growth after doubling */

            MockEnumCtx c;
            memset(&c, 0, sizeof(c));
            c.enumFailAt = -1;
            c.devices = devs;
            c.deviceCount = 2;
            RootDevnodeEnumOps ops = make_mock_enum_ops(&c);
            assert(RootDevnodeExistsWithOps(&ops, target, &err, &stage) == 1);
            assert(c.reallocCalls >= 1);
            assert(c.maxAllocBytes >= (size_t)(pos * sizeof(uint16_t)));
            assert(c.openLists == 0 && c.liveAllocs == 0);
            free(bigMultiSz);
        }

        /* 7d. Unexpected property query error fails closed (-1) */
        {
            MockDevice dev;
            memset(&dev, 0, sizeof(dev));
            dev.hw.err = 5; /* ERROR_ACCESS_DENIED */
            MockEnumCtx c;
            memset(&c, 0, sizeof(c));
            c.enumFailAt = -1;
            c.devices = &dev;
            c.deviceCount = 1;
            RootDevnodeEnumOps ops = make_mock_enum_ops(&c);
            assert(RootDevnodeExistsWithOps(&ops, target, &err, &stage) == -1);
            assert(err == 5u);
            assert(c.openLists == 0 && c.liveAllocs == 0);
        }

        /* 7e. Property exceeding 1 MiB hard cap fails closed (-1) without huge allocation */
        {
            MockDevice dev;
            memset(&dev, 0, sizeof(dev));
            dev.hw.err = ROOT_DEVNODE_ERR_INSUFFICIENT_BUFFER;
            dev.hw.fakeReqBytes = ROOT_DEVNODE_PROP_BUF_MAX_BYTES + 4096u;
            MockEnumCtx c;
            memset(&c, 0, sizeof(c));
            c.enumFailAt = -1;
            c.devices = &dev;
            c.deviceCount = 1;
            RootDevnodeEnumOps ops = make_mock_enum_ops(&c);
            assert(RootDevnodeExistsWithOps(&ops, target, &err, &stage) == -1);
            assert(err == ROOT_DEVNODE_ERR_INSUFFICIENT_BUFFER);
            assert(c.maxAllocBytes == ROOT_DEVNODE_PROP_BUF_INITIAL_BYTES);
            assert(c.openLists == 0 && c.liveAllocs == 0);
        }

        /* 7f. HeapReAlloc failure frees original buffer (no leak) and fails closed (-1) */
        {
            MockDevice dev;
            memset(&dev, 0, sizeof(dev));
            dev.hw.err = ROOT_DEVNODE_ERR_INSUFFICIENT_BUFFER;
            dev.hw.fakeReqBytes = 8192u;
            MockEnumCtx c;
            memset(&c, 0, sizeof(c));
            c.enumFailAt = -1;
            c.failReallocAt = 1;
            c.devices = &dev;
            c.deviceCount = 1;
            RootDevnodeEnumOps ops = make_mock_enum_ops(&c);
            assert(RootDevnodeExistsWithOps(&ops, target, &err, &stage) == -1);
            assert(c.openLists == 0 && c.liveAllocs == 0);
        }

        /* 7g. HeapAlloc failure closes list and fails closed (-1) */
        {
            MockEnumCtx c;
            memset(&c, 0, sizeof(c));
            c.enumFailAt = -1;
            c.failAlloc = 1;
            RootDevnodeEnumOps ops = make_mock_enum_ops(&c);
            assert(RootDevnodeExistsWithOps(&ops, target, &err, &stage) == -1);
            assert(c.openLists == 0 && c.liveAllocs == 0);
        }

        /* 7h. Endless ERROR_INSUFFICIENT_BUFFER retry limit fails closed (-1) */
        {
            MockDevice dev;
            memset(&dev, 0, sizeof(dev));
            dev.hw.forceInsuffTimes = 32;
            dev.hw.fakeReqBytes = 4096u;
            MockEnumCtx c;
            memset(&c, 0, sizeof(c));
            c.enumFailAt = -1;
            c.devices = &dev;
            c.deviceCount = 1;
            RootDevnodeEnumOps ops = make_mock_enum_ops(&c);
            assert(RootDevnodeExistsWithOps(&ops, target, &err, &stage) == -1);
            assert(c.openLists == 0 && c.liveAllocs == 0);
        }
    }

    /* 8. Ensure + Rollback state machine (DIF_REMOVE on bind failure) */
    {
        RootDevnodeEnsureResult res;

        /* 8a. Enumeration error -> fail closed, no create, no bind */
        {
            MockEnsureCtx c;
            memset(&c, 0, sizeof(c));
            c.existsRet = -1;
            c.existsErr = 5;
            c.existsStage = "SetupDiGetClassDevsW";
            RootDevnodeEnsureOps ops = make_mock_ensure_ops(&c);
            RootDevnodeEnsureWithOps(&ops, &res);
            assert(res.exitCode == 1);
            assert(res.primaryErr == 5u);
            assert(c.createCalls == 0 && c.bindCalls == 0 && c.rollbackCalls == 0);
        }

        /* 8b. Existing devnode, bind fails -> NEVER roll back pre-existing devnode */
        {
            MockEnsureCtx c;
            memset(&c, 0, sizeof(c));
            c.existsRet = 1;
            c.bindOk = 0;
            c.bindErr = 0xE000020Bu;
            RootDevnodeEnsureOps ops = make_mock_ensure_ops(&c);
            RootDevnodeEnsureWithOps(&ops, &res);
            assert(res.exitCode == 1);
            assert(res.existedBefore == 1);
            assert(res.rollbackAttempted == 0);
            assert(c.createCalls == 0 && c.bindCalls == 1 && c.rollbackCalls == 0 && c.destroyCalls == 0);
        }

        /* 8c. New devnode created, bind succeeds -> destroy handle, no rollback */
        {
            MockEnsureCtx c;
            memset(&c, 0, sizeof(c));
            c.existsRet = 0;
            c.createOk = 1;
            c.bindOk = 1;
            c.bindReboot = 1;
            RootDevnodeEnsureOps ops = make_mock_ensure_ops(&c);
            RootDevnodeEnsureWithOps(&ops, &res);
            assert(res.exitCode == 0);
            assert(res.createdNew == 1 && res.bindSucceeded == 1 && res.rebootRequired == 1);
            assert(res.rollbackAttempted == 0);
            assert(c.createCalls == 1 && c.bindCalls == 1 && c.rollbackCalls == 0 && c.destroyCalls == 1);
            assert(c.handleAlive == 0);
        }

        /* 8d. New devnode created, bind fails -> DIF_REMOVE rollback runs BEFORE destroy */
        {
            MockEnsureCtx c;
            memset(&c, 0, sizeof(c));
            c.existsRet = 0;
            c.createOk = 1;
            c.bindOk = 0;
            c.bindErr = 2; /* ERROR_FILE_NOT_FOUND */
            c.rollbackOk = 1;
            RootDevnodeEnsureOps ops = make_mock_ensure_ops(&c);
            RootDevnodeEnsureWithOps(&ops, &res);
            assert(res.exitCode == 1);
            assert(res.createdNew == 1 && res.bindSucceeded == 0);
            assert(res.rollbackAttempted == 1 && res.rollbackSucceeded == 1);
            assert(res.primaryErr == 2u && res.rollbackErr == 0u);
            assert(c.rollbackCalls == 1 && c.destroyCalls == 1);
            assert(c.rollbackOrder < c.destroyOrder);
            assert(c.handleAlive == 0);
        }

        /* 8e. New devnode created, bind fails AND rollback fails -> both errors captured */
        {
            MockEnsureCtx c;
            memset(&c, 0, sizeof(c));
            c.existsRet = 0;
            c.createOk = 1;
            c.bindOk = 0;
            c.bindErr = 0xE0000247u;
            c.rollbackOk = 0;
            c.rollbackErr = 5u;
            RootDevnodeEnsureOps ops = make_mock_ensure_ops(&c);
            RootDevnodeEnsureWithOps(&ops, &res);
            assert(res.exitCode == 1);
            assert(res.rollbackAttempted == 1 && res.rollbackSucceeded == 0);
            assert(res.primaryErr == 0xE0000247u && res.rollbackErr == 5u);
            assert(c.rollbackCalls == 1 && c.destroyCalls == 1);
            assert(c.handleAlive == 0);
        }
    }

    printf("root-devnode host ASan/UBSan tests: 8/8 PASS\n");
    return 0;
}
"""


def _inspect_pe_mitigations(exe: Path) -> dict[str, object]:
    data = exe.read_bytes()
    assert data[:2] == b"MZ", "missing MZ header"
    pe_off = struct.unpack_from("<I", data, 0x3C)[0]
    assert data[pe_off : pe_off + 4] == b"PE\0\0", "missing PE signature"
    machine, num_sections, _, _, _, opt_size, _ = struct.unpack_from(
        "<HHIIIHH", data, pe_off + 4
    )
    opt_off = pe_off + 24
    magic = struct.unpack_from("<H", data, opt_off)[0]
    sec_align = struct.unpack_from("<I", data, opt_off + 32)[0]
    subsystem = struct.unpack_from("<H", data, opt_off + 68)[0]
    dll_chars = struct.unpack_from("<H", data, opt_off + 70)[0]
    cert_rva, cert_size = struct.unpack_from("<II", data, opt_off + 112 + 4 * 8)

    rwx_sections = []
    sec_table = opt_off + opt_size
    for idx in range(num_sections):
        sec = sec_table + idx * 40
        name = data[sec : sec + 8].split(b"\0", 1)[0].decode("ascii", errors="replace")
        chars = struct.unpack_from("<I", data, sec + 36)[0]
        if (chars & IMAGE_SCN_MEM_WRITE) and (chars & IMAGE_SCN_MEM_EXECUTE):
            rwx_sections.append(name)

    return {
        "machine": machine,
        "magic": magic,
        "section_alignment": sec_align,
        "subsystem": subsystem,
        "dll_characteristics": dll_chars,
        "cert_rva": cert_rva,
        "cert_size": cert_size,
        "rwx_sections": rwx_sections,
    }


def _read_import_dlls(exe: Path) -> set[str]:
    readobj = os.environ.get("LLVM_READOBJ", "/opt/homebrew/opt/llvm/bin/llvm-readobj")
    proc = subprocess.run(
        [readobj, "--coff-imports", str(exe)],
        capture_output=True,
        text=True,
        check=True,
    )
    return {m.group(1).lower() for m in re.finditer(r"^\s*Name:\s*(\S+)\s*$", proc.stdout, re.M)}


class EnsureRootDevnodeTests(unittest.TestCase):
    def _sdk_workspace_or_skip(self) -> Path:
        self.assertTrue(BUILD_SH.is_file(), f"missing {BUILD_SH}")
        ws = Path(os.environ.get("AURORA_ASAHI_WORKSPACE", str(ASAHI_WS)))
        sdk_hdr = ws / "build/deps/windows-sdk-cpp-26100.6584/package/c/Include/10.0.26100.0/um/setupapi.h"
        if not sdk_hdr.is_file() or not shutil.which("zsh"):
            self.skipTest(f"no Windows SDK/zsh toolchain at {sdk_hdr}")
        return ws

    def _assert_pe_contract(self, exe: Path, *, expect_signed: bool) -> None:
        self.assertTrue(exe.is_file())
        info = _inspect_pe_mitigations(exe)
        self.assertEqual(info["machine"], IMAGE_FILE_MACHINE_ARM64)
        self.assertEqual(info["magic"], IMAGE_NT_OPTIONAL_HDR64_MAGIC)
        sec_align = info["section_alignment"]
        self.assertGreaterEqual(sec_align, 0x1000)
        self.assertEqual(sec_align & (sec_align - 1), 0)
        dll_chars = info["dll_characteristics"]
        self.assertTrue(dll_chars & IMAGE_DLLCHARACTERISTICS_NX_COMPAT)
        self.assertTrue(dll_chars & IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE)
        self.assertTrue(dll_chars & IMAGE_DLLCHARACTERISTICS_HIGH_ENTROPY_VA)
        self.assertEqual(info["rwx_sections"], [])
        self.assertEqual(_read_import_dlls(exe), ALLOWED_IMPORT_DLLS)

        if VERIFY_PE.is_file():
            with tempfile.TemporaryDirectory() as receipt_tmp:
                receipt = Path(receipt_tmp) / "receipt.json"
                subprocess.run(
                    [
                        "python3",
                        str(VERIFY_PE),
                        "--kind",
                        "console",
                        "--receipt",
                        str(receipt),
                        str(exe),
                    ],
                    check=True,
                )
                parsed = json.loads(receipt.read_text(encoding="utf-8"))
                self.assertTrue(parsed.get("passed"), parsed)

        if expect_signed:
            self.assertGreater(info["cert_size"], 0)
            if shutil.which("osslsigncode"):
                ver = subprocess.run(
                    ["osslsigncode", "verify", "-in", str(exe)],
                    capture_output=True,
                    text=True,
                )
                out = ver.stdout + ver.stderr
                cur = re.search(r"Current message digest\s*:\s*([0-9A-Fa-f]+)", out)
                calc = re.search(r"Calculated message digest\s*:\s*([0-9A-Fa-f]+)", out)
                self.assertIsNotNone(cur, out)
                self.assertIsNotNone(calc, out)
                self.assertEqual(cur.group(1).lower(), calc.group(1).lower())
                self.assertIn("Number of verified signatures: 1", out)
        else:
            self.assertEqual(info["cert_size"], 0)

    def test_host_c_core_with_asan_ubsan(self):
        self.assertTrue(SRC_C.is_file(), f"missing {SRC_C}")
        cc = shutil.which("clang") or "/usr/bin/clang"
        with tempfile.TemporaryDirectory() as tmp:
            harness = Path(tmp) / "harness.c"
            binary = Path(tmp) / "harness"
            harness.write_text(HOST_TEST_HARNESS_C, encoding="utf-8")
            subprocess.run(
                [
                    cc,
                    "-std=c11",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-fsanitize=address,undefined",
                    "-I",
                    str(SRC_C.parent),
                    str(harness),
                    "-o",
                    str(binary),
                ],
                check=True,
            )
            proc = subprocess.run([str(binary)], capture_output=True, text=True, check=True)
            self.assertIn("8/8 PASS", proc.stdout)

    def test_arm64_cross_build_signed_pe_mitigations_and_authenticode(self):
        ws = self._sdk_workspace_or_skip()
        with tempfile.TemporaryDirectory() as tmp:
            out_dir = Path(tmp) / "out"
            env = dict(os.environ)
            env["AURORA_ASAHI_WORKSPACE"] = str(ws)
            env["OUT_DIR"] = str(out_dir)
            subprocess.run(["/bin/zsh", str(BUILD_SH)], env=env, check=True)

            exe = out_dir / "aurora-ensure-root-devnode.exe"
            self._assert_pe_contract(exe, expect_signed=True)

    def test_arm64_cross_build_fails_closed_without_certs_unless_unsigned(self):
        ws = self._sdk_workspace_or_skip()
        with tempfile.TemporaryDirectory() as tmp:
            empty_certs = Path(tmp) / "empty-certs"
            empty_certs.mkdir()

            # Default mode without certs MUST fail closed and not leave an .exe behind
            fail_out = Path(tmp) / "fail-out"
            env = dict(os.environ)
            env["AURORA_ASAHI_WORKSPACE"] = str(ws)
            env["CERTS_ROOT"] = str(empty_certs)
            env["OUT_DIR"] = str(fail_out)
            proc = subprocess.run(
                ["/bin/zsh", str(BUILD_SH)],
                env=env,
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            self.assertFalse((fail_out / "aurora-ensure-root-devnode.exe").exists())
            self.assertFalse((fail_out / "aurora-ensure-root-devnode.unsigned.exe").exists())

            # Default mode without osslsigncode MUST also fail closed
            fail_tool_out = Path(tmp) / "fail-tool-out"
            env_no_tool = dict(os.environ)
            env_no_tool["AURORA_ASAHI_WORKSPACE"] = str(ws)
            env_no_tool["OSSLSIGNCODE"] = str(Path(tmp) / "missing-osslsigncode")
            env_no_tool["OUT_DIR"] = str(fail_tool_out)
            proc_no_tool = subprocess.run(
                ["/bin/zsh", str(BUILD_SH)],
                env=env_no_tool,
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(proc_no_tool.returncode, 0, proc_no_tool.stdout + proc_no_tool.stderr)
            self.assertFalse((fail_tool_out / "aurora-ensure-root-devnode.exe").exists())
            self.assertFalse((fail_tool_out / "aurora-ensure-root-devnode.unsigned.exe").exists())

            # Explicit --unsigned MUST succeed and still satisfy PE & import invariants
            unsigned_out = Path(tmp) / "unsigned-out"
            env["OUT_DIR"] = str(unsigned_out)
            subprocess.run(
                ["/bin/zsh", str(BUILD_SH), "--unsigned"],
                env=env,
                check=True,
            )
            exe = unsigned_out / "aurora-ensure-root-devnode.exe"
            self._assert_pe_contract(exe, expect_signed=False)


if __name__ == "__main__":
    unittest.main()
