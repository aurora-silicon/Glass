/* SPDX-License-Identifier: MIT */
#include "AppleSdHostDartCore.h"

#include "../../common/adt/AppleAdtCore.h"

#include <string.h>

static int
sd_read32(const struct ntasi_sd_dart_io *io, uint32_t offset, uint32_t *value)
{
    return io->read32(io->context, offset, value) == 0 ? NTASI_SD_DART_OK
                                                       : NTASI_SD_DART_ERR_IO;
}

static int
sd_write32(const struct ntasi_sd_dart_io *io, uint32_t offset, uint32_t value)
{
    return io->write32(io->context, offset, value) == 0 ? NTASI_SD_DART_OK
                                                        : NTASI_SD_DART_ERR_IO;
}

static struct apple_dart_io
sd_to_common_io(const struct ntasi_sd_dart_io *io)
{
    struct apple_dart_io common;

    memset(&common, 0, sizeof(common));
    common.ctx = io->context;
    common.read32 = io->read32;
    common.write32 = io->write32;
    common.barrier = io->barrier;
    return common;
}

static int
sd_map_common_rc(int rc)
{
    switch (rc) {
    case APPLE_DART_OK:
        return NTASI_SD_DART_OK;
    case APPLE_DART_ERR_ARGUMENT:
        return NTASI_SD_DART_ERR_ARGUMENT;
    case APPLE_DART_ERR_IO:
        return NTASI_SD_DART_ERR_IO;
    case APPLE_DART_ERR_PARAMS:
    case APPLE_DART_ERR_RANGE:
    case APPLE_DART_ERR_ALIGN:
        return NTASI_SD_DART_ERR_PARAMS;
    case APPLE_DART_ERR_PROTECTED:
        return NTASI_SD_DART_ERR_PROTECTED;
    case APPLE_DART_ERR_BUSY:
        return NTASI_SD_DART_ERR_BUSY;
    case APPLE_DART_ERR_TIMEOUT:
        return NTASI_SD_DART_ERR_TIMEOUT;
    case APPLE_DART_ERR_FAULT:
        return NTASI_SD_DART_ERR_FAULT;
    default:
        return NTASI_SD_DART_ERR_UNSUPPORTED;
    }
}

static int
sd_hw_info_from_snapshot(const struct ntasi_sd_dart_snapshot *snap,
                         struct apple_dart_hw_info *out)
{
    return apple_dart_decode_params((enum apple_dart_gen)snap->gen,
                                    snap->params0, snap->params4,
                                    snap->params8, snap->paramsc, out);
}

static int
sd_flush_sid(const struct apple_dart_hw_info *hw,
             const struct ntasi_sd_dart_io *io, uint32_t sid,
             uint32_t poll_attempts, uint32_t *poll_reads)
{
    struct apple_dart_io common = sd_to_common_io(io);
    uint32_t reads = 0u;
    int rc;

    rc = apple_dart_tlb_flush_sid(hw, &common, sid, poll_attempts, &reads);
    if (poll_reads != NULL)
        *poll_reads += reads;
    return sd_map_common_rc(rc);
}

static int
sd_readback_blocked(const struct apple_dart_hw_info *hw,
                    const struct ntasi_sd_dart_io *io, uint32_t sid)
{
    uint32_t tcr = 0u;
    uint32_t t;

    if (sd_read32(io, apple_dart_tcr_offset(hw->gen, sid), &tcr) !=
        NTASI_SD_DART_OK)
        return NTASI_SD_DART_ERR_IO;
    if (tcr != 0u)
        return NTASI_SD_DART_ERR_READBACK;

    for (t = 0u; t < hw->ttbr_count; ++t) {
        uint32_t ttbr = 0u;
        if (sd_read32(io, apple_dart_ttbr_offset(hw->gen, sid, t), &ttbr) !=
            NTASI_SD_DART_OK)
            return NTASI_SD_DART_ERR_IO;
        if (ttbr != 0u)
            return NTASI_SD_DART_ERR_READBACK;
    }

    return NTASI_SD_DART_OK;
}

