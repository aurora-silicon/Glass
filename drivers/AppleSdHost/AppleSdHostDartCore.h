/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_SDHOST_DART_CORE_H
#define NTASI_APPLE_SDHOST_DART_CORE_H

#include <stdint.h>

#include "../../common/dart/AppleDartCommon.h"

#define NTASI_SD_DART_PARAMS0                  APPLE_DART_REG_PARAMS1
#define NTASI_SD_DART_PARAMS4                  APPLE_DART_REG_PARAMS2
#define NTASI_SD_DART_PARAMS8                  APPLE_DART_T8110_REG_PARAMS3
#define NTASI_SD_DART_PARAMSC                  APPLE_DART_T8110_REG_PARAMS4
#define NTASI_SD_DART_TLB_COMMAND              APPLE_DART_T8110_REG_TLB_CMD
#define NTASI_SD_DART_ERROR                    APPLE_DART_T8110_REG_ERROR
#define NTASI_SD_DART_ERROR_STREAMS            APPLE_DART_T8110_REG_ERROR_STREAMS
#define NTASI_SD_DART_PROTECT                  APPLE_DART_T8110_REG_PROTECT
#define NTASI_SD_DART_ENABLE_STREAMS           APPLE_DART_T8110_REG_ENABLE_STREAMS
#define NTASI_SD_DART_DISABLE_STREAMS          APPLE_DART_T8110_REG_DISABLE_STREAMS
#define NTASI_SD_DART_TCR_BASE                 APPLE_DART_T8110_REG_TCR_BASE
#define NTASI_SD_DART_TTBR_BASE                APPLE_DART_T8110_REG_TTBR_BASE

#define NTASI_SD_DART_PARAMS0_PAGE_SHIFT_MASK  APPLE_DART_PARAMS1_PAGE_SHIFT_MASK
#define NTASI_SD_DART_PARAMS0_PAGE_SHIFT_SHIFT APPLE_DART_PARAMS1_PAGE_SHIFT_SHIFT
#define NTASI_SD_DART_PARAMS4_FULL_BYPASS      APPLE_DART_PARAMS2_BYPASS_SUPPORT
#define NTASI_SD_DART_PARAMS8_PA_WIDTH_MASK    APPLE_DART_T8110_PARAMS3_PA_WIDTH_MASK
#define NTASI_SD_DART_PARAMS8_PA_WIDTH_SHIFT   APPLE_DART_T8110_PARAMS3_PA_WIDTH_SHIFT
#define NTASI_SD_DART_PARAMSC_SID_COUNT_MASK   APPLE_DART_T8110_PARAMS4_SID_COUNT_MASK
#define NTASI_SD_DART_PROTECT_TCR_TTBR         APPLE_DART_T8110_PROTECT_TTBR_TCR

#define NTASI_SD_DART_TLB_BUSY                 APPLE_DART_T8110_TLB_BUSY
#define NTASI_SD_DART_ERROR_FLAG               APPLE_DART_T8110_ERROR_FLAG
#define NTASI_SD_DART_TLB_FLUSH_SID            APPLE_DART_T8110_TLB_CMD_FLUSH_SID
#define NTASI_SD_DART_TCR_TRANSLATE            APPLE_DART_T8110_TCR_TRANSLATE_ENABLE
#define NTASI_SD_DART_TCR_BYPASS_DART          APPLE_DART_T8110_TCR_BYPASS_DART
#define NTASI_SD_DART_TCR_BYPASS_DAPF          APPLE_DART_T8110_TCR_BYPASS_DAPF
#define NTASI_SD_DART_TCR_FULL_BYPASS          APPLE_DART_T8110_TCR_FULL_BYPASS
#define NTASI_SD_DART_TTBR_VALID               APPLE_DART_T8110_TTBR_VALID
#define NTASI_SD_DART_PAGE_SHIFT               14u
#define NTASI_SD_DART_MAX_SID                  255u
#define NTASI_SD_DART_MAX_POLLS                4096u

#define NTASI_SD_DART_SID_SOURCE_NONE          0u
#define NTASI_SD_DART_SID_SOURCE_IOMMUS        1u
#define NTASI_SD_DART_SID_SOURCE_MAPPER_REG    2u
#define NTASI_SD_DART_SID_SOURCE_DART_PROP     3u
#define NTASI_SD_DART_SID_SOURCE_PCIE_DEFAULT  4u

