/* SPDX-License-Identifier: MIT
 *
 * Option A host-model cases driving the REAL AgxwQuerySegment4 (Caps.c) and
 * REAL local TRANSFER / FILL / DISCARD / TRANSFER_VIRTUAL / FILL_VIRTUAL
 * (Memory.c) against option-a-model.c's 1 GiB reserved pool simulator.
 */

static AGXW_ADAPTER oa_adapter;
static unsigned oa_fails;
static const char *oa_case_now;

#define OA_CHECK(cond, ...) do {                                                \
        printf("%s OA %s: ", (cond) ? "PASS" : "FAIL", oa_case_now);            \
        printf(__VA_ARGS__);                                                    \
        printf("\n");                                                           \
        if (!(cond)) oa_fails++;                                                \
    } while (0)

static void oa_reset(const char *name)
{
    oa_case_now = name;
    oa_env_reset();
    memset(&oa_adapter, 0, sizeof(oa_adapter));
    oa_adapter.Started = TRUE;
    oa_adapter.HardwarePrepared = TRUE;
    oa_adapter.FirmwareBooted = TRUE;
    oa_adapter.ApertureSegmentSize = (SIZE_T)AGXW_APERTURE_SEGMENT_SIZE;
    oa_adapter.BackingPoolPartition.vidmm_local_base = OA_LOCAL_POOL_BASE;
    oa_adapter.BackingPoolPartition.vidmm_local_size = OA_LOCAL_POOL_SIZE;
    oa_adapter.BackingPoolPartition.vidmm_local_page_count =
        (uint32_t)(OA_LOCAL_POOL_SIZE >> AGXW_BACKING_POOL_V1_PAGE_SHIFT);
    oa_adapter.G17LocalPoolReady = 1;
    oa_adapter.PagingFrameWindow[0] = &oa_window_slot[0];
    oa_adapter.PagingFrameWindow[1] = &oa_window_slot[1];
}

static void oa_init_local_alloc(AGXW_ALLOCATION *a, uint64_t size, uint8_t cached)
{
    memset(a, 0, sizeof(*a));
    a->Magic = AGXW_ALLOCATION_MAGIC;
    a->Adapter = &oa_adapter;
    a->Plan.requested_size = size;
    a->Plan.allocation_size = size;
    a->Plan.preferred_segment = AGXW_SEGMENT_LOCAL;
    a->Plan.supported_segment_set = AGXW_LOCAL_SEGMENT_SET;
    a->Plan.native_local = 1u;
    a->Plan.cpu_visible = 1u;
    a->Plan.cached = cached;
    a->Plan.shareable = 1u;
    a->Plan.sparse_shadow = 1u;
}

static NTSTATUS oa_query_segments(DXGK_SEGMENTDESCRIPTOR4 segs[2], UINT *count_out,
                                  UINT ask_count)
{
    DXGK_QUERYSEGMENTIN4 in;
    DXGK_QUERYSEGMENTOUT4 out;
    DXGKARG_QUERYADAPTERINFO q;
    NTSTATUS s;

    memset(&in, 0, sizeof(in));
    memset(&out, 0, sizeof(out));
    memset(&q, 0, sizeof(q));
    out.NbSegment = ask_count;
    out.pSegmentDescriptor = ask_count != 0u ? (BYTE *)segs : NULL;
    out.SegmentDescriptorStride = sizeof(DXGK_SEGMENTDESCRIPTOR4);
    q.Type = DXGKQAITYPE_QUERYSEGMENT4;
    q.pInputData = &in;
    q.InputDataSize = sizeof(in);
    q.pOutputData = &out;
    q.OutputDataSize = sizeof(out);
    s = AgxwQuerySegment4(&oa_adapter, &q);
    if (count_out != NULL) *count_out = out.NbSegment;
    return s;
}