static int
sd_block_stream(const struct apple_dart_hw_info *hw,
                const struct ntasi_sd_dart_io *io, uint32_t sid,
                uint32_t poll_attempts, uint32_t *poll_reads)
{
    struct apple_dart_io common = sd_to_common_io(io);
    int clean = 1;
    uint32_t t;

    if (apple_dart_stream_disable(hw, &common, sid) != APPLE_DART_OK)
        clean = 0;
    if (sd_write32(io, apple_dart_tcr_offset(hw->gen, sid), 0u) !=
        NTASI_SD_DART_OK)
        clean = 0;
    for (t = 0u; t < hw->ttbr_count; ++t) {
        if (sd_write32(io, apple_dart_ttbr_offset(hw->gen, sid, t), 0u) !=
            NTASI_SD_DART_OK)
            clean = 0;
    }
    if (sd_flush_sid(hw, io, sid, poll_attempts, poll_reads) !=
        NTASI_SD_DART_OK)
        clean = 0;
    if (sd_readback_blocked(hw, io, sid) != NTASI_SD_DART_OK)
        clean = 0;
    return clean ? NTASI_SD_DART_OK : NTASI_SD_DART_ERR_ROLLBACK;
}

/* ==========================================================================
 * Live ADT SDXC DART + real SID discovery (/arm-io* dual-die safe)
 * ========================================================================== */

struct sd_dart_adt_walk {
    uint32_t pass;

    /* Per-/arm-io* root ranges (single array, no duplicate APPLE_ADT_ARMIO_ROOT) */
    const char *cur_armio_ptr;
    uint32_t cur_armio_range_count;
    APPLE_ADT_ARMIO_RANGE cur_armio_ranges[APPLE_ADT_MAX_ARMIO_RANGES];

    /* Pass 0: endpoint under /arm-io* / apcie* */
    const char *cur_ep_ptr;
    uint32_t cur_ep_is_sdxc;
    uint32_t cur_ep_iommu_parent;
    uint32_t cur_ep_iommus_phandle;
    uint32_t cur_ep_iommus_sid;
    uint32_t cur_ep_has_iommus;

    uint32_t target_phandle;
    uint32_t target_iommus_phandle;
    uint32_t target_iommus_sid;
    uint32_t target_has_iommus;

    /* Pass 1: /arm-io* / dart-apcie* + child mappers */
    const char *cur_dart_ptr;
    uint64_t cur_dart_bus;
    uint64_t cur_dart_size;
    enum apple_dart_gen cur_dart_gen;
    uint32_t cur_dart_have_compat;
    uint32_t cur_dart_matched;
    uint32_t cur_dart_matched_via_iommus;
    uint32_t cur_dart_matched_mapper_has_reg;
    uint32_t cur_dart_matched_mapper_reg;
    uint32_t cur_dart_matched_mapper;

    const char *cur_mapper_ptr;
    uint32_t cur_mapper_phandle;
    uint32_t cur_mapper_has_reg;
    uint32_t cur_mapper_reg;

    /* Committed match */
    uint32_t matched;
    enum apple_dart_gen matched_gen;
    uint64_t matched_pa;
    uint64_t matched_size;
    uint32_t matched_phandle;
    uint32_t matched_sid;
    uint32_t matched_sid_source;
};

static void
sd_adt_commit_endpoint(struct sd_dart_adt_walk *w)
{
    if (w->cur_ep_is_sdxc && w->target_phandle == 0u &&
        w->target_iommus_phandle == 0u) {
        if (w->cur_ep_has_iommus && w->cur_ep_iommus_phandle != 0u) {
            w->target_has_iommus = 1u;
            w->target_iommus_phandle = w->cur_ep_iommus_phandle;
            w->target_iommus_sid = w->cur_ep_iommus_sid;
        }
        if (w->cur_ep_iommu_parent != 0u) {
            w->target_phandle = w->cur_ep_iommu_parent;
        }
    }
    w->cur_ep_ptr = NULL;
    w->cur_ep_is_sdxc = 0u;
    w->cur_ep_iommu_parent = 0u;
    w->cur_ep_iommus_phandle = 0u;
    w->cur_ep_iommus_sid = 0u;
    w->cur_ep_has_iommus = 0u;
}

static void
sd_adt_commit_mapper(struct sd_dart_adt_walk *w)
{
    if (w->cur_mapper_ptr != NULL && w->cur_mapper_phandle != 0u) {
        if (w->target_has_iommus &&
            w->cur_mapper_phandle == w->target_iommus_phandle) {
            w->cur_dart_matched = 1u;
            w->cur_dart_matched_via_iommus = 1u;
            w->cur_dart_matched_mapper = 1u;
            w->cur_dart_matched_mapper_has_reg = w->cur_mapper_has_reg;
            w->cur_dart_matched_mapper_reg = w->cur_mapper_reg;
        } else if (w->target_phandle != 0u &&
                   w->cur_mapper_phandle == w->target_phandle) {
            w->cur_dart_matched = 1u;
            w->cur_dart_matched_mapper = 1u;
            w->cur_dart_matched_mapper_has_reg = w->cur_mapper_has_reg;
            w->cur_dart_matched_mapper_reg = w->cur_mapper_reg;
        }
    }
    w->cur_mapper_ptr = NULL;
    w->cur_mapper_phandle = 0u;
    w->cur_mapper_has_reg = 0u;
    w->cur_mapper_reg = 0u;
}

