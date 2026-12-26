/* SPDX-License-Identifier: MIT */
/*
 * avd-test.c - Live Apple Silicon AppleAvd.sys hardware video decoder verifier.
 *
 * Tests:
 *   1. IOCTL_AVD_GET_CAPS (HW version, AVQ1 v2 + AVM2 multi-VP pools, DART)
 *   2. IOCTL_AVD_ALLOC_BUF / FREE_BUF (small + 16 MiB buffer CPU read/write)
 *   3. Real H.264 128x128 High CABAC IDR hardware decode via IOCTL_AVD_SUBMIT
 *      compared byte-for-byte against FFmpeg software NV12 reference pixels!
 *   4. Optional best-effort WDDM Node 1 (Video Decode) utilization brackets
 *      and D3DKMTQueryStatistics counter verification.
 *   5. IOCTL_AVD_RESET, then a bit-exact decode.
 *   6. Idle power-off (--idle ROUNDS, default 3, 0 = skip): see idle_rounds().
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../AppleAvdIoctl.h"
#include "avd-test-vec.h"
#include "AvdWddmUtil.h"

static uint32_t roundup_pow2(uint32_t v)
{
    if (v <= 1u) return 1u;
    v--;
    v |= v >> 1;
    v |= v >> 2;
    v |= v >> 4;
    v |= v >> 8;
    v |= v >> 16;
    return v + 1u;
}

static uint32_t align_up(uint32_t v, uint32_t a)
{
    return (v + a - 1u) & ~(a - 1u);
}

static void calc_tile_meta(uint32_t w, uint32_t h, uint32_t bpb, uint32_t tile_dim,
                           uint32_t meta_hdr_bytes, uint32_t *tile, uint32_t *meta)
{
    uint32_t tw = (w + tile_dim - 1u) / tile_dim;
    uint32_t th = (h + tile_dim - 1u) / tile_dim;
    uint32_t tb = tile_dim * tile_dim * ((bpb + 7u) / 8u);
    *tile = align_up(tw * th * tb, 16u);
    uint32_t mw = roundup_pow2(tw);
    uint32_t mh = roundup_pow2(th);
    *meta = align_up(mw * mh * meta_hdr_bytes, 16u);
}

static void fill_comp_420_8bit(uint32_t w, uint32_t h, uint32_t offsets[4], uint32_t *total_size)
{
    uint32_t y, y_meta, uv, uv_meta;
    calc_tile_meta(w, h, 8u, 32u, 32u, &y, &y_meta);
    calc_tile_meta(w / 2u, h / 2u, 16u, 16u, 8u, &uv, &uv_meta);
    offsets[0] = y;
    offsets[1] = 0u;
    offsets[2] = y + y_meta + uv;
    offsets[3] = y + y_meta;
    *total_size = y_meta + y + uv_meta + uv;
}

static int alloc_buf(HANDLE h, uint64_t size, AVD_ALLOC_BUF_OUT *out)
{
    AVD_ALLOC_BUF_IN in = { .Size = size, .Flags = 0, .Reserved = 0 };
    DWORD br = 0;
    if (!DeviceIoControl(h, IOCTL_AVD_ALLOC_BUF, &in, sizeof(in), out, sizeof(*out), &br, NULL)) {
        printf("ERROR: IOCTL_AVD_ALLOC_BUF(%llu) failed gle=%lu\n",
               (unsigned long long)size, (unsigned long)GetLastError());
        return -1;
    }
    return 0;
}

static void free_buf(HANDLE h, uint64_t handle)
{
    AVD_FREE_BUF_IN in = { .Handle = handle };
    DWORD br = 0;
    (void)DeviceIoControl(h, IOCTL_AVD_FREE_BUF, &in, sizeof(in), NULL, 0, &br, NULL);
}

struct prog_builder {
    uint32_t words[2048];
    uint32_t n;
};

static void pb_push(struct prog_builder *pb, uint32_t w)
{
    pb->words[pb->n++] = w;
}

static void pb_pusha(struct prog_builder *pb, uint64_t addr)
{
    pb_push(pb, (uint32_t)(addr & 0xffffffffu));
    pb_push(pb, (uint32_t)(addr >> 32));
}

/* One 128x128 IDR frame: slice data at slice_iova, NV12 and compression data at dst_iova. */
static void build_idr_prog(struct prog_builder *pb, uint64_t slice_iova, uint64_t dst_iova,
                           uint64_t scratch_iova)
{
    const uint32_t w = AVD_VEC_WIDTH;
    const uint32_t h_px = AVD_VEC_HEIGHT;
    const uint32_t bpl = w;
    uint32_t comp_offs[4], comp_size = 0;
    fill_comp_420_8bit(w, h_px, comp_offs, &comp_size);

    uint64_t y_iova = dst_iova;
    uint64_t uv_iova = y_iova + (uint64_t)bpl * h_px;
    uint64_t comp_iova = y_iova + align_up(bpl * h_px * 3u / 2u, 256u);

    /* 256-byte aligned scratch regions inside scratch_buf */
    uint64_t above_info_iova    = scratch_iova + 0x0000u;
    uint64_t pipe_state_iova    = scratch_iova + 0x1000u;
    uint64_t ip_above_iova      = scratch_iova + 0x2000u;
    uint64_t lf_above_iova      = scratch_iova + 0x4000u;
    uint64_t lf_above_info_iova = scratch_iova + 0x8000u;

    /* Build AVD H.264 IDR program matching Linux avd-h264.c (revision 4, T8142) */
    memset(pb, 0, sizeof(*pb));

    /* Leading AVD_OP_EXEC (START_REV4 | FIFO_IDX(0)) */
    pb_push(pb, 0x2b000200u);

    /* Segment 0: Picture Header */
    pb_push(pb, 0x2db00000u | (1u << 12) | (1u << 13) | 0x2e0u | (1u << 19));
    pb_push(pb, (APPLE_AVD_CODEC_H264 << 24));
    pb_push(pb, ((h_px - 1u) << 16) | (w - 1u));
    pb_push(pb, 0u);
    pb_push(pb, (((h_px - 1u) >> 3) << 16) | ((w - 1u) >> 3));
    /* chroma_format=1 (4:2:0), bit_depth=0 (8-bit), min_cbs=1, cbs=1, 8x8=1, direct_8x8=1 */
    pb_push(pb, (1u << 24) | (1u << 13) | (1u << 11) | (1u << 7) | 1u);
    /* entropy_coding_mode=1 (CABAC), not_idr=0, ci_pred=0 */
    pb_push(pb, (1u << 20));
    /* chroma QP offsets (-2, -2) */
    pb_push(pb, (((uint32_t)AVD_VEC_CB_QP_OFF & 0x1fu) << 5) |
                 ((uint32_t)AVD_VEC_CR_QP_OFF & 0x1fu));
    /* FEAT_H26X | FEAT_COMMON | FEAT_H264 | FEAT_PIPE_STATE_EN */
    pb_push(pb, (1u << 20) | (1u << 21) | 10u | (3u << 4));
    pb_push(pb, 0u);
    pb_push(pb, 0u);
    pb_pusha(pb, above_info_iova);
    pb_push(pb, 0u);
    pb_push(pb, 0u);
    pb_pusha(pb, pipe_state_iova);
    pb_pusha(pb, ip_above_iova);
    pb_pusha(pb, lf_above_iova);
    pb_pusha(pb, lf_above_info_iova);
    pb_push(pb, 0u);
    for (int i = 0; i < 4; ++i)
        pb_pusha(pb, comp_iova + comp_offs[i]);
    pb_pusha(pb, y_iova);
    pb_push(pb, bpl);
    pb_pusha(pb, uv_iova);
    pb_push(pb, bpl);
    pb_push(pb, 0u); /* end section */
    pb_push(pb, ((h_px - 1u) << 16) | (w - 1u));
    pb_push(pb, 0u); /* flat scaling */

    /* Segment 1: IDR Slice */
    uint64_t slc_va = slice_iova + AVD_VEC_SLICE_DATA_OFF;
    uint32_t slc_len = (uint32_t)sizeof(g_AvdVecH264Idr) - AVD_VEC_SLICE_DATA_OFF;
    pb_push(pb, 0x2d800000u | (uint32_t)((slc_va >> 32) & 0x1fffu));
    pb_push(pb, (uint32_t)(slc_va & 0xffffffffu));
    pb_push(pb, slc_len);
    pb_push(pb, 0x2c000000u); /* first_mb (0, 0) */
    pb_push(pb, 0x2d900000u | (AVD_VEC_QP << 10));
    pb_push(pb, 0x2da00000u | (1u << 17) | (1u << 16) |
                 (((uint32_t)AVD_VEC_BETA_DIV2 & 0xfu) << 12) |
                 (((uint32_t)AVD_VEC_ALPHA_DIV2 & 0xfu) << 8));
    pb_push(pb, 0x2a000000u); /* SL_DIM_START */
    pb_push(pb, (((h_px / 16u) - 1u) << 12) | ((w / 16u) - 1u));
    pb_push(pb, 0x2d000000u | (1u << 17)); /* SLICE_I */
    /* Trailing AVD_OP_EXEC (END=1 | FIFO_IDX(0)) */
    pb_push(pb, 0x2b000400u);
}