static void oa_caps_16_vs_17(void)
{
    DXGK_SEGMENTDESCRIPTOR4 segs[2];
    UINT n16 = 0u, n17 = 0u;
    NTSTATUS s16_cnt, s16_fill, s17_cnt, s17_fill, s17_bad;

    oa_reset("oa_caps_16_vs_17");
    /* 16-resource legacy (G17LocalPoolReady == 0): NbSegment == 1, DirectFlip == 1 on unified J813. */
    oa_adapter.G17LocalPoolReady = 0;
    memset(segs, 0xaa, sizeof(segs));
    s16_cnt = oa_query_segments(segs, &n16, 0u);
    s16_fill = oa_query_segments(segs, &n16, 1u);
    int ok16 = NT_SUCCESS(s16_cnt) && NT_SUCCESS(s16_fill) && n16 == 1u &&
               segs[0].Flags.Aperture == 1u && segs[0].Flags.Use64KBPages == 1u &&
               segs[0].Flags.LocalBudgetGroup == 1u && segs[0].Flags.NonLocalBudgetGroup == 0u &&
               segs[0].Flags.DirectFlip == 1u;

    /* 17-resource GPUP (G17LocalPoolReady == 1, 1 GiB pool): NbSegment == 2,
     * Segment 1 has DirectFlip == 1 (Pillar 3 unified direct scanout), Segment 2
     * has CpuVisible=1, Use64KBPages=1, LocalBudgetGroup=1, DirectFlip=0 (DCP
     * scans G17PrimaryPool OS RAM), CacheCoherent=0, PopulatedFromSystemMemory=0,
     * BaseAddress == CpuTranslatedAddress == 0x10394000000, Size == 0x40000000, CommitLimit == 0. */
    oa_adapter.G17LocalPoolReady = 1;
    memset(segs, 0xaa, sizeof(segs));
    s17_cnt = oa_query_segments(segs, &n17, 0u);
    s17_fill = oa_query_segments(segs, &n17, 2u);
    int ok17 = NT_SUCCESS(s17_cnt) && NT_SUCCESS(s17_fill) && n17 == 2u &&
               segs[0].Flags.Aperture == 1u && segs[0].Flags.DirectFlip == 1u &&
               segs[1].Flags.Aperture == 0u && segs[1].Flags.CpuVisible == 1u &&
               segs[1].Flags.Use64KBPages == 1u && segs[1].Flags.LocalBudgetGroup == 1u &&
               segs[1].Flags.DirectFlip == 0u && segs[1].Flags.CacheCoherent == 0u &&
               segs[1].Flags.PopulatedFromSystemMemory == 0u &&
               (uint64_t)segs[1].BaseAddress.QuadPart == OA_LOCAL_POOL_BASE &&
               (uint64_t)segs[1].CpuTranslatedAddress.QuadPart == OA_LOCAL_POOL_BASE &&
               segs[1].Size == (SIZE_T)OA_LOCAL_POOL_SIZE &&
               segs[1].CommitLimit == 0u;

    /* Bad pool alignment fails closed with STATUS_DEVICE_CONFIGURATION_ERROR. */
    oa_adapter.BackingPoolPartition.vidmm_local_base = OA_LOCAL_POOL_BASE + 0x4000u;
    s17_bad = oa_query_segments(segs, &n17, 2u);

    OA_CHECK(ok16 && ok17 && s17_bad == STATUS_DEVICE_CONFIGURATION_ERROR,
             "AgxwQuerySegment4 exposes 1 seg (DirectFlip=1) on 16-res and 2 segs (seg1 DirectFlip=1, seg2 1 GiB local DirectFlip=0) on 17-res "
             "(ok16 %d, ok17 %d, n17 %u, seg2_base 0x%llx, seg2_size 0x%zx, bad 0x%08x)",
             ok16, ok17, n17, (unsigned long long)segs[1].BaseAddress.QuadPart,
             segs[1].Size, s17_bad);
}