static void
sd_adt_commit_dart(struct sd_dart_adt_walk *w)
{
    sd_adt_commit_mapper(w);
    if (w->cur_dart_matched && w->cur_dart_size >= APPLE_DART_MIN_APERTURE_SIZE &&
        !w->matched) {
        uint64_t pa = AppleAdtTranslateArmIoAddr(w->cur_armio_ranges,
                                                w->cur_armio_range_count,
                                                w->cur_dart_bus,
                                                w->cur_dart_size);

        if (pa >= UINT64_C(0x100000000) && (pa & UINT64_C(0x3fff)) == 0ULL &&
            pa <= UINT64_MAX - w->cur_dart_size) {
            uint32_t sid = 0u;
            uint32_t sid_source = NTASI_SD_DART_SID_SOURCE_NONE;

            /*
             * Never use a parent dart-* node's `sid` property as the PCIe
             * endpoint SID: on real Apple ADTs (e.g. j516c dart-apcie1),
             * `sid = 0x0f` names the reserved PIODMA stream while the PCIe
             * port endpoint's child `mapper-apcie*` (no `reg`) maps to SID 1.
             */
            if (w->cur_dart_matched_via_iommus) {
                sid = w->target_iommus_sid;
                sid_source = NTASI_SD_DART_SID_SOURCE_IOMMUS;
            } else if (w->cur_dart_matched_mapper_has_reg) {
                sid = w->cur_dart_matched_mapper_reg;
                sid_source = NTASI_SD_DART_SID_SOURCE_MAPPER_REG;
            } else if (w->cur_dart_matched_mapper) {
                /* Standard Apple ADT PCIe RID2SID port mapper (no reg prop):
                 * PCIe port endpoint maps to SID 1. */
                sid = 1u;
                sid_source = NTASI_SD_DART_SID_SOURCE_PCIE_DEFAULT;
            }

            if (sid_source != NTASI_SD_DART_SID_SOURCE_NONE) {
                uint32_t max_sids = (w->cur_dart_gen == APPLE_DART_GEN_T8020 ||
                                     w->cur_dart_gen == APPLE_DART_GEN_T6000)
                                        ? APPLE_DART_T8020_DEFAULT_SIDS
                                        : APPLE_DART_T8110_MAX_SIDS;
                if (sid < max_sids) {
                    w->matched = 1u;
                    w->matched_gen = w->cur_dart_gen;
                    w->matched_pa = pa;
                    w->matched_size = w->cur_dart_size;
                    w->matched_phandle = w->cur_dart_matched_via_iommus
                                             ? w->target_iommus_phandle
                                             : w->target_phandle;
                    w->matched_sid = sid;
                    w->matched_sid_source = sid_source;
                }
            }
        }
    }

    w->cur_dart_ptr = NULL;
    w->cur_dart_bus = 0ULL;
    w->cur_dart_size = 0ULL;
    w->cur_dart_gen = APPLE_DART_GEN_UNKNOWN;
    w->cur_dart_have_compat = 0u;
    w->cur_dart_matched = 0u;
    w->cur_dart_matched_via_iommus = 0u;
    w->cur_dart_matched_mapper_has_reg = 0u;
    w->cur_dart_matched_mapper_reg = 0u;
    w->cur_dart_matched_mapper = 0u;
}