/* Bytes of the decoded NV12 frame that differ from the reference. */
static uint32_t frame_diff(const uint8_t *dst)
{
    uint32_t diff = 0;
    for (uint32_t i = 0; i < AVD_VEC_WIDTH * AVD_VEC_HEIGHT * 3u / 2u; ++i)
        diff += dst[i] != g_AvdVecRefNv12[i];
    return diff;
}

static int read_idle_offs(HANDLE h, uint32_t *out)
{
    AVD_CAPS_OUT caps;
    DWORD br = 0;
    memset(&caps, 0, sizeof(caps));
    if (!DeviceIoControl(h, IOCTL_AVD_GET_CAPS, NULL, 0, &caps, sizeof(caps), &br, NULL) ||
        !caps.Ready || !caps.QfwActive) {
        printf("FAIL: idle GET_CAPS gle=%lu ready=%u qfw=%u last_err=0x%x\n",
               (unsigned long)GetLastError(), caps.Ready, caps.QfwActive, caps.LastError);
        return -1;
    }
    *out = caps.IdleOffs;
    return 0;
}

/*
 * Idle power-off. In each round the decoder must turn off once, must still be off after its caps
 * were read and its frame buffer was swapped for one at another address (a second power-off would
 * mean that one of them turned it on), and must then decode bit-exact into the new buffer.
 */