static void oa_local_wc_only_s8(void)
{
    AGXW_ALLOCATION wc_alloc, wb_alloc;
    AGXW_CDD_ALIAS_MDL storage;
    AGXW_CDD_MAPPED_SPAN span;
    NTSTATUS swc, swb;

    oa_reset("oa_local_wc_only_s8");
    oa_init_local_alloc(&wc_alloc, 65536u, 0u);
    oa_init_local_alloc(&wb_alloc, 65536u, 1u);

    swc = AgxwMapLocalPhysicalSpanLocked(&oa_adapter, &wc_alloc, OA_LOCAL_POOL_BASE, 16384u,
                                         &storage, &span);
    if (NT_SUCCESS(swc)) AgxwCddUnmapSpan(&storage, &span);
    swb = AgxwMapLocalPhysicalSpanLocked(&oa_adapter, &wb_alloc, OA_LOCAL_POOL_BASE, 16384u,
                                         &storage, &span);
    if (NT_SUCCESS(swb)) AgxwCddUnmapSpan(&storage, &span);

    OA_CHECK(NT_SUCCESS(swc) && !NT_SUCCESS(swb) &&
                 oa_env.io_wc_maps == 1u && oa_env.io_wb_maps == 0u &&
                 oa_env.io_maps == oa_env.io_unmaps,
             "S8: G17 local mapping uses WC only and refuses cached=1 on local pages "
             "(swc 0x%08x, swb 0x%08x, wc %u, wb %u, unmaps %u/%u)",
             swc, swb, oa_env.io_wc_maps, oa_env.io_wb_maps, oa_env.io_unmaps, oa_env.io_maps);
}

static void oa_transfer_sys_local_roundtrip(void)
{
    AGXW_ALLOCATION alloc;
    MDL src_mdl, dst_mdl;
    uint8_t src_buf[196608];
    uint8_t dst_buf[196608];
    DXGKARG_BUILDPAGINGBUFFER args;
    NTSTATUS s_in, s_out;

    oa_reset("oa_transfer_sys_local_roundtrip");
    oa_init_local_alloc(&alloc, sizeof(src_buf), 0u);
    for (size_t i = 0; i < sizeof(src_buf); i++)
        src_buf[i] = (uint8_t)((i * 37u + 13u) & 0xffu);
    memset(dst_buf, 0, sizeof(dst_buf));
    memset(&src_mdl, 0, sizeof(src_mdl));
    memset(&dst_mdl, 0, sizeof(dst_mdl));
    src_mdl.StartVa = src_buf;
    src_mdl.ByteCount = (ULONG)sizeof(src_buf);
    dst_mdl.StartVa = dst_buf;
    dst_mdl.ByteCount = (ULONG)sizeof(dst_buf);

    /* System (Seg 0) -> Local (Seg 2) at pool offset 64 KiB (3 multi-chunk 64 KiB spans). */
    memset(&args, 0, sizeof(args));
    args.Operation = DXGK_OPERATION_TRANSFER;
    args.Transfer.hAllocation = &alloc;
    args.Transfer.TransferOffset = 0u;
    args.Transfer.TransferSize = sizeof(src_buf);
    args.Transfer.Source.SegmentId = 0u;
    args.Transfer.Source.pMdl = &src_mdl;
    args.Transfer.Destination.SegmentId = AGXW_SEGMENT_LOCAL;
    args.Transfer.Destination.SegmentAddress.QuadPart = (LONGLONG)(OA_LOCAL_POOL_BASE + 65536u);
    s_in = AgxwMemoryPagingTransferLocked(&oa_adapter, &args);
    unsigned flushes_after_in = oa_env.flush_write_buffers;

    /* Local (Seg 2) -> System (Seg 0). */
    memset(&args, 0, sizeof(args));
    args.Operation = DXGK_OPERATION_TRANSFER;
    args.Transfer.hAllocation = &alloc;
    args.Transfer.TransferOffset = 0u;
    args.Transfer.TransferSize = sizeof(dst_buf);
    args.Transfer.Source.SegmentId = AGXW_SEGMENT_LOCAL;
    args.Transfer.Source.SegmentAddress.QuadPart = (LONGLONG)(OA_LOCAL_POOL_BASE + 65536u);
    args.Transfer.Destination.SegmentId = 0u;
    args.Transfer.Destination.pMdl = &dst_mdl;
    s_out = AgxwMemoryPagingTransferLocked(&oa_adapter, &args);

    OA_CHECK(NT_SUCCESS(s_in) && NT_SUCCESS(s_out) &&
                 memcmp(src_buf, dst_buf, sizeof(src_buf)) == 0 &&
                 memcmp(src_buf, oa_local_ram + 65536u, sizeof(src_buf)) == 0 &&
                 flushes_after_in > 0u && oa_env.io_wb_maps == 0u &&
                 oa_env.io_maps == oa_env.io_unmaps &&
                 oa_adapter.LocalSegmentTransferInBytes == (LONG64)sizeof(src_buf) &&
                 oa_adapter.LocalSegmentTransferOutBytes == (LONG64)sizeof(dst_buf),
             "TRANSFER Seg0->Seg2->Seg0 preserves 192 KiB byte-exact with WC+flush "
             "(0x%08x 0x%08x, flushes %u, wb %u, in %lld, out %lld)",
             s_in, s_out, flushes_after_in, oa_env.io_wb_maps,
             (long long)oa_adapter.LocalSegmentTransferInBytes,
             (long long)oa_adapter.LocalSegmentTransferOutBytes);
}