static int
sd_adt_walk_cb(const char *const *path, const uint32_t *pathLen,
               uint32_t depth, const char *propName, const uint8_t *propVal,
               uint32_t propSize, uint32_t propRawSize, void *userCtx)
{
    struct sd_dart_adt_walk *w = (struct sd_dart_adt_walk *)userCtx;
    (void)propRawSize;

    if (depth == 1u) {
        if (AppleAdtHasPrefix(path[1], pathLen[1], "arm-io")) {
            if (w->cur_armio_ptr != path[1]) {
                if (w->pass == 0u) {
                    sd_adt_commit_endpoint(w);
                    if (w->target_phandle != 0u || w->target_has_iommus)
                        return 0;
                } else {
                    sd_adt_commit_dart(w);
                    if (w->matched != 0u)
                        return 0;
                }
                w->cur_armio_ptr = path[1];
                w->cur_armio_range_count = 0u;
            }
            if (AppleAdtStrEq(propName, 32u, "ranges") && propSize >= 24u) {
                w->cur_armio_range_count = AppleAdtParseArmIoRanges(
                    propVal, propSize, w->cur_armio_ranges,
                    APPLE_ADT_MAX_ARMIO_RANGES);
            }
        } else if (w->cur_armio_ptr != NULL) {
            if (w->pass == 0u) {
                sd_adt_commit_endpoint(w);
                if (w->target_phandle != 0u || w->target_has_iommus)
                    return 0;
            } else {
                sd_adt_commit_dart(w);
                if (w->matched != 0u)
                    return 0;
            }
            w->cur_armio_ptr = NULL;
            w->cur_armio_range_count = 0u;
        }
        return 1;
    }

    if (depth < 2u || !AppleAdtHasPrefix(path[1], pathLen[1], "arm-io"))
        return 1;

    if (w->pass == 0u) {
        if (depth >= 3u && AppleAdtHasPrefix(path[2], pathLen[2], "apcie")) {
            const char *leaf = path[depth];
            uint32_t leafLen = pathLen[depth];
            if (leaf != w->cur_ep_ptr) {
                sd_adt_commit_endpoint(w);
                if (w->target_phandle != 0u || w->target_has_iommus)
                    return 0;
                w->cur_ep_ptr = leaf;
                if (AppleAdtStrEq(leaf, leafLen, "pcie-sdreader") ||
                    AppleAdtStrEq(leaf, leafLen, "sdxc")) {
                    w->cur_ep_is_sdxc = 1u;
                }
            }
            if (AppleAdtStrEq(propName, 32u, "compatible")) {
                if (AppleAdtCompatListContains(propVal, propSize, "pci17a0,9755") ||
                    AppleAdtCompatListContains(propVal, propSize, "pcie-sdreader") ||
                    AppleAdtCompatListContains(propVal, propSize, "sdxc")) {
                    w->cur_ep_is_sdxc = 1u;
                }
            } else if (AppleAdtStrEq(propName, 32u, "iommu-parent") &&
                       propSize >= 4u) {
                w->cur_ep_iommu_parent = AppleAdtRd32(propVal);
            } else if (AppleAdtStrEq(propName, 32u, "iommus") &&
                       propSize >= 8u) {
                w->cur_ep_has_iommus = 1u;
                w->cur_ep_iommus_phandle = AppleAdtRd32(propVal + 0u);
                w->cur_ep_iommus_sid = AppleAdtRd32(propVal + 4u);
            }
        } else if (w->cur_ep_ptr != NULL) {
            sd_adt_commit_endpoint(w);
            if (w->target_phandle != 0u || w->target_has_iommus)
                return 0;
        }
        return 1;
    }

    if (AppleAdtHasPrefix(path[2], pathLen[2], "dart-apcie")) {
        if (path[2] != w->cur_dart_ptr) {
            sd_adt_commit_dart(w);
            if (w->matched != 0u)
                return 0;
            w->cur_dart_ptr = path[2];
        }
        if (depth == 2u) {
            if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 16u) {
                w->cur_dart_bus = AppleAdtRd64(propVal + 0u);
                w->cur_dart_size = AppleAdtRd64(propVal + 8u);
            } else if (AppleAdtStrEq(propName, 32u, "compatible")) {
                enum apple_dart_gen g =
                    apple_dart_classify_compat_list(propVal, propSize);
                if (!w->cur_dart_have_compat) {
                    w->cur_dart_gen = g;
                    w->cur_dart_have_compat = 1u;
                } else if (w->cur_dart_gen != g) {
                    w->cur_dart_gen = APPLE_DART_GEN_CONFLICT;
                }
            } else if (AppleAdtStrEq(propName, 32u, "AAPL,phandle") &&
                       propSize >= 4u) {
                uint32_t ph = AppleAdtRd32(propVal);
                if (w->target_has_iommus && ph == w->target_iommus_phandle) {
                    w->cur_dart_matched = 1u;
                    w->cur_dart_matched_via_iommus = 1u;
                } else if (w->target_phandle != 0u && ph == w->target_phandle) {
                    w->cur_dart_matched = 1u;
                }
            }
        } else if (depth == 3u) {
            if (path[3] != w->cur_mapper_ptr) {
                sd_adt_commit_mapper(w);
                w->cur_mapper_ptr = path[3];
            }
            if (AppleAdtStrEq(propName, 32u, "AAPL,phandle") &&
                propSize >= 4u) {
                w->cur_mapper_phandle = AppleAdtRd32(propVal);
            } else if (AppleAdtStrEq(propName, 32u, "reg") && propSize >= 4u) {
                w->cur_mapper_has_reg = 1u;
                w->cur_mapper_reg = AppleAdtRd32(propVal);
            }
        }
    } else if (w->cur_dart_ptr != NULL) {
        sd_adt_commit_dart(w);
        if (w->matched != 0u)
            return 0;
    }

    return 1;
}