enum ntasi_sd_dart_status {
    NTASI_SD_DART_OK = 0,
    NTASI_SD_DART_ERR_ARGUMENT = -100,
    NTASI_SD_DART_ERR_IO = -101,
    NTASI_SD_DART_ERR_PARAMS = -102,
    NTASI_SD_DART_ERR_UNSUPPORTED = -103,
    NTASI_SD_DART_ERR_PROTECTED = -104,
    NTASI_SD_DART_ERR_BUSY = -105,
    NTASI_SD_DART_ERR_BUS_MASTER_ACTIVE = -106,
    NTASI_SD_DART_ERR_READBACK = -107,
    NTASI_SD_DART_ERR_TIMEOUT = -108,
    NTASI_SD_DART_ERR_ROLLBACK = -109,
    NTASI_SD_DART_ERR_LIVE = -110,
    NTASI_SD_DART_ERR_FAULT = -111,
};

struct ntasi_sd_dart_io {
    void *context;
    int (*read32)(void *context, uint32_t offset, uint32_t *value);
    int (*write32)(void *context, uint32_t offset, uint32_t value);
    int (*barrier)(void *context);
};

struct ntasi_sd_dart_adt_info {
    uint32_t            found;
    enum apple_dart_gen gen;
    uint32_t            iommu_phandle;
    uint32_t            sid;
    uint32_t            sid_source;
    uint64_t            dart_pa;
    uint64_t            dart_size;
};

struct ntasi_sd_dart_snapshot {
    uint32_t params0;
    uint32_t params4;
    uint32_t params8;
    uint32_t paramsc;
    uint32_t protect;
    uint32_t tcr;
    uint32_t ttbr;
    uint32_t tlb_command;
    uint32_t enabled_streams;
    uint32_t error;
    uint32_t error_streams;
    uint16_t sid_count;
    uint8_t  sid;
    uint8_t  page_shift;
    uint8_t  pa_width;
    uint8_t  valid;
    uint8_t  stream_enabled;
    uint8_t  preexisting_bypass;
    uint8_t  gen;
    uint8_t  reserved;
    uint16_t version;
};

struct ntasi_sd_dart_domain {
    struct ntasi_sd_dart_snapshot initial;
    uint32_t poll_reads;
    int failure_status;
    int rollback_status;
    int writes_started;
    int bypass_enabled;
};

/* Discover SDXC DART aperture, generation (T6000 / T8110 / Gen3 / T8020), and
 * real SID (from endpoint `iommus` or child `iommu-mapper` `reg`) across all
 * /arm-io* roots in live ADT. Returns 1 if an SDXC DART was found, else 0. */
int ntasi_sd_dart_discover_from_adt(const uint8_t *adt_buf, uint32_t adt_size,
                                    struct ntasi_sd_dart_adt_info *out);

/* Generation-aware read-only probe (supports T6000/T8020 and T8110 v1..v2.4;
 * fails closed with ERR_UNSUPPORTED on Gen3 without touching v2 registers). */
int ntasi_sd_dart_probe_gen(struct ntasi_sd_dart_snapshot *snapshot,
                            const struct ntasi_sd_dart_io *io,
                            enum apple_dart_gen gen,
                            uint32_t aperture_len,
                            uint32_t sid);

/* Legacy T8110-only wrapper preserved for compatibility. */
int ntasi_sd_dart_probe(struct ntasi_sd_dart_snapshot *snapshot,
                        const struct ntasi_sd_dart_io *io, uint32_t sid);

/* Generation-aware full-bypass transition with bus-master gate & rollback. */
int ntasi_sd_dart_enable_bypass_gen(struct ntasi_sd_dart_domain *domain,
                                    const struct ntasi_sd_dart_io *io,
                                    enum apple_dart_gen gen,
                                    uint32_t aperture_len,
                                    int bus_master_clear,
                                    uint32_t sid,
                                    uint32_t poll_attempts);

int ntasi_sd_dart_enable_bypass(struct ntasi_sd_dart_domain *domain,
                                const struct ntasi_sd_dart_io *io,
                                int bus_master_clear, uint32_t sid,
                                uint32_t poll_attempts);

/* Generation-aware stream teardown & readback verification. */
int ntasi_sd_dart_disable_gen(struct ntasi_sd_dart_domain *domain,
                              const struct ntasi_sd_dart_io *io,
                              enum apple_dart_gen gen,
                              uint32_t aperture_len,
                              int bus_master_clear,
                              uint32_t sid,
                              uint32_t poll_attempts);

int ntasi_sd_dart_disable(struct ntasi_sd_dart_domain *domain,
                          const struct ntasi_sd_dart_io *io,
                          int bus_master_clear, uint32_t sid,
                          uint32_t poll_attempts);

#endif