static void oa_transfer_local_to_local_overlap(void)
{
    AGXW_ALLOCATION alloc;
    uint8_t expect[131072];
    DXGKARG_BUILDPAGINGBUFFER args;
    NTSTATUS s_fwd, s_bwd, s_same, s_busy;

    oa_reset("oa_transfer_local_to_local_overlap");
    oa_init_local_alloc(&alloc, sizeof(expect), 0u);
    for (size_t i = 0; i < sizeof(expect); i++)
        expect[i] = (uint8_t)((i * 53u + 7u) & 0xffu);
    /* Seed at pool offset 0x10000 (64 KiB). */
    memcpy(oa_local_ram + 0x10000u, expect, sizeof(expect));

    /* Overlapping backward copy: dst = 0x20000 > src = 0x10000 (overlap 64 KiB!). */
    memset(&args, 0, sizeof(args));
    args.Operation = DXGK_OPERATION_TRANSFER;
    args.Transfer.hAllocation = &alloc;
    args.Transfer.TransferSize = sizeof(expect);
    args.Transfer.Source.SegmentId = AGXW_SEGMENT_LOCAL;
    args.Transfer.Source.SegmentAddress.QuadPart = (LONGLONG)(OA_LOCAL_POOL_BASE + 0x10000u);
    args.Transfer.Destination.SegmentId = AGXW_SEGMENT_LOCAL;
    args.Transfer.Destination.SegmentAddress.QuadPart = (LONGLONG)(OA_LOCAL_POOL_BASE + 0x20000u);
    s_bwd = AgxwMemoryPagingTransferLocked(&oa_adapter, &args);
    int ok_bwd = NT_SUCCESS(s_bwd) && memcmp(oa_local_ram + 0x20000u, expect, sizeof(expect)) == 0;

    /* Overlapping forward copy: dst = 0x10000 < src = 0x20000. */
    args.Transfer.Source.SegmentAddress.QuadPart = (LONGLONG)(OA_LOCAL_POOL_BASE + 0x20000u);
    args.Transfer.Destination.SegmentAddress.QuadPart = (LONGLONG)(OA_LOCAL_POOL_BASE + 0x10000u);
    s_fwd = AgxwMemoryPagingTransferLocked(&oa_adapter, &args);
    int ok_fwd = NT_SUCCESS(s_fwd) && memcmp(oa_local_ram + 0x10000u, expect, sizeof(expect)) == 0;

    /* Identical address no-op. */
    args.Transfer.Source.SegmentAddress.QuadPart = (LONGLONG)(OA_LOCAL_POOL_BASE + 0x10000u);
    args.Transfer.Destination.SegmentAddress.QuadPart = (LONGLONG)(OA_LOCAL_POOL_BASE + 0x10000u);
    s_same = AgxwMemoryPagingTransferLocked(&oa_adapter, &args);

    /* Busy allocation refused. */
    alloc.SubmissionReferenceCount = 1;
    s_busy = AgxwMemoryPagingTransferLocked(&oa_adapter, &args);

    OA_CHECK(ok_bwd && ok_fwd && NT_SUCCESS(s_same) && s_busy == STATUS_DEVICE_BUSY &&
                 oa_env.io_wb_maps == 0u && oa_env.io_maps == oa_env.io_unmaps,
             "TRANSFER Seg2->Seg2 handles overlapping backward/forward, identical, and busy "
             "(bwd %d 0x%08x, fwd %d 0x%08x, same 0x%08x, busy 0x%08x)",
             ok_bwd, s_bwd, ok_fwd, s_fwd, s_same, s_busy);
}