int
ntasi_sd_dart_discover_from_adt(const uint8_t *adt_buf, uint32_t adt_size,
                                struct ntasi_sd_dart_adt_info *out)
{
    struct sd_dart_adt_walk w;

    if (out == NULL)
        return 0;
    memset(out, 0, sizeof(*out));
    if (adt_buf == NULL || adt_size < 8u)
        return 0;

    memset(&w, 0, sizeof(w));
    w.pass = 0u;
    if (!AppleAdtWalkProps(adt_buf, adt_size, sd_adt_walk_cb, &w))
        return 0;
    sd_adt_commit_endpoint(&w);
    if (w.target_phandle == 0u && !w.target_has_iommus)
        return 0;

    w.pass = 1u;
    w.cur_armio_ptr = NULL;
    w.cur_armio_range_count = 0u;
    if (!AppleAdtWalkProps(adt_buf, adt_size, sd_adt_walk_cb, &w))
        return 0;
    sd_adt_commit_dart(&w);
    if (!w.matched)
        return 0;

    out->found = 1u;
    out->gen = w.matched_gen;
    out->iommu_phandle = w.matched_phandle;
    out->sid = w.matched_sid;
    out->sid_source = w.matched_sid_source;
    out->dart_pa = w.matched_pa;
    out->dart_size = w.matched_size;
    return 1;
}

/* ==========================================================================
 * Generation-aware DART probe / bypass / disable (T6000/T8020 + T8110 v1..v2.4)
 * ========================================================================== */