static int idle_rounds(HANDLE h, int rounds, AVD_SUBMIT_IN *sub_in, size_t in_bytes,
                       uint64_t slice_iova, uint64_t scratch_iova, AVD_ALLOC_BUF_OUT *dst_buf)
{
    LARGE_INTEGER freq, t0, t1;
    uint32_t before, off, still;

    QueryPerformanceFrequency(&freq);
    for (int round = 0; round < rounds; ++round) {
        AVD_SUBMIT_OUT out;
        struct prog_builder pb;
        AVD_ALLOC_BUF_OUT fresh = {0};
        DWORD br = 0;

        /* Off for certain, then one frame turns it on for 100 ms. */
        Sleep(400);
        memset(&out, 0, sizeof(out));
        if (read_idle_offs(h, &before) != 0)
            return 11;
        if (!DeviceIoControl(h, IOCTL_AVD_SUBMIT, sub_in, (DWORD)in_bytes, &out, sizeof(out), &br, NULL) ||
            out.Status != 0u) {
            printf("FAIL: idle round %d first frame gle=%lu status=%u\n", round,
                   (unsigned long)GetLastError(), out.Status);
            return 11;
        }
        Sleep(400);
        if (read_idle_offs(h, &off) != 0)
            return 11;

        if (alloc_buf(h, 256u * 1024u, &fresh) != 0)
            return 12;
        free_buf(h, dst_buf->Handle);
        uint64_t old_iova = dst_buf->Iova;
        *dst_buf = fresh;
        uint8_t *dst = (uint8_t *)(uintptr_t)fresh.UserVa;
        memset(dst, 0xaa, AVD_VEC_WIDTH * AVD_VEC_HEIGHT * 3u / 2u);
        build_idr_prog(&pb, slice_iova, fresh.Iova, scratch_iova);
        memcpy(sub_in->Words, pb.words, (size_t)pb.n * sizeof(uint32_t));
        Sleep(400);
        if (read_idle_offs(h, &still) != 0)
            return 11;

        memset(&out, 0, sizeof(out));
        QueryPerformanceCounter(&t0);
        BOOL ok = DeviceIoControl(h, IOCTL_AVD_SUBMIT, sub_in, (DWORD)in_bytes,
                                  &out, sizeof(out), &br, NULL);
        DWORD gle = ok ? 0u : GetLastError();
        QueryPerformanceCounter(&t1);
        uint32_t diff = frame_diff(dst);
        printf("IDLE[%d]: offs=%u->%u->%u iova=0x%llx->0x%llx gle=%lu status=%u dart_err=0x%x diff=%u "
               "decode_us=%u with_wake_us=%lld\n",
               round, before, off, still, (unsigned long long)old_iova,
               (unsigned long long)fresh.Iova, (unsigned long)gle, out.Status, out.DartError, diff,
               out.ElapsedUs, (long long)((t1.QuadPart - t0.QuadPart) * 1000000LL / freq.QuadPart));
        if (off != before + 1u) {
            printf("FAIL: the idle decoder did not turn off exactly once\n");
            return 13;
        }
        if (still != off) {
            printf("FAIL: reading caps or swapping a buffer turned the idle decoder on\n");
            return 14;
        }
        if (!ok || out.Status != 0u || out.DartError != 0u || diff != 0u) {
            printf("FAIL: wrong frame after the idle power-off\n");
            return 15;
        }
    }
    return 0;
}