static void oa_fill_local_32bit_pattern(void)
{
    AGXW_ALLOCATION alloc;
    DXGKARG_BUILDPAGINGBUFFER args;
    NTSTATUS s_ok, s_zero, s_busy, s_oob;
    int pattern_ok = 1;

    oa_reset("oa_fill_local_32bit_pattern");
    oa_init_local_alloc(&alloc, 131072u, 0u);
    memset(&args, 0, sizeof(args));
    args.Operation = DXGK_OPERATION_FILL;
    args.Fill.hAllocation = &alloc;
    args.Fill.FillSize = 131072u;
    args.Fill.FillPattern = 0xdeadbeefu;
    args.Fill.Destination.SegmentId = AGXW_SEGMENT_LOCAL;
    args.Fill.Destination.SegmentAddress.QuadPart = (LONGLONG)(OA_LOCAL_POOL_BASE + 0x10000u);
    s_ok = AgxwMemoryPagingFillLocked(&oa_adapter, &args);

    for (size_t i = 0; i < 131072u; i++) {
        uint8_t want = (uint8_t)(0xdeadbeefu >> (8u * (unsigned)(i & 3u)));
        if (oa_local_ram[0x10000u + i] != want) pattern_ok = 0;
    }

    /* Zero size succeeds cleanly (c9_operation_codes safe). */
    args.Fill.FillSize = 0u;
    args.Fill.hAllocation = NULL;
    s_zero = AgxwMemoryPagingFillLocked(&oa_adapter, &args);

    /* Out-of-bounds rejected. */
    args.Fill.hAllocation = &alloc;
    args.Fill.FillSize = 65536u;
    args.Fill.Destination.SegmentAddress.QuadPart = (LONGLONG)(OA_LOCAL_POOL_BASE + OA_LOCAL_POOL_SIZE);
    s_oob = AgxwMemoryPagingFillLocked(&oa_adapter, &args);

    /* Busy allocation rejected. */
    args.Fill.Destination.SegmentAddress.QuadPart = (LONGLONG)(OA_LOCAL_POOL_BASE + 0x10000u);
    alloc.SubmissionReferenceCount = 1;
    s_busy = AgxwMemoryPagingFillLocked(&oa_adapter, &args);

    OA_CHECK(NT_SUCCESS(s_ok) && pattern_ok && NT_SUCCESS(s_zero) &&
                 !NT_SUCCESS(s_oob) && s_busy == STATUS_DEVICE_BUSY &&
                 oa_env.flush_write_buffers > 0u && oa_env.io_wb_maps == 0u &&
                 oa_env.io_maps == oa_env.io_unmaps,
             "FILL writes full 32-bit 0xDEADBEEF pattern into Segment 2 WC with flush "
             "(ok 0x%08x, pat %d, zero 0x%08x, oob 0x%08x, busy 0x%08x, flushes %u)",
             s_ok, pattern_ok, s_zero, s_oob, s_busy, oa_env.flush_write_buffers);
}