int
ntasi_sd_dart_probe_gen(struct ntasi_sd_dart_snapshot *snapshot,
                        const struct ntasi_sd_dart_io *io,
                        enum apple_dart_gen gen,
                        uint32_t aperture_len,
                        uint32_t sid)
{
    struct apple_dart_io common;
    struct apple_dart_hw_info hw;
    int rc;

    if (snapshot == NULL || io == NULL || io->read32 == NULL ||
        sid > NTASI_SD_DART_MAX_SID)
        return NTASI_SD_DART_ERR_ARGUMENT;

    memset(snapshot, 0, sizeof(*snapshot));

    /* Gen3 / unknown / conflicting DARTs fail closed with ZERO MMIO touches. */
    if (gen != APPLE_DART_GEN_T6000 && gen != APPLE_DART_GEN_T8020 &&
        gen != APPLE_DART_GEN_T8110)
        return NTASI_SD_DART_ERR_UNSUPPORTED;

    if (aperture_len < APPLE_DART_MIN_APERTURE_SIZE)
        return NTASI_SD_DART_ERR_PARAMS;

    common = sd_to_common_io(io);
    rc = apple_dart_probe_hw(&common, gen, aperture_len, &hw);
    if (rc != APPLE_DART_OK)
        return sd_map_common_rc(rc);

    snapshot->params0 = hw.params1;
    snapshot->params4 = hw.params2;
    snapshot->params8 = hw.params3;
    snapshot->paramsc = hw.params4;
    snapshot->page_shift = (uint8_t)hw.page_shift;
    snapshot->pa_width = (uint8_t)hw.pa_width;
    snapshot->sid_count = (uint16_t)hw.sid_count;
    snapshot->gen = (uint8_t)hw.gen;
    snapshot->version = (uint16_t)hw.version;

    if (hw.page_shift != NTASI_SD_DART_PAGE_SHIFT || sid >= hw.sid_count)
        return NTASI_SD_DART_ERR_PARAMS;
    if (!hw.supports_bypass)
        return NTASI_SD_DART_ERR_UNSUPPORTED;

    if (gen == APPLE_DART_GEN_T6000 || gen == APPLE_DART_GEN_T8020) {
        uint32_t t;
        uint32_t any_ttbr_valid = 0u;
        uint32_t any_ttbr_nonzero = 0u;

        if (sd_read32(io, APPLE_DART_T8020_REG_CONFIG, &snapshot->protect) != 0 ||
            sd_read32(io, apple_dart_tcr_offset(gen, sid), &snapshot->tcr) != 0 ||
            sd_read32(io, APPLE_DART_T8020_REG_STREAM_COMMAND,
                      &snapshot->tlb_command) != 0 ||
            sd_read32(io, APPLE_DART_T8020_REG_ENABLED_STREAMS,
                      &snapshot->enabled_streams) != 0 ||
            sd_read32(io, APPLE_DART_T8020_REG_ERROR, &snapshot->error) != 0)
            return NTASI_SD_DART_ERR_IO;

        for (t = 0u; t < hw.ttbr_count; ++t) {
            uint32_t tt = 0u;
            if (sd_read32(io, apple_dart_ttbr_offset(gen, sid, t), &tt) != 0)
                return NTASI_SD_DART_ERR_IO;
            if (t == 0u)
                snapshot->ttbr = tt;
            if (tt != 0u)
                any_ttbr_nonzero = 1u;
            if ((tt & APPLE_DART_T8020_TTBR_VALID) != 0u)
                any_ttbr_valid = 1u;
        }

        if ((snapshot->protect & APPLE_DART_T8020_CONFIG_LOCK) != 0u)
            return NTASI_SD_DART_ERR_PROTECTED;
        if ((snapshot->tlb_command & APPLE_DART_T8020_CMD_BUSY) != 0u)
            return NTASI_SD_DART_ERR_BUSY;
        if ((snapshot->error & APPLE_DART_T8020_ERROR_FLAG) != 0u)
            return NTASI_SD_DART_ERR_FAULT;

        snapshot->stream_enabled =
            (snapshot->enabled_streams & (UINT32_C(1) << sid)) != 0u ? 1u : 0u;
        snapshot->preexisting_bypass =
            (snapshot->tcr == APPLE_DART_T8020_TCR_FULL_BYPASS &&
             any_ttbr_nonzero == 0u)
                ? 1u
                : 0u;

        if (any_ttbr_valid != 0u ||
            (snapshot->tcr != 0u &&
             snapshot->tcr != APPLE_DART_T8020_TCR_TRANSLATE_ENABLE &&
             snapshot->tcr != APPLE_DART_T8020_TCR_FULL_BYPASS) ||
            (snapshot->stream_enabled != 0u &&
             snapshot->preexisting_bypass == 0u))
            return NTASI_SD_DART_ERR_LIVE;

        snapshot->sid = (uint8_t)sid;
        snapshot->valid = 1u;
        return NTASI_SD_DART_OK;
    }

    /* T8110 (v1 and v2.2+/v2.4) */
    if (sd_read32(io, NTASI_SD_DART_PROTECT, &snapshot->protect) != 0 ||
        sd_read32(io, apple_dart_tcr_offset(gen, sid), &snapshot->tcr) != 0 ||
        sd_read32(io, apple_dart_ttbr_offset(gen, sid, 0u), &snapshot->ttbr) != 0 ||
        sd_read32(io, NTASI_SD_DART_TLB_COMMAND, &snapshot->tlb_command) != 0 ||
        sd_read32(io, NTASI_SD_DART_ENABLE_STREAMS + (sid >> 5) * 4u,
                  &snapshot->enabled_streams) != 0 ||
        sd_read32(io, NTASI_SD_DART_ERROR, &snapshot->error) != 0 ||
        sd_read32(io, NTASI_SD_DART_ERROR_STREAMS,
                  &snapshot->error_streams) != 0)
        return NTASI_SD_DART_ERR_IO;

    if ((snapshot->protect & NTASI_SD_DART_PROTECT_TCR_TTBR) != 0u)
        return NTASI_SD_DART_ERR_PROTECTED;
    if ((snapshot->tlb_command & NTASI_SD_DART_TLB_BUSY) != 0u)
        return NTASI_SD_DART_ERR_BUSY;

    snapshot->stream_enabled =
        (snapshot->enabled_streams & (UINT32_C(1) << (sid & 31u))) != 0u
            ? 1u
            : 0u;
    snapshot->preexisting_bypass =
        (snapshot->tcr == NTASI_SD_DART_TCR_FULL_BYPASS && snapshot->ttbr == 0u)
            ? 1u
            : 0u;

    if ((snapshot->error & NTASI_SD_DART_ERROR_FLAG) != 0u ||
        snapshot->error_streams != 0u)
        return NTASI_SD_DART_ERR_FAULT;

    if (hw.has_block_error) {
        uint32_t blk = 0u;
        if (sd_read32(io, APPLE_DART_T8110_REG_BLOCK_ERROR, &blk) != 0)
            return NTASI_SD_DART_ERR_IO;
        if ((blk & APPLE_DART_T8110_BLOCK_ERROR_MASK) != 0u)
            return NTASI_SD_DART_ERR_FAULT;
    }

    if (hw.has_v2_tlbi) {
        uint32_t words = (hw.sid_count + 31u) / 32u;
        if (words <= APPLE_DART_T8110_MAX_EXCEPTION_WORDS &&
            aperture_len >= APPLE_DART_T8110_REG_EXCEPTION_BASE + words * 4u) {
            uint32_t i;
            for (i = 0u; i < words; ++i) {
                uint32_t exc = 0u;
                if (sd_read32(io, APPLE_DART_T8110_REG_EXCEPTION_BASE + i * 4u,
                              &exc) != 0)
                    return NTASI_SD_DART_ERR_IO;
                if (exc != 0u)
                    return NTASI_SD_DART_ERR_FAULT;
            }
        }
    }

    if ((snapshot->ttbr & NTASI_SD_DART_TTBR_VALID) != 0u ||
        (snapshot->tcr != 0u &&
         snapshot->tcr != NTASI_SD_DART_TCR_TRANSLATE &&
         snapshot->tcr != NTASI_SD_DART_TCR_FULL_BYPASS) ||
        (snapshot->stream_enabled != 0u &&
         snapshot->preexisting_bypass == 0u))
        return NTASI_SD_DART_ERR_LIVE;

    snapshot->sid = (uint8_t)sid;
    snapshot->valid = 1u;
    return NTASI_SD_DART_OK;
}