int main(int argc, char **argv)
{
    int use_wddm = 1;
    int iters = 4;
    int idle = 3;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--wddm") == 0) use_wddm = 1;
        else if (strcmp(argv[i], "--no-wddm") == 0) use_wddm = 0;
        else if (strcmp(argv[i], "--iters") == 0 && i + 1 < argc) {
            iters = atoi(argv[++i]);
            if (iters < 1) iters = 1;
        }
        else if (strcmp(argv[i], "--idle") == 0 && i + 1 < argc)
            idle = atoi(argv[++i]);
    }

    HANDLE h = CreateFileA(APPLE_AVD_USER_PATH, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        printf("FAIL: open %s gle=%lu\n", APPLE_AVD_USER_PATH, (unsigned long)GetLastError());
        return 1;
    }

    AVD_CAPS_OUT caps;
    memset(&caps, 0, sizeof(caps));
    DWORD br = 0;
    if (!DeviceIoControl(h, IOCTL_AVD_GET_CAPS, NULL, 0, &caps, sizeof(caps), &br, NULL)) {
        printf("FAIL: IOCTL_AVD_GET_CAPS gle=%lu\n", (unsigned long)GetLastError());
        CloseHandle(h);
        return 1;
    }

    printf("AVD_CAPS: ready=%u hw=0x%x caps=0x%x quirks=0x%x qfw=%u fifos=%u multi_vp=%u "
           "vp_pool=[0x%x,0x%x,0x%x,0x%x] dart=v0x%x(va=%u,pa=%u,pg=%u) "
           "decoded=%llu errs=%llu resets=%llu last_err=0x%x\n",
           caps.Ready, caps.HwVersion, caps.Capabilities, caps.Quirks,
           caps.QfwActive, caps.FifoSlots, caps.MultiVp,
           caps.VpPool[0], caps.VpPool[1], caps.VpPool[2], caps.VpPool[3],
           caps.DartVersion, caps.DartVaWidth, caps.DartPaWidth, caps.DartPageSize,
           (unsigned long long)caps.FramesDecoded, (unsigned long long)caps.FrameErrors,
           (unsigned long long)caps.Resets, caps.LastError);

    if (!caps.Ready || !caps.QfwActive) {
        printf("FAIL: AVD not ready (ready=%u qfw=%u last_err=0x%x)\n",
               caps.Ready, caps.QfwActive, caps.LastError);
        CloseHandle(h);
        return 2;
    }

    /* Test 16 MiB DMA buffer alloc/write/read/free */
    AVD_ALLOC_BUF_OUT big = {0};
    if (alloc_buf(h, 16u * 1024u * 1024u, &big) != 0) {
        CloseHandle(h);
        return 3;
    }
    uint32_t *bigp = (uint32_t *)(uintptr_t)big.UserVa;
    bigp[0] = 0x12345678u;
    bigp[(big.Size / 4u) - 1u] = 0xdeadbeefu;
    if (bigp[0] != 0x12345678u || bigp[(big.Size / 4u) - 1u] != 0xdeadbeefu) {
        printf("FAIL: 16 MiB buffer CPU readback mismatch\n");
        free_buf(h, big.Handle);
        CloseHandle(h);
        return 3;
    }
    printf("DMA_BUF_16M: OK iova=0x%llx user_va=0x%llx size=%llu\n",
           (unsigned long long)big.Iova, (unsigned long long)big.UserVa,
           (unsigned long long)big.Size);
    free_buf(h, big.Handle);

    /* Allocate decode buffers for real 128x128 H.264 IDR decode */
    AVD_ALLOC_BUF_OUT slice_buf = {0}, dst_buf = {0}, scratch_buf = {0};
    if (alloc_buf(h, 65536u, &slice_buf) != 0 ||
        alloc_buf(h, 256u * 1024u, &dst_buf) != 0 ||
        alloc_buf(h, 256u * 1024u, &scratch_buf) != 0) {
        CloseHandle(h);
        return 4;
    }

    uint8_t *slice_cpu = (uint8_t *)(uintptr_t)slice_buf.UserVa;
    uint8_t *dst_cpu = (uint8_t *)(uintptr_t)dst_buf.UserVa;
    memset(slice_cpu, 0, (size_t)slice_buf.Size);
    memset(dst_cpu, 0xaa, (size_t)dst_buf.Size);
    memset((void *)(uintptr_t)scratch_buf.UserVa, 0, (size_t)scratch_buf.Size);
    memcpy(slice_cpu, g_AvdVecH264Idr, sizeof(g_AvdVecH264Idr));

    const uint32_t w = AVD_VEC_WIDTH;
    const uint32_t h_px = AVD_VEC_HEIGHT;
    struct prog_builder pb;
    build_idr_prog(&pb, slice_buf.Iova, dst_buf.Iova, scratch_buf.Iova);

    size_t in_bytes = offsetof(AVD_SUBMIT_IN, Words) + (size_t)pb.n * sizeof(uint32_t);
    AVD_SUBMIT_IN *sub_in = (AVD_SUBMIT_IN *)calloc(1, in_bytes);
    sub_in->Codec = APPLE_AVD_CODEC_H264;
    sub_in->ProgWords = pb.n;
    sub_in->PpKicks = 1u;
    sub_in->TimeoutMs = 2000u;
    memcpy(sub_in->Words, pb.words, (size_t)pb.n * sizeof(uint32_t));

    /* Best-effort WDDM Node 1 (Video Decode) utilization bracket setup (non-fatal) */
    AVD_WDDM_VIDEO_CTX wddm;
    memset(&wddm, 0, sizeof(wddm));
    AVD_WDDM_NODE_STATS wddm_before, wddm_after;
    memset(&wddm_before, 0, sizeof(wddm_before));
    memset(&wddm_after, 0, sizeof(wddm_after));
    int wddm_have_before = 0;

    if (use_wddm) {
        if (AvdWddmVideoInit(&wddm, 1u)) {
            uint32_t node_count = 0, eng_type = 0;
            WCHAR node_name[32];
            memset(node_name, 0, sizeof(node_name));
            (void)AvdWddmQueryAdapterNodeCount(&wddm, &node_count);
            (void)AvdWddmQueryNodeMetadata(&wddm, 1u, &eng_type, node_name);
            wddm_have_before = AvdWddmQueryNodeStats(&wddm, 1u, &wddm_before);
            printf("WDDM_NODE1_INIT: active=1 agxw=%u luid=%08lx:%08lx nodes=%u engine=%u name='%ls' dummy_va=0x%llx\n",
                   wddm.isAgxwAdapter,
                   (unsigned long)(uint32_t)wddm.adapterLuid.HighPart,
                   (unsigned long)(uint32_t)wddm.adapterLuid.LowPart,
                   node_count, eng_type, node_name,
                   (unsigned long long)wddm.dummyGpuVa);
        } else {
            printf("WDDM_NODE1_INIT: active=0 (non-fatal; stage=%s st=0x%08lx)\n",
                   wddm.initFailStage ? wddm.initFailStage : "none",
                   (unsigned long)(uint32_t)wddm.lastInitStatus);
        }
    }

    /* Submit frames (default 4) to exercise multi-VP rotation and WDDM Node 1 accounting! */
    int rc = 0;
    for (int iter = 0; iter < iters; ++iter) {
        memset(dst_cpu, 0xaa, w * h_px * 3u / 2u);
        AVD_SUBMIT_OUT sub_out;
        memset(&sub_out, 0, sizeof(sub_out));
        br = 0;
        uint64_t wtag = AvdWddmVideoBegin(&wddm, 1500u);
        BOOL ioctl_ok = DeviceIoControl(h, IOCTL_AVD_SUBMIT, sub_in, (DWORD)in_bytes,
                                        &sub_out, sizeof(sub_out), &br, NULL);
        if (wtag != 0ULL)
            AvdWddmVideoEnd(&wddm, wtag);
        if (!ioctl_ok) {
            printf("FAIL: iter=%d IOCTL_AVD_SUBMIT gle=%lu\n", iter, (unsigned long)GetLastError());
            rc = 5;
            break;
        }

        uint32_t y_diff = 0, uv_diff = 0, max_err = 0;
        for (uint32_t i = 0; i < w * h_px; ++i) {
            int d = abs((int)dst_cpu[i] - (int)g_AvdVecRefNv12[i]);
            if (d) { y_diff++; if ((uint32_t)d > max_err) max_err = (uint32_t)d; }
        }
        for (uint32_t i = w * h_px; i < w * h_px * 3u / 2u; ++i) {
            int d = abs((int)dst_cpu[i] - (int)g_AvdVecRefNv12[i]);
            if (d) { uv_diff++; if ((uint32_t)d > max_err) max_err = (uint32_t)d; }
        }

        if (iter < 4 || iter == iters - 1 || sub_out.Status != 0u || sub_out.DartError != 0u ||
            y_diff != 0u || uv_diff != 0u) {
            printf("DECODE[%d]: status=%u vp=%u elapsed_us=%u notify=0x%08x desc_st=%u dart_err=0x%x "
                   "y_diff=%u uv_diff=%u max_err=%u\n",
                   iter, sub_out.Status, sub_out.VpUsed, sub_out.ElapsedUs,
                   sub_out.NotifyWord, sub_out.DescStatus, sub_out.DartError,
                   y_diff, uv_diff, max_err);
        }
        if (sub_out.Status != 0u || sub_out.DartError != 0u) {
            printf("  VP_STATUS: %08x %08x %08x %08x / %08x %08x %08x %08x (dart_addr=0x%llx)\n",
                   sub_out.VpStatus[0], sub_out.VpStatus[1], sub_out.VpStatus[2], sub_out.VpStatus[3],
                   sub_out.VpStatus[4], sub_out.VpStatus[5], sub_out.VpStatus[6], sub_out.VpStatus[7],
                   (unsigned long long)sub_out.DartFaultAddr);
            rc = 6;
            break;
        }
        if (y_diff != 0u || uv_diff != 0u) {
            printf("  FIRST_BYTES got=%02x %02x %02x %02x ref=%02x %02x %02x %02x\n",
                   dst_cpu[0], dst_cpu[1], dst_cpu[2], dst_cpu[3],
                   g_AvdVecRefNv12[0], g_AvdVecRefNv12[1], g_AvdVecRefNv12[2], g_AvdVecRefNv12[3]);
            rc = 7;
            break;
        }
    }

    /* Also verify clean PMGR/DART reset recovery + post-reset bit-exact decode. */
    if (rc == 0) {
        br = 0;
        if (!DeviceIoControl(h, IOCTL_AVD_RESET, NULL, 0, NULL, 0, &br, NULL)) {
            printf("FAIL: IOCTL_AVD_RESET gle=%lu\n", (unsigned long)GetLastError());
            rc = 8;
        } else {
            memset(dst_cpu, 0xaa, w * h_px * 3u / 2u);
            AVD_SUBMIT_OUT sub_out;
            memset(&sub_out, 0, sizeof(sub_out));
            br = 0;
            uint64_t wtag = AvdWddmVideoBegin(&wddm, 1500u);
            BOOL ioctl_ok = DeviceIoControl(h, IOCTL_AVD_SUBMIT, sub_in, (DWORD)in_bytes,
                                            &sub_out, sizeof(sub_out), &br, NULL);
            if (wtag != 0ULL)
                AvdWddmVideoEnd(&wddm, wtag);
            if (!ioctl_ok) {
                printf("FAIL: post-reset IOCTL_AVD_SUBMIT gle=%lu\n", (unsigned long)GetLastError());
                rc = 9;
            } else {
                uint32_t y_diff = 0, uv_diff = 0;
                for (uint32_t i = 0; i < w * h_px; ++i)
                    if (dst_cpu[i] != g_AvdVecRefNv12[i]) y_diff++;
                for (uint32_t i = w * h_px; i < w * h_px * 3u / 2u; ++i)
                    if (dst_cpu[i] != g_AvdVecRefNv12[i]) uv_diff++;
                printf("POST_RESET_DECODE: status=%u vp=%u elapsed_us=%u dart_err=0x%x y_diff=%u uv_diff=%u\n",
                       sub_out.Status, sub_out.VpUsed, sub_out.ElapsedUs, sub_out.DartError, y_diff, uv_diff);
                if (sub_out.Status != 0u || sub_out.DartError != 0u || y_diff != 0u || uv_diff != 0u)
                    rc = 10;
            }
        }
    }

    if (rc == 0 && idle > 0) {
        if ((caps.Quirks & APPLE_AVD_QUIRK_DIRECT_HOST) != 0u)
            printf("IDLE: SKIP (this decoder is never power-cycled)\n");
        else
            rc = idle_rounds(h, idle, sub_in, in_bytes, slice_buf.Iova, scratch_buf.Iova, &dst_buf);
    }

    if (use_wddm && wddm.hAdapter != 0) {
        int have_after = AvdWddmQueryNodeStats(&wddm, 1u, &wddm_after);
        int64_t d_run = (wddm_have_before && have_after)
            ? (wddm_after.globalRunningTime - wddm_before.globalRunningTime) : 0;
        int64_t d_sys = (wddm_have_before && have_after)
            ? (wddm_after.systemRunningTime - wddm_before.systemRunningTime) : 0;
        uint32_t d_cs = (wddm_have_before && have_after)
            ? (wddm_after.globalContextSwitch - wddm_before.globalContextSwitch) : 0u;
        uint64_t d_sub = (wddm_have_before && have_after)
            ? (wddm_after.globalPacketsSubmitted - wddm_before.globalPacketsSubmitted) : 0ULL;
        uint64_t d_cmp = (wddm_have_before && have_after)
            ? (wddm_after.globalPacketsCompleted - wddm_before.globalPacketsCompleted) : 0ULL;
        printf("WDDM_NODE1_STATS: brackets=%llu/%llu errs=%llu/%llu delta_running_100ns=%lld (%.3fms) "
               "sys_delta_100ns=%lld ctx_sw_delta=%u pkts_delta=%llu/%llu\n",
               (unsigned long long)wddm.submittedCount, (unsigned long long)wddm.completedCount,
               (unsigned long long)wddm.submitErrors, (unsigned long long)wddm.escapeErrors,
               (long long)d_run, (double)d_run / 10000.0,
               (long long)d_sys, d_cs,
               (unsigned long long)d_sub, (unsigned long long)d_cmp);
    }
    AvdWddmVideoClose(&wddm);

    if (rc == 0)
        printf("AVD_HW_DECODE_PASS: %dx + post-reset + post-idle bit-exact Apple Silicon hardware H.264 128x128 NV12 decodes!\n",
               iters);

    free(sub_in);
    free_buf(h, slice_buf.Handle);
    free_buf(h, dst_buf.Handle);
    free_buf(h, scratch_buf.Handle);
    CloseHandle(h);
    return rc;
}