static void oa_discard_local(void)
{
    AGXW_ALLOCATION alloc;
    DXGKARG_BUILDPAGINGBUFFER args;
    NTSTATUS s_local, s_null, s_oob;

    oa_reset("oa_discard_local");
    oa_init_local_alloc(&alloc, 65536u, 0u);
    memset(&args, 0, sizeof(args));
    args.Operation = DXGK_OPERATION_DISCARD_CONTENT;
    args.DiscardContent.hAllocation = &alloc;
    args.DiscardContent.SegmentId = AGXW_SEGMENT_LOCAL;
    args.DiscardContent.SegmentAddress.QuadPart = (LONGLONG)(OA_LOCAL_POOL_BASE + 0x10000u);
    s_local = AgxwMemoryPagingDiscardContentLocked(&oa_adapter, &args);

    /* NULL allocation (p8_census_virtual_ops / c9_operation_codes): succeeds cleanly. */
    memset(&args, 0, sizeof(args));
    args.Operation = DXGK_OPERATION_DISCARD_CONTENT;
    s_null = AgxwMemoryPagingDiscardContentLocked(&oa_adapter, &args);

    /* Local segment address past pool end: rejected. */
    args.DiscardContent.hAllocation = &alloc;
    args.DiscardContent.SegmentId = AGXW_SEGMENT_LOCAL;
    args.DiscardContent.SegmentAddress.QuadPart = (LONGLONG)(OA_LOCAL_POOL_BASE + OA_LOCAL_POOL_SIZE);
    s_oob = AgxwMemoryPagingDiscardContentLocked(&oa_adapter, &args);

    OA_CHECK(NT_SUCCESS(s_local) && NT_SUCCESS(s_null) && !NT_SUCCESS(s_oob) &&
                 oa_env.memory_barriers > 0u,
             "DISCARD_CONTENT validates local range, handles NULL safely, and issues barrier "
             "(local 0x%08x, null 0x%08x, oob 0x%08x, barriers %u)",
             s_local, s_null, s_oob, oa_env.memory_barriers);
}