int
ntasi_sd_dart_probe(struct ntasi_sd_dart_snapshot *snapshot,
                    const struct ntasi_sd_dart_io *io, uint32_t sid)
{
    return ntasi_sd_dart_probe_gen(snapshot, io, APPLE_DART_GEN_T8110,
                                   APPLE_DART_MIN_APERTURE_SIZE, sid);
}

static int
sd_fail_after_write(struct ntasi_sd_dart_domain *domain,
                    const struct apple_dart_hw_info *hw,
                    const struct ntasi_sd_dart_io *io, uint32_t sid,
                    uint32_t poll_attempts, int failure_status)
{
    domain->failure_status = failure_status;
    domain->bypass_enabled = 0;
    domain->rollback_status =
        sd_block_stream(hw, io, sid, poll_attempts, &domain->poll_reads);
    return domain->rollback_status == NTASI_SD_DART_OK
               ? failure_status
               : NTASI_SD_DART_ERR_ROLLBACK;
}

int
ntasi_sd_dart_enable_bypass_gen(struct ntasi_sd_dart_domain *domain,
                                const struct ntasi_sd_dart_io *io,
                                enum apple_dart_gen gen,
                                uint32_t aperture_len,
                                int bus_master_clear,
                                uint32_t sid,
                                uint32_t poll_attempts)
{
    struct apple_dart_hw_info hw;
    struct apple_dart_io common;
    uint32_t bypass_tcr;
    uint32_t tcr = 0u;
    uint32_t t;
    int status;

    if (domain == NULL || io == NULL || io->read32 == NULL ||
        io->write32 == NULL || io->barrier == NULL ||
        (bus_master_clear != 0 && bus_master_clear != 1) ||
        sid > NTASI_SD_DART_MAX_SID || poll_attempts == 0u ||
        poll_attempts > NTASI_SD_DART_MAX_POLLS)
        return NTASI_SD_DART_ERR_ARGUMENT;
    if (bus_master_clear == 0)
        return NTASI_SD_DART_ERR_BUS_MASTER_ACTIVE;

    memset(domain, 0, sizeof(*domain));
    status = ntasi_sd_dart_probe_gen(&domain->initial, io, gen, aperture_len,
                                     sid);
    if (status != NTASI_SD_DART_OK) {
        domain->failure_status = status;
        return status;
    }

    if (sd_hw_info_from_snapshot(&domain->initial, &hw) != APPLE_DART_OK) {
        domain->failure_status = NTASI_SD_DART_ERR_PARAMS;
        return NTASI_SD_DART_ERR_PARAMS;
    }
    bypass_tcr = apple_dart_tcr_bypass_bits(&hw);
    if (bypass_tcr == 0u) {
        domain->failure_status = NTASI_SD_DART_ERR_UNSUPPORTED;
        return NTASI_SD_DART_ERR_UNSUPPORTED;
    }

    domain->writes_started = 1;
    status = sd_block_stream(&hw, io, sid, poll_attempts, &domain->poll_reads);
    if (status != NTASI_SD_DART_OK)
        return sd_fail_after_write(domain, &hw, io, sid, poll_attempts, status);

    if (sd_write32(io, apple_dart_tcr_offset(hw.gen, sid), bypass_tcr) !=
        NTASI_SD_DART_OK)
        return sd_fail_after_write(domain, &hw, io, sid, poll_attempts,
                                   NTASI_SD_DART_ERR_IO);
    if (io->barrier(io->context) != 0)
        return sd_fail_after_write(domain, &hw, io, sid, poll_attempts,
                                   NTASI_SD_DART_ERR_IO);

    if (sd_read32(io, apple_dart_tcr_offset(hw.gen, sid), &tcr) != 0 ||
        tcr != bypass_tcr)
        return sd_fail_after_write(domain, &hw, io, sid, poll_attempts,
                                   NTASI_SD_DART_ERR_READBACK);
    for (t = 0u; t < hw.ttbr_count; ++t) {
        uint32_t ttbr = 0u;
        if (sd_read32(io, apple_dart_ttbr_offset(hw.gen, sid, t), &ttbr) != 0 ||
            ttbr != 0u)
            return sd_fail_after_write(domain, &hw, io, sid, poll_attempts,
                                       NTASI_SD_DART_ERR_READBACK);
    }

    status = sd_flush_sid(&hw, io, sid, poll_attempts, &domain->poll_reads);
    if (status != NTASI_SD_DART_OK)
        return sd_fail_after_write(domain, &hw, io, sid, poll_attempts, status);

    common = sd_to_common_io(io);
    if (apple_dart_stream_enable(&hw, &common, sid) != APPLE_DART_OK)
        return sd_fail_after_write(domain, &hw, io, sid, poll_attempts,
                                   NTASI_SD_DART_ERR_IO);

    domain->failure_status = NTASI_SD_DART_OK;
    domain->rollback_status = NTASI_SD_DART_OK;
    domain->bypass_enabled = 1;
    return NTASI_SD_DART_OK;
}