static void oa_transfer_virtual_42bit_all_dirs(void)
{
    AGXW_ALLOCATION alloc;
    HANDLE proc = (HANDLE)0x7001;
    /* 42-bit J813 VAs above 2^39 (0x80_0000_0000) — would fail old G14 39-bit check! */
    const uint64_t va_sys = UINT64_C(0x10000000000);
    const uint64_t va_loc1 = UINT64_C(0x10000100000);
    const uint64_t va_loc2 = UINT64_C(0x10000200000);
    uint8_t expect[65536];
    DXGK_BUILDPAGINGBUFFER_TRANSFERVIRTUAL t;
    NTSTATUS s_s2l, s_l2s, s_l2l_ov, s_busy;

    oa_reset("oa_transfer_virtual_42bit_all_dirs");
    oa_init_local_alloc(&alloc, 65536u, 0u);
    for (size_t i = 0; i < sizeof(expect); i++)
        expect[i] = (uint8_t)((i * 29u + 5u) & 0xffu);
    memcpy(oa_sys_ram, expect, sizeof(expect));

    /* Map 4 16 KiB pages for sys (walked only, no binding — eviction shape),
     * loc1 (walked only on G17 — proves walked local works without binding too!),
     * and loc2 (walked + direct binding, overlapping loc1 by 32 KiB: loc1=0x10000, loc2=0x18000). */
    for (unsigned p = 0; p < 4u; p++) {
        oa_add_page_map(proc, &alloc, va_sys + (uint64_t)p * 16384u,
                        OA_SIM_SYS_BASE + (uint64_t)p * 16384u,
                        NTASI_AGX_UAT_PERM_R | NTASI_AGX_UAT_PERM_W,
                        AGXW_DIRECT_CACHE_WRITECOMBINED, TRUE, FALSE);
        oa_add_page_map(proc, &alloc, va_loc1 + (uint64_t)p * 16384u,
                        OA_LOCAL_POOL_BASE + 0x10000u + (uint64_t)p * 16384u,
                        NTASI_AGX_UAT_PERM_R | NTASI_AGX_UAT_PERM_W,
                        AGXW_DIRECT_CACHE_WRITECOMBINED, TRUE, FALSE);
        oa_add_page_map(proc, &alloc, va_loc2 + (uint64_t)p * 16384u,
                        OA_LOCAL_POOL_BASE + 0x18000u + (uint64_t)p * 16384u,
                        NTASI_AGX_UAT_PERM_R | NTASI_AGX_UAT_PERM_W,
                        AGXW_DIRECT_CACHE_WRITECOMBINED, TRUE, TRUE);
    }

    /* 1. SYSTEM_TO_LOCAL (42-bit VA, uses PagingFrameWindow on system side + WC IoSpace on local). */
    memset(&t, 0, sizeof(t));
    t.hAllocation = &alloc;
    t.AllocationOffsetInBytes = 0u;
    t.TransferSizeInBytes = sizeof(expect);
    t.SourceVirtualAddress = va_sys;
    t.DestinationVirtualAddress = va_loc1;
    t.TransferDirection = DXGK_MEMORY_TRANSFER_SYSTEM_TO_LOCAL;
    s_s2l = AgxwMemoryPagingTransferVirtualLocked(&oa_adapter, proc, 0u, &t);
    int ok_s2l = NT_SUCCESS(s_s2l) && memcmp(oa_local_ram + 0x10000u, expect, sizeof(expect)) == 0;

    /* 2. LOCAL_TO_LOCAL overlapping (dst = loc2 at +0x18000 > src = loc1 at +0x10000). */
    t.SourceVirtualAddress = va_loc1;
    t.DestinationVirtualAddress = va_loc2;
    t.TransferDirection = DXGK_MEMORY_TRANSFER_LOCAL_TO_LOCAL;
    s_l2l_ov = AgxwMemoryPagingTransferVirtualLocked(&oa_adapter, proc, 0u, &t);
    int ok_l2l = NT_SUCCESS(s_l2l_ov) && memcmp(oa_local_ram + 0x18000u, expect, sizeof(expect)) == 0;

    /* 3. LOCAL_TO_SYSTEM eviction back to walked system RAM. */
    memset(oa_sys_ram, 0, sizeof(expect));
    t.SourceVirtualAddress = va_loc2;
    t.DestinationVirtualAddress = va_sys;
    t.TransferDirection = DXGK_MEMORY_TRANSFER_LOCAL_TO_SYSTEM;
    s_l2s = AgxwMemoryPagingTransferVirtualLocked(&oa_adapter, proc, 0u, &t);
    int ok_l2s = NT_SUCCESS(s_l2s) && memcmp(oa_sys_ram, expect, sizeof(expect)) == 0;

    /* 4. Busy allocation refused. */
    alloc.SubmissionReferenceCount = 1;
    s_busy = AgxwMemoryPagingTransferVirtualLocked(&oa_adapter, proc, 0u, &t);

    OA_CHECK(ok_s2l && ok_l2l && ok_l2s && s_busy == STATUS_DEVICE_BUSY &&
                 oa_env.reserved_window_maps > 0u &&
                 oa_env.reserved_window_maps == oa_env.reserved_window_unmaps &&
                 oa_env.io_wb_maps == 0u && oa_env.io_maps == oa_env.io_unmaps &&
                 oa_env.flush_write_buffers > 0u,
             "TRANSFER_VIRTUAL 42-bit S2L + overlapping L2L + L2S + reserved window + WC "
             "(s2l %d 0x%08x, l2l %d 0x%08x, l2s %d 0x%08x, busy 0x%08x, win %u/%u, wb %u)",
             ok_s2l, s_s2l, ok_l2l, s_l2l_ov, ok_l2s, s_l2s, s_busy,
             oa_env.reserved_window_maps, oa_env.reserved_window_unmaps, oa_env.io_wb_maps);
}

static void oa_fill_virtual_42bit_32bit_pattern(void)
{
    AGXW_ALLOCATION alloc;
    HANDLE proc = (HANDLE)0x7002;
    const uint64_t va_loc = UINT64_C(0x10000400000); /* > 2^39 */
    DXGK_BUILDPAGINGBUFFER_FILLVIRTUAL f;
    NTSTATUS s_ok, s_sub, s_busy;
    int full_ok = 1, sub_ok = 1;

    oa_reset("oa_fill_virtual_42bit_32bit_pattern");
    oa_init_local_alloc(&alloc, 65536u, 0u);
    /* Walked-only local pages (no direct binding) to prove FillVirtual walks paging root too! */
    for (unsigned p = 0; p < 4u; p++) {
        oa_add_page_map(proc, &alloc, va_loc + (uint64_t)p * 16384u,
                        OA_LOCAL_POOL_BASE + 0x20000u + (uint64_t)p * 16384u,
                        NTASI_AGX_UAT_PERM_R | NTASI_AGX_UAT_PERM_W,
                        AGXW_DIRECT_CACHE_WRITECOMBINED, TRUE, FALSE);
    }

    memset(&f, 0, sizeof(f));
    f.hAllocation = &alloc;
    f.AllocationOffsetInBytes = 0u;
    f.FillSizeInBytes = 65536u;
    f.FillPattern = 0x12345678u;
    f.DestinationVirtualAddress = va_loc;
    s_ok = AgxwMemoryPagingFillVirtualLocked(&oa_adapter, proc, &f);
    for (size_t i = 0; i < 65536u; i++) {
        uint8_t want = (uint8_t)(0x12345678u >> (8u * (unsigned)(i & 3u)));
        if (oa_local_ram[0x20000u + i] != want) full_ok = 0;
    }

    /* Non-4-byte-aligned subrange phase check: 13 bytes at offset 3 with 0xAABBCCDD. */
    f.AllocationOffsetInBytes = 3u;
    f.FillSizeInBytes = 13u;
    f.FillPattern = 0xaabbccddu;
    f.DestinationVirtualAddress = va_loc + 3u;
    s_sub = AgxwMemoryPagingFillVirtualLocked(&oa_adapter, proc, &f);
    for (size_t i = 0; i < 13u; i++) {
        uint8_t want = (uint8_t)(0xaabbccddu >> (8u * (unsigned)(i & 3u)));
        if (oa_local_ram[0x20000u + 3u + i] != want) sub_ok = 0;
    }

    /* Busy allocation refused. */
    alloc.SubmissionReferenceCount = 1;
    s_busy = AgxwMemoryPagingFillVirtualLocked(&oa_adapter, proc, &f);

    OA_CHECK(NT_SUCCESS(s_ok) && full_ok && NT_SUCCESS(s_sub) && sub_ok &&
                 s_busy == STATUS_DEVICE_BUSY && oa_env.flush_write_buffers > 0u &&
                 oa_env.io_wb_maps == 0u && oa_env.io_maps == oa_env.io_unmaps,
             "FILL_VIRTUAL 42-bit VA writes exact 32-bit pattern (no 8-bit truncation) via root walk "
             "(ok 0x%08x full %d, sub 0x%08x sub_ok %d, busy 0x%08x, wb %u)",
             s_ok, full_ok, s_sub, sub_ok, s_busy, oa_env.io_wb_maps);
}

int main(void)
{
    oa_caps_16_vs_17();
    oa_local_wc_only_s8();
    oa_transfer_sys_local_roundtrip();
    oa_transfer_local_to_local_overlap();
    oa_fill_local_32bit_pattern();
    oa_discard_local();
    oa_transfer_virtual_42bit_all_dirs();
    oa_fill_virtual_42bit_32bit_pattern();
    printf("OPTION-A END failures=%u\n", oa_fails);
    return oa_fails != 0u ? 1 : 0;
}