int
ntasi_sd_dart_enable_bypass(struct ntasi_sd_dart_domain *domain,
                            const struct ntasi_sd_dart_io *io,
                            int bus_master_clear, uint32_t sid,
                            uint32_t poll_attempts)
{
    return ntasi_sd_dart_enable_bypass_gen(domain, io, APPLE_DART_GEN_T8110,
                                           APPLE_DART_MIN_APERTURE_SIZE,
                                           bus_master_clear, sid,
                                           poll_attempts);
}

int
ntasi_sd_dart_disable_gen(struct ntasi_sd_dart_domain *domain,
                          const struct ntasi_sd_dart_io *io,
                          enum apple_dart_gen gen,
                          uint32_t aperture_len,
                          int bus_master_clear,
                          uint32_t sid,
                          uint32_t poll_attempts)
{
    struct apple_dart_hw_info hw;
    struct apple_dart_io common;
    int status;

    if (domain == NULL || io == NULL || io->read32 == NULL ||
        io->write32 == NULL || io->barrier == NULL ||
        (bus_master_clear != 0 && bus_master_clear != 1) ||
        sid > NTASI_SD_DART_MAX_SID || poll_attempts == 0u ||
        poll_attempts > NTASI_SD_DART_MAX_POLLS)
        return NTASI_SD_DART_ERR_ARGUMENT;
    if (bus_master_clear == 0)
        return NTASI_SD_DART_ERR_BUS_MASTER_ACTIVE;

    if (gen != APPLE_DART_GEN_T6000 && gen != APPLE_DART_GEN_T8020 &&
        gen != APPLE_DART_GEN_T8110)
        return NTASI_SD_DART_ERR_UNSUPPORTED;

    if (domain->initial.valid && domain->initial.gen == (uint8_t)gen) {
        if (sd_hw_info_from_snapshot(&domain->initial, &hw) != APPLE_DART_OK)
            return NTASI_SD_DART_ERR_PARAMS;
    } else {
        common = sd_to_common_io(io);
        status = apple_dart_probe_hw(&common, gen, aperture_len, &hw);
        if (status != APPLE_DART_OK)
            return sd_map_common_rc(status);
    }

    if (sid >= hw.sid_count)
        return NTASI_SD_DART_ERR_ARGUMENT;

    status = sd_block_stream(&hw, io, sid, poll_attempts, &domain->poll_reads);
    domain->bypass_enabled = 0;
    domain->rollback_status = status;
    return status;
}

int
ntasi_sd_dart_disable(struct ntasi_sd_dart_domain *domain,
                      const struct ntasi_sd_dart_io *io,
                      int bus_master_clear, uint32_t sid,
                      uint32_t poll_attempts)
{
    return ntasi_sd_dart_disable_gen(domain, io, APPLE_DART_GEN_T8110,
                                     APPLE_DART_MIN_APERTURE_SIZE,
                                     bus_master_clear, sid, poll_attempts);
}
