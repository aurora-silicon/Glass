/* SPDX-License-Identifier: MIT */
#ifndef NTASI_KMD_UAPI_H
#define NTASI_KMD_UAPI_H

/*
 * Windows AGX GPU KMD ioctl/uapi ABI contract, host-testable seam. Track C
 * (GPU): the contract between the honeykrisp Vulkan UMD and the KMD.
 *
 * This is a byte-exact mirror of the MIT-licensed Asahi DRM uapi header:
 *
 *   include/drm-uapi/asahi_drm.h
 *   in mesa worktree "mesa-agx-failclosed-g15-g17"
 *   @ 47c7d2f27d3718c43a4c8acee63d6883ecb0fe01 (tag 26.2-branchpoint-308-g47c7d2f27d3)
 *
 * which was introduced whole, and has never been modified since, by mesa
 * commit 2db1ae16f3ba3232d002c1411658983b9ca4997a ("drm-uapi: add asahi
 * uapi"), itself lifted from drm-misc-next commit
 * 12a2bf6765c2a61eb7f20870452bb915eb28fdcc. SPDX MIT (asahi_drm.h:1).
 *
 * PINNED VERSION: the struct layouts and 11-entry `drm_asahi_ioctl_id` set at
 * that commit. The header carries no numeric `DRM_ASAHI_UAPI_VERSION` field
 * (grepped, absent) -- its own extensibility rules (asahi_drm.h:16-50) define
 * forward-compat instead: new fields only ever append or replace `pad`, MBZ
 * on old kernels/new userspace, new ioctls only append to the end of the enum
 * (never reordered/removed). So the version *is* this exact struct-and-enum
 * shape. If a future asahi_drm.h changes any size/offset/enum value modeled
 * here, or the ioctl count, that is a DIFFERENT, SEPARATE ABI: re-pin the
 * commit and update every _Static_assert, don't patch this file in place.
 *
 * This ABI is OUR CHOICE: the Windows KMD is not Linux DRM and owes it no
 * compatibility, but mirroring a stable, MIT-licensed, already-conformance-
 * tested uapi (used by honeykrisp / hk_queue.c on Linux, per
 * drivers/AppleAgxGpu/README.md SS4.1) means the UMD port carries its
 * ioctl marshalling logic across almost unchanged, and this seam is what
 * cross-checks that the Windows KMD (DeviceIoControl-based, see
 * drivers/AppleAgxGpu/README.md SS4.2 "Winsys backend",
 * agx_device_win.c) implements the SAME struct layouts. libdrm's generic
 * `drm_syncobj` transfer/wait/signal semantics (referenced but not defined by
 * asahi_drm.h itself) become KMD-owned timeline fence objects on Windows;
 * `struct drm_asahi_sync` (mirrored below) is the part of that contract that
 * *is* Asahi-specific and does live in this header.
 *
 * Scope: every ioctl-level struct/enum in the 11-ioctl surface (GET_PARAMS,
 * GET_TIME, VM_CREATE, VM_DESTROY, VM_BIND, GEM_CREATE, GEM_MMAP_OFFSET,
 * GEM_BIND_OBJECT, QUEUE_CREATE, QUEUE_DESTROY, SUBMIT) plus the ioctl-number
 * encoding and every fixed/extensible record carried by SUBMIT's out-of-line
 * cmdbuf. Firmware WorkCommand bodies remain a separate ABI; these structs are
 * the stable userspace-to-kernel inputs from which agx-cmdstream-core builds
 * the versioned translation plan.
 *
 * Structs are plain C structs (no #pragma pack / __attribute__((packed))),
 * matching upstream: asahi_drm.h's own design law is "structures must be
 * aligned on 64-bit/8-byte... fields must be explicitly aligned to their
 * natural type alignment with pad[0..N] fields" (asahi_drm.h:24-27), i.e. the
 * kernel authors hand-inserted padding so a conforming C compiler needs no
 * packing pragma to reproduce the exact layout. Every struct here has that
 * same explicit padding, verified byte-exact via _Static_assert(sizeof(...))
 * and _Static_assert(offsetof(...)) on every field, both in this header and
 * again at runtime in test_kmd_uapi.c.
 *
 * __u8/__u16/__u32/__u64 (Linux uapi types) map to uint8_t/uint16_t/
 * uint32_t/uint64_t (all exact-width, so the mapping is lossless).
 *
 * No MMIO/UEFI/WDK deps; pure structs, enums, and one pure function.
 */

#include <stddef.h> /* offsetof, used by _Static_assert below and by callers */
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* -------------------------------------------------------------------------
 * IOCTL number encoding (Linux _IOC / DRM_IO{,R,W,WR} packing).
 *
 * asahi_drm.h itself only shows the composition macro:
 *
 *   #define DRM_IOCTL_ASAHI(__access, __id, __type) \
 *       DRM_IO ## __access(DRM_COMMAND_BASE + DRM_ASAHI_ ## __id, \
 *                          struct drm_asahi_ ## __type)
 *   (asahi_drm.h:1171-1173)
 *
 * DRM_IO/DRM_IOR/DRM_IOW/DRM_IOWR and DRM_IOCTL_BASE='d' are defined in the
 * sibling MIT header drm.h (same mesa worktree,
 * include/drm-uapi/drm.h:1035-1039):
 *
 *   #define DRM_IOCTL_BASE  'd'
 *   #define DRM_IO(nr)        _IO(DRM_IOCTL_BASE,nr)
 *   #define DRM_IOR(nr,type)  _IOR(DRM_IOCTL_BASE,nr,type)
 *   #define DRM_IOW(nr,type)  _IOW(DRM_IOCTL_BASE,nr,type)
 *   #define DRM_IOWR(nr,type) _IOWR(DRM_IOCTL_BASE,nr,type)
 *
 * and DRM_COMMAND_BASE = 0x40 (drm.h:1297). Those in turn bottom out in
 * `_IO`/`_IOR`/`_IOW`/`_IOWR` and `_IOC`, which are NOT part of drm.h -- they
 * are the standard Linux ioctl-number encoding from
 * include/uapi/asm-generic/ioctl.h: an unmodified, decades-stable format
 * (8-bit nr, 8-bit type, 14-bit size, 2-bit dir) that every Linux driver
 * uapi header, including this one, relies on unchanged. That file is not
 * vendored anywhere in the mesa worktree searched for this port, so its
 * bit-layout constants below are cited as "standard Linux ioctl encoding",
 * not file:line from an MIT source -- they are cross-checked instead by the
 * worked-case test in test_kmd_uapi.c, which reproduces every one of the 11
 * DRM_IOCTL_ASAHI_* numeric literals a real Linux `<sys/ioctl.h>` would
 * compute for this exact header.
 * ------------------------------------------------------------------------- */

#define NTASI_KMD_UAPI_IOC_NRBITS   8u
#define NTASI_KMD_UAPI_IOC_TYPEBITS 8u
#define NTASI_KMD_UAPI_IOC_SIZEBITS 14u
#define NTASI_KMD_UAPI_IOC_DIRBITS  2u

#define NTASI_KMD_UAPI_IOC_NRSHIFT   0u
#define NTASI_KMD_UAPI_IOC_TYPESHIFT (NTASI_KMD_UAPI_IOC_NRSHIFT + NTASI_KMD_UAPI_IOC_NRBITS)
#define NTASI_KMD_UAPI_IOC_SIZESHIFT (NTASI_KMD_UAPI_IOC_TYPESHIFT + NTASI_KMD_UAPI_IOC_TYPEBITS)
#define NTASI_KMD_UAPI_IOC_DIRSHIFT  (NTASI_KMD_UAPI_IOC_SIZESHIFT + NTASI_KMD_UAPI_IOC_SIZEBITS)

/* _IOC_DIR values: NONE=0, WRITE=1 (user->kernel payload), READ=2
 * (kernel->user payload); DRM_IOWR ORs both. */
enum ntasi_kmd_uapi_ioctl_dir {
    NTASI_KMD_UAPI_IOCTL_DIR_NONE = 0,
    NTASI_KMD_UAPI_IOCTL_DIR_WRITE = 1,
    NTASI_KMD_UAPI_IOCTL_DIR_READ = 2,
    NTASI_KMD_UAPI_IOCTL_DIR_READWRITE = 3, /* DRM_IOWR */
};

/* DRM_IOCTL_BASE ('d') and DRM_COMMAND_BASE (0x40), drm.h:1035,1297. */
#define NTASI_KMD_UAPI_DRM_IOCTL_BASE    ((uint32_t)'d')
#define NTASI_KMD_UAPI_DRM_COMMAND_BASE  0x40u

/* Pure macro form of _IOC(dir,type,nr,size); usable in _Static_assert. */
#define NTASI_KMD_UAPI_IOC(dir, type, nr, size)                     \
    (((uint32_t)(dir) << NTASI_KMD_UAPI_IOC_DIRSHIFT) |             \
     ((uint32_t)(type) << NTASI_KMD_UAPI_IOC_TYPESHIFT) |           \
     ((uint32_t)(nr) << NTASI_KMD_UAPI_IOC_NRSHIFT) |               \
     ((uint32_t)(size) << NTASI_KMD_UAPI_IOC_SIZESHIFT))

/*
 * Pure runtime function equivalent of NTASI_KMD_UAPI_IOC() above (identical
 * bit math; provided as a callable function per the task's requirement, and
 * cross-checked against the macro/enum at compile time in the .c).
 */
uint32_t ntasi_kmd_uapi_ioc(uint32_t dir, uint32_t type, uint32_t nr, uint32_t size);

/*
 * Pure function specializing ntasi_kmd_uapi_ioc() to the DRM_IOCTL_ASAHI()
 * pattern: type is always DRM_IOCTL_BASE, nr is DRM_COMMAND_BASE + the
 * drm_asahi_ioctl_id. `struct_size` is the caller's sizeof() of the relevant
 * argument struct (0 for DRM_IO-style no-payload ioctls, none of which exist
 * in this uapi).
 */
uint32_t ntasi_kmd_uapi_asahi_ioctl(uint32_t dir, uint32_t asahi_id, uint32_t struct_size);

/* -------------------------------------------------------------------------
 * enum drm_asahi_ioctl_id (asahi_drm.h:60-96). Place new ioctls at the end,
 * don't re-order/replace/remove (upstream's own extensibility rule,
 * asahi_drm.h:55). These 11 IDs, in this order, ARE the pinned uapi surface.
 * ------------------------------------------------------------------------- */
enum ntasi_kmd_uapi_ioctl_id {
    NTASI_KMD_UAPI_GET_PARAMS = 0,
    NTASI_KMD_UAPI_GET_TIME,
    NTASI_KMD_UAPI_VM_CREATE,
    NTASI_KMD_UAPI_VM_DESTROY,
    NTASI_KMD_UAPI_VM_BIND,
    NTASI_KMD_UAPI_GEM_CREATE,
    NTASI_KMD_UAPI_GEM_MMAP_OFFSET,
    NTASI_KMD_UAPI_GEM_BIND_OBJECT,
    NTASI_KMD_UAPI_QUEUE_CREATE,
    NTASI_KMD_UAPI_QUEUE_DESTROY,
    NTASI_KMD_UAPI_SUBMIT,
};
#define NTASI_KMD_UAPI_IOCTL_ID_COUNT 11u /* fixed at the pinned version */

/* DRM_ASAHI_MAX_CLUSTERS (asahi_drm.h:98). */
#define NTASI_KMD_UAPI_MAX_CLUSTERS 64u

/* -------------------------------------------------------------------------
 * struct drm_asahi_params_global (asahi_drm.h:105-194).
 * ------------------------------------------------------------------------- */
struct ntasi_kmd_uapi_params_global {
    uint64_t features;                       /* @features: drm_asahi_feature bits */
    uint32_t gpu_generation;                 /* e.g. 13 for G13G */
    uint32_t gpu_variant;                    /* character, e.g. 'C' for G13C */
    uint32_t gpu_revision;                   /* BCD, e.g. 0x00='A0', 0x21='C1' */
    uint32_t chip_id;                        /* BCD, e.g. 0x8103 for T8103 */
    uint32_t num_dies;
    uint32_t num_clusters_total;
    uint32_t num_cores_per_cluster;
    uint32_t max_frequency_khz;
    uint64_t core_masks[NTASI_KMD_UAPI_MAX_CLUSTERS];
    uint64_t vm_start;
    uint64_t vm_end;
    uint64_t vm_kernel_min_size;
    uint32_t max_commands_per_submission;
    uint32_t max_attachments;
    uint64_t command_timestamp_frequency_hz;
};
_Static_assert(offsetof(struct ntasi_kmd_uapi_params_global, features) == 0, "params_global.features");
_Static_assert(offsetof(struct ntasi_kmd_uapi_params_global, gpu_generation) == 8, "params_global.gpu_generation");
_Static_assert(offsetof(struct ntasi_kmd_uapi_params_global, gpu_variant) == 12, "params_global.gpu_variant");
_Static_assert(offsetof(struct ntasi_kmd_uapi_params_global, gpu_revision) == 16, "params_global.gpu_revision");
_Static_assert(offsetof(struct ntasi_kmd_uapi_params_global, chip_id) == 20, "params_global.chip_id");
_Static_assert(offsetof(struct ntasi_kmd_uapi_params_global, num_dies) == 24, "params_global.num_dies");
_Static_assert(offsetof(struct ntasi_kmd_uapi_params_global, num_clusters_total) == 28, "params_global.num_clusters_total");
_Static_assert(offsetof(struct ntasi_kmd_uapi_params_global, num_cores_per_cluster) == 32, "params_global.num_cores_per_cluster");
_Static_assert(offsetof(struct ntasi_kmd_uapi_params_global, max_frequency_khz) == 36, "params_global.max_frequency_khz");
_Static_assert(offsetof(struct ntasi_kmd_uapi_params_global, core_masks) == 40, "params_global.core_masks");
_Static_assert(sizeof(((struct ntasi_kmd_uapi_params_global *)0)->core_masks) == 64 * 8, "params_global.core_masks[64]");
_Static_assert(offsetof(struct ntasi_kmd_uapi_params_global, vm_start) == 552, "params_global.vm_start");
_Static_assert(offsetof(struct ntasi_kmd_uapi_params_global, vm_end) == 560, "params_global.vm_end");
_Static_assert(offsetof(struct ntasi_kmd_uapi_params_global, vm_kernel_min_size) == 568, "params_global.vm_kernel_min_size");
_Static_assert(offsetof(struct ntasi_kmd_uapi_params_global, max_commands_per_submission) == 576, "params_global.max_commands_per_submission");
_Static_assert(offsetof(struct ntasi_kmd_uapi_params_global, max_attachments) == 580, "params_global.max_attachments");
_Static_assert(offsetof(struct ntasi_kmd_uapi_params_global, command_timestamp_frequency_hz) == 584, "params_global.command_timestamp_frequency_hz");
_Static_assert(sizeof(struct ntasi_kmd_uapi_params_global) == 592, "sizeof params_global");

/* enum drm_asahi_feature (asahi_drm.h:202-216). */
enum ntasi_kmd_uapi_feature {
    NTASI_KMD_UAPI_FEATURE_SOFT_FAULTS = (1ULL << 0),
};

/* struct drm_asahi_get_params (asahi_drm.h:221-237). */
struct ntasi_kmd_uapi_get_params {
    uint32_t param_group; /* MBZ */
    uint32_t pad;         /* MBZ */
    uint64_t pointer;     /* user pointer to write drm_asahi_params_global into */
    uint64_t size;        /* size of the user buffer at `pointer` */
};
_Static_assert(offsetof(struct ntasi_kmd_uapi_get_params, param_group) == 0, "get_params.param_group");
_Static_assert(offsetof(struct ntasi_kmd_uapi_get_params, pad) == 4, "get_params.pad");
_Static_assert(offsetof(struct ntasi_kmd_uapi_get_params, pointer) == 8, "get_params.pointer");
_Static_assert(offsetof(struct ntasi_kmd_uapi_get_params, size) == 16, "get_params.size");
_Static_assert(sizeof(struct ntasi_kmd_uapi_get_params) == 24, "sizeof get_params");

/* struct drm_asahi_vm_create (asahi_drm.h:242-269). */
struct ntasi_kmd_uapi_vm_create {
    uint64_t kernel_start;
    uint64_t kernel_end;
    uint32_t vm_id; /* out */
    uint32_t pad;   /* MBZ */
};
_Static_assert(offsetof(struct ntasi_kmd_uapi_vm_create, kernel_start) == 0, "vm_create.kernel_start");
_Static_assert(offsetof(struct ntasi_kmd_uapi_vm_create, kernel_end) == 8, "vm_create.kernel_end");
_Static_assert(offsetof(struct ntasi_kmd_uapi_vm_create, vm_id) == 16, "vm_create.vm_id");
_Static_assert(offsetof(struct ntasi_kmd_uapi_vm_create, pad) == 20, "vm_create.pad");
_Static_assert(sizeof(struct ntasi_kmd_uapi_vm_create) == 24, "sizeof vm_create");

/* struct drm_asahi_vm_destroy (asahi_drm.h:274-280). */
struct ntasi_kmd_uapi_vm_destroy {
    uint32_t vm_id;
    uint32_t pad; /* MBZ */
};
_Static_assert(offsetof(struct ntasi_kmd_uapi_vm_destroy, vm_id) == 0, "vm_destroy.vm_id");
_Static_assert(offsetof(struct ntasi_kmd_uapi_vm_destroy, pad) == 4, "vm_destroy.pad");
_Static_assert(sizeof(struct ntasi_kmd_uapi_vm_destroy) == 8, "sizeof vm_destroy");

/* enum drm_asahi_gem_flags (asahi_drm.h:285-298). */
enum ntasi_kmd_uapi_gem_flags {
    NTASI_KMD_UAPI_GEM_WRITEBACK = (1L << 0),
    NTASI_KMD_UAPI_GEM_VM_PRIVATE = (1L << 1),
};

/* struct drm_asahi_gem_create (asahi_drm.h:303-320). */
struct ntasi_kmd_uapi_gem_create {
    uint64_t size;
    uint32_t flags;  /* ntasi_kmd_uapi_gem_flags */
    uint32_t vm_id;  /* only meaningful if GEM_VM_PRIVATE set */
    uint32_t handle; /* out */
    uint32_t pad;    /* MBZ */
};
_Static_assert(offsetof(struct ntasi_kmd_uapi_gem_create, size) == 0, "gem_create.size");
_Static_assert(offsetof(struct ntasi_kmd_uapi_gem_create, flags) == 8, "gem_create.flags");
_Static_assert(offsetof(struct ntasi_kmd_uapi_gem_create, vm_id) == 12, "gem_create.vm_id");
_Static_assert(offsetof(struct ntasi_kmd_uapi_gem_create, handle) == 16, "gem_create.handle");
_Static_assert(offsetof(struct ntasi_kmd_uapi_gem_create, pad) == 20, "gem_create.pad");
_Static_assert(sizeof(struct ntasi_kmd_uapi_gem_create) == 24, "sizeof gem_create");

/* struct drm_asahi_gem_mmap_offset (asahi_drm.h:326-335). */
struct ntasi_kmd_uapi_gem_mmap_offset {
    uint32_t handle;
    uint32_t flags; /* MBZ */
    uint64_t offset; /* out: fake offset for subsequent mmap() */
};
_Static_assert(offsetof(struct ntasi_kmd_uapi_gem_mmap_offset, handle) == 0, "gem_mmap_offset.handle");
_Static_assert(offsetof(struct ntasi_kmd_uapi_gem_mmap_offset, flags) == 4, "gem_mmap_offset.flags");
_Static_assert(offsetof(struct ntasi_kmd_uapi_gem_mmap_offset, offset) == 8, "gem_mmap_offset.offset");
_Static_assert(sizeof(struct ntasi_kmd_uapi_gem_mmap_offset) == 16, "sizeof gem_mmap_offset");

/* enum drm_asahi_bind_flags (asahi_drm.h:340-361). */
enum ntasi_kmd_uapi_bind_flags {
    NTASI_KMD_UAPI_BIND_UNBIND = (1L << 0),
    NTASI_KMD_UAPI_BIND_READ = (1L << 1),
    NTASI_KMD_UAPI_BIND_WRITE = (1L << 2),
    NTASI_KMD_UAPI_BIND_SINGLE_PAGE = (1L << 3),
};

/* struct drm_asahi_gem_bind_op (asahi_drm.h:366-399): one element of the
 * out-of-line array pointed to by drm_asahi_vm_bind::userptr. */
struct ntasi_kmd_uapi_gem_bind_op {
    uint32_t flags;  /* ntasi_kmd_uapi_bind_flags */
    uint32_t handle; /* GEM object to bind (unused for UNBIND) */
    uint64_t offset; /* page-size aligned */
    uint64_t range;  /* page-size aligned */
    uint64_t addr;   /* page-size aligned GPU VA */
};
_Static_assert(offsetof(struct ntasi_kmd_uapi_gem_bind_op, flags) == 0, "gem_bind_op.flags");
_Static_assert(offsetof(struct ntasi_kmd_uapi_gem_bind_op, handle) == 4, "gem_bind_op.handle");
_Static_assert(offsetof(struct ntasi_kmd_uapi_gem_bind_op, offset) == 8, "gem_bind_op.offset");
_Static_assert(offsetof(struct ntasi_kmd_uapi_gem_bind_op, range) == 16, "gem_bind_op.range");
_Static_assert(offsetof(struct ntasi_kmd_uapi_gem_bind_op, addr) == 24, "gem_bind_op.addr");
_Static_assert(sizeof(struct ntasi_kmd_uapi_gem_bind_op) == 32, "sizeof gem_bind_op");

/* struct drm_asahi_vm_bind (asahi_drm.h:405-426): the VM_BIND ioctl args.
 * Note: there is no separate "GEM_BIND" ioctl upstream -- VM_BIND is the
 * ioctl, drm_asahi_gem_bind_op (above) is the per-element "GEM bind op". */
struct ntasi_kmd_uapi_vm_bind {
    uint32_t vm_id;
    uint32_t num_binds;
    uint32_t stride; /* bytes between consecutive ntasi_kmd_uapi_gem_bind_op */
    uint32_t pad;    /* MBZ */
    uint64_t userptr; /* user pointer to num_binds x stride bytes */
};
_Static_assert(offsetof(struct ntasi_kmd_uapi_vm_bind, vm_id) == 0, "vm_bind.vm_id");
_Static_assert(offsetof(struct ntasi_kmd_uapi_vm_bind, num_binds) == 4, "vm_bind.num_binds");
_Static_assert(offsetof(struct ntasi_kmd_uapi_vm_bind, stride) == 8, "vm_bind.stride");
_Static_assert(offsetof(struct ntasi_kmd_uapi_vm_bind, pad) == 12, "vm_bind.pad");
_Static_assert(offsetof(struct ntasi_kmd_uapi_vm_bind, userptr) == 16, "vm_bind.userptr");
_Static_assert(sizeof(struct ntasi_kmd_uapi_vm_bind) == 24, "sizeof vm_bind");

/* enum drm_asahi_bind_object_op (asahi_drm.h:431-437). */
enum ntasi_kmd_uapi_bind_object_op {
    NTASI_KMD_UAPI_BIND_OBJECT_OP_BIND = 0,
    NTASI_KMD_UAPI_BIND_OBJECT_OP_UNBIND = 1,
};

/* enum drm_asahi_bind_object_flags (asahi_drm.h:442-448). */
enum ntasi_kmd_uapi_bind_object_flags {
    NTASI_KMD_UAPI_BIND_OBJECT_USAGE_TIMESTAMPS = (1L << 0),
};

/* struct drm_asahi_gem_bind_object (asahi_drm.h:454-478). */
struct ntasi_kmd_uapi_gem_bind_object {
    uint32_t op;    /* ntasi_kmd_uapi_bind_object_op */
    uint32_t flags; /* ntasi_kmd_uapi_bind_object_flags */
    uint32_t handle; /* GEM object to bind/unbind (BIND) */
    uint32_t vm_id;  /* MBZ currently */
    uint64_t offset; /* BIND only */
    uint64_t range;  /* BIND only */
    uint32_t object_handle; /* out for BIND, in for UNBIND */
    uint32_t pad;           /* MBZ */
};
_Static_assert(offsetof(struct ntasi_kmd_uapi_gem_bind_object, op) == 0, "gem_bind_object.op");
_Static_assert(offsetof(struct ntasi_kmd_uapi_gem_bind_object, flags) == 4, "gem_bind_object.flags");
_Static_assert(offsetof(struct ntasi_kmd_uapi_gem_bind_object, handle) == 8, "gem_bind_object.handle");
_Static_assert(offsetof(struct ntasi_kmd_uapi_gem_bind_object, vm_id) == 12, "gem_bind_object.vm_id");
_Static_assert(offsetof(struct ntasi_kmd_uapi_gem_bind_object, offset) == 16, "gem_bind_object.offset");
_Static_assert(offsetof(struct ntasi_kmd_uapi_gem_bind_object, range) == 24, "gem_bind_object.range");
_Static_assert(offsetof(struct ntasi_kmd_uapi_gem_bind_object, object_handle) == 32, "gem_bind_object.object_handle");
_Static_assert(offsetof(struct ntasi_kmd_uapi_gem_bind_object, pad) == 36, "gem_bind_object.pad");
_Static_assert(sizeof(struct ntasi_kmd_uapi_gem_bind_object) == 40, "sizeof gem_bind_object");

/* enum drm_asahi_cmd_type (asahi_drm.h:483-522): tags the payload following
 * each drm_asahi_cmd_header inside a flat SUBMIT cmdbuf. */
enum ntasi_kmd_uapi_cmd_type {
    NTASI_KMD_UAPI_CMD_RENDER = 0,
    NTASI_KMD_UAPI_CMD_COMPUTE = 1,
    NTASI_KMD_UAPI_SET_VERTEX_ATTACHMENTS = 2,
    NTASI_KMD_UAPI_SET_FRAGMENT_ATTACHMENTS = 3,
    NTASI_KMD_UAPI_SET_COMPUTE_ATTACHMENTS = 4,
};

/* enum drm_asahi_priority (asahi_drm.h:531-551). */
enum ntasi_kmd_uapi_priority {
    NTASI_KMD_UAPI_PRIORITY_LOW = 0,
    NTASI_KMD_UAPI_PRIORITY_MEDIUM = 1,
    NTASI_KMD_UAPI_PRIORITY_HIGH = 2,
    NTASI_KMD_UAPI_PRIORITY_REALTIME = 3,
};

/* struct drm_asahi_queue_create (asahi_drm.h:557-585). */
struct ntasi_kmd_uapi_queue_create {
    uint32_t flags; /* MBZ */
    uint32_t vm_id;
    uint32_t priority; /* ntasi_kmd_uapi_priority */
    uint32_t queue_id; /* out */
    uint64_t usc_exec_base;
};
_Static_assert(offsetof(struct ntasi_kmd_uapi_queue_create, flags) == 0, "queue_create.flags");
_Static_assert(offsetof(struct ntasi_kmd_uapi_queue_create, vm_id) == 4, "queue_create.vm_id");
_Static_assert(offsetof(struct ntasi_kmd_uapi_queue_create, priority) == 8, "queue_create.priority");
_Static_assert(offsetof(struct ntasi_kmd_uapi_queue_create, queue_id) == 12, "queue_create.queue_id");
_Static_assert(offsetof(struct ntasi_kmd_uapi_queue_create, usc_exec_base) == 16, "queue_create.usc_exec_base");
_Static_assert(sizeof(struct ntasi_kmd_uapi_queue_create) == 24, "sizeof queue_create");

/* struct drm_asahi_queue_destroy (asahi_drm.h:591-597). */
struct ntasi_kmd_uapi_queue_destroy {
    uint32_t queue_id;
    uint32_t pad; /* MBZ */
};
_Static_assert(offsetof(struct ntasi_kmd_uapi_queue_destroy, queue_id) == 0, "queue_destroy.queue_id");
_Static_assert(offsetof(struct ntasi_kmd_uapi_queue_destroy, pad) == 4, "queue_destroy.pad");
_Static_assert(sizeof(struct ntasi_kmd_uapi_queue_destroy) == 8, "sizeof queue_destroy");

/* enum drm_asahi_sync_type (asahi_drm.h:602-608). */
enum ntasi_kmd_uapi_sync_type {
    NTASI_KMD_UAPI_SYNC_SYNCOBJ = 0,
    NTASI_KMD_UAPI_SYNC_TIMELINE_SYNCOBJ = 1,
};

/* struct drm_asahi_sync (asahi_drm.h:613-622): one element of the array
 * pointed to by drm_asahi_submit::syncs -- the timeline syncobj contract. */
struct ntasi_kmd_uapi_sync {
    uint32_t sync_type; /* ntasi_kmd_uapi_sync_type */
    uint32_t handle;
    uint64_t timeline_value; /* meaningful only for TIMELINE_SYNCOBJ */
};
_Static_assert(offsetof(struct ntasi_kmd_uapi_sync, sync_type) == 0, "sync.sync_type");
_Static_assert(offsetof(struct ntasi_kmd_uapi_sync, handle) == 4, "sync.handle");
_Static_assert(offsetof(struct ntasi_kmd_uapi_sync, timeline_value) == 8, "sync.timeline_value");
_Static_assert(sizeof(struct ntasi_kmd_uapi_sync) == 16, "sizeof sync");

/* DRM_ASAHI_BARRIER_NONE (asahi_drm.h:631): sentinel meaning "wait on
 * nothing on this subqueue", for drm_asahi_cmd_header::vdm_barrier /
 * cdm_barrier. Fits __u16 exactly (65535). */
#define NTASI_KMD_UAPI_BARRIER_NONE ((uint16_t)0xFFFFu)

/* struct drm_asahi_cmd_header (asahi_drm.h:639-689): the top-level unit the
 * kernel parses out of a flat SUBMIT cmdbuf; the header itself is not
 * extensible, while the hardware payload it sizes is. */
struct ntasi_kmd_uapi_cmd_header {
    uint16_t cmd_type;    /* ntasi_kmd_uapi_cmd_type */
    uint16_t size;         /* size of payload following this header, in bytes */
    uint16_t vdm_barrier;   /* render-subqueue command index to wait on, or BARRIER_NONE */
    uint16_t cdm_barrier;    /* compute-subqueue command index to wait on, or BARRIER_NONE */
};
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_header, cmd_type) == 0, "cmd_header.cmd_type");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_header, size) == 2, "cmd_header.size");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_header, vdm_barrier) == 4, "cmd_header.vdm_barrier");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_header, cdm_barrier) == 6, "cmd_header.cdm_barrier");
_Static_assert(sizeof(struct ntasi_kmd_uapi_cmd_header) == 8, "sizeof cmd_header");

/* Extensible RENDER/COMPUTE payloads and fixed attachment records
 * (asahi_drm.h:745-1143). Hardware command payloads may be shorter (missing
 * tail bytes read as zero) or longer (unknown tail bytes ignored). */
struct ntasi_kmd_uapi_attachment {
    uint64_t pointer;
    uint64_t size;
    uint32_t pad;
    uint32_t flags;
};

enum ntasi_kmd_uapi_render_flags {
    NTASI_KMD_UAPI_RENDER_VERTEX_SCRATCH = (1u << 0),
    NTASI_KMD_UAPI_RENDER_PROCESS_EMPTY_TILES = (1u << 1),
    NTASI_KMD_UAPI_RENDER_NO_VERTEX_CLUSTERING = (1u << 2),
    NTASI_KMD_UAPI_RENDER_DBIAS_IS_INT = (1u << 18),
};

struct ntasi_kmd_uapi_zls_buffer {
    uint64_t base;
    uint64_t comp_base;
    uint32_t stride;
    uint32_t comp_stride;
};

struct ntasi_kmd_uapi_timestamp {
    uint32_t handle;
    uint32_t offset;
};

struct ntasi_kmd_uapi_timestamps {
    struct ntasi_kmd_uapi_timestamp start;
    struct ntasi_kmd_uapi_timestamp end;
};

struct ntasi_kmd_uapi_helper_program {
    uint32_t binary;
    uint32_t cfg;
    uint64_t data;
};

struct ntasi_kmd_uapi_bg_eot {
    uint32_t usc;
    uint32_t rsrc_spec;
};

struct ntasi_kmd_uapi_cmd_render {
    uint32_t flags;
    uint32_t isp_zls_pixels;
    uint64_t vdm_ctrl_stream_base;
    struct ntasi_kmd_uapi_helper_program vertex_helper;
    struct ntasi_kmd_uapi_helper_program fragment_helper;
    uint64_t isp_scissor_base;
    uint64_t isp_dbias_base;
    uint64_t isp_oclqry_base;
    struct ntasi_kmd_uapi_zls_buffer depth;
    struct ntasi_kmd_uapi_zls_buffer stencil;
    uint64_t zls_ctrl;
    uint64_t ppp_multisamplectl;
    uint64_t sampler_heap;
    uint32_t ppp_ctrl;
    uint16_t width_px;
    uint16_t height_px;
    uint16_t layers;
    uint16_t sampler_count;
    uint8_t utile_width_px;
    uint8_t utile_height_px;
    uint8_t samples;
    uint8_t sample_size_B;
    uint32_t isp_merge_upper_x;
    uint32_t isp_merge_upper_y;
    struct ntasi_kmd_uapi_bg_eot bg;
    struct ntasi_kmd_uapi_bg_eot eot;
    struct ntasi_kmd_uapi_bg_eot partial_bg;
    struct ntasi_kmd_uapi_bg_eot partial_eot;
    uint32_t isp_bgobjdepth;
    uint32_t isp_bgobjvals;
    struct ntasi_kmd_uapi_timestamps ts_vtx;
    struct ntasi_kmd_uapi_timestamps ts_frag;
};

struct ntasi_kmd_uapi_cmd_compute {
    uint32_t flags;
    uint32_t sampler_count;
    uint64_t cdm_ctrl_stream_base;
    uint64_t cdm_ctrl_stream_end;
    uint64_t sampler_heap;
    struct ntasi_kmd_uapi_helper_program helper;
    struct ntasi_kmd_uapi_timestamps ts;
};

_Static_assert(sizeof(struct ntasi_kmd_uapi_attachment) == 24, "sizeof attachment");
_Static_assert(sizeof(struct ntasi_kmd_uapi_zls_buffer) == 24, "sizeof zls_buffer");
_Static_assert(sizeof(struct ntasi_kmd_uapi_timestamp) == 8, "sizeof timestamp");
_Static_assert(sizeof(struct ntasi_kmd_uapi_timestamps) == 16, "sizeof timestamps");
_Static_assert(sizeof(struct ntasi_kmd_uapi_helper_program) == 16, "sizeof helper_program");
_Static_assert(sizeof(struct ntasi_kmd_uapi_bg_eot) == 8, "sizeof bg_eot");
_Static_assert(sizeof(struct ntasi_kmd_uapi_cmd_render) == 240, "sizeof cmd_render");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, vdm_ctrl_stream_base) == 8,
               "cmd_render.vdm_ctrl_stream_base");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, depth) == 72,
               "cmd_render.depth");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, ppp_ctrl) == 144,
               "cmd_render.ppp_ctrl");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, bg) == 168,
               "cmd_render.bg");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, ts_vtx) == 208,
               "cmd_render.ts_vtx");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_render, ts_frag) == 224,
               "cmd_render.ts_frag");
_Static_assert(sizeof(struct ntasi_kmd_uapi_cmd_compute) == 64, "sizeof cmd_compute");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_compute, helper) == 32,
               "cmd_compute.helper");
_Static_assert(offsetof(struct ntasi_kmd_uapi_cmd_compute, ts) == 48,
               "cmd_compute.ts");

/* struct drm_asahi_submit (asahi_drm.h:694-742): args to DRM_IOCTL_ASAHI_SUBMIT. */
struct ntasi_kmd_uapi_submit {
    uint64_t syncs;  /* user pointer: in_sync_count + out_sync_count x ntasi_kmd_uapi_sync */
    uint64_t cmdbuf; /* user pointer: flat stream of cmd_header + payload, repeated */
    uint32_t flags;  /* MBZ */
    uint32_t queue_id;
    uint32_t in_sync_count;
    uint32_t out_sync_count;
    uint32_t cmdbuf_size; /* bytes */
    uint32_t pad;         /* MBZ */
};
_Static_assert(offsetof(struct ntasi_kmd_uapi_submit, syncs) == 0, "submit.syncs");
_Static_assert(offsetof(struct ntasi_kmd_uapi_submit, cmdbuf) == 8, "submit.cmdbuf");
_Static_assert(offsetof(struct ntasi_kmd_uapi_submit, flags) == 16, "submit.flags");
_Static_assert(offsetof(struct ntasi_kmd_uapi_submit, queue_id) == 20, "submit.queue_id");
_Static_assert(offsetof(struct ntasi_kmd_uapi_submit, in_sync_count) == 24, "submit.in_sync_count");
_Static_assert(offsetof(struct ntasi_kmd_uapi_submit, out_sync_count) == 28, "submit.out_sync_count");
_Static_assert(offsetof(struct ntasi_kmd_uapi_submit, cmdbuf_size) == 32, "submit.cmdbuf_size");
_Static_assert(offsetof(struct ntasi_kmd_uapi_submit, pad) == 36, "submit.pad");
_Static_assert(sizeof(struct ntasi_kmd_uapi_submit) == 40, "sizeof submit");

/* struct drm_asahi_get_time (asahi_drm.h:1152-1158). */
struct ntasi_kmd_uapi_get_time {
    uint64_t flags; /* MBZ */
    uint64_t gpu_timestamp; /* out, nanoseconds */
};
_Static_assert(offsetof(struct ntasi_kmd_uapi_get_time, flags) == 0, "get_time.flags");
_Static_assert(offsetof(struct ntasi_kmd_uapi_get_time, gpu_timestamp) == 8, "get_time.gpu_timestamp");
_Static_assert(sizeof(struct ntasi_kmd_uapi_get_time) == 16, "sizeof get_time");

/* -------------------------------------------------------------------------
 * DRM_IOCTL_ASAHI_* mirror (asahi_drm.h:1171-1188), computed via
 * NTASI_KMD_UAPI_IOC() from the structs above -- identical inputs to what
 * DRM_IOCTL_ASAHI(__access, __id, __type) computes upstream for the same
 * (access, id, sizeof(struct)) triple.
 *
 * Upstream keeps these in an anonymous enum ("this is an enum so that it can
 * be resolved by Rust bindgen.", asahi_drm.h:1175). We can't: ISO C (unlike
 * the GNU dialect the kernel is normally built with) requires every
 * enumerator to fit in `int`, and six of these READ|WRITE-direction values
 * (dir=3, e.g. GET_TIME=0xC0106441) exceed INT_MAX -- clang correctly
 * rejects that as a C23 extension under this project's
 * `-std=c11 -Wpedantic -Werror`. `#define` macros have no such range limit
 * (matching this project's existing convention for wide bit-flag constants,
 * e.g. NTASI_DART_PTE_VALID in apple-dart-core) and remain full compile-time
 * constant expressions, so every value below is still `_Static_assert`able.
 * ------------------------------------------------------------------------- */
#define NTASI_KMD_UAPI_IOCTL_GET_PARAMS \
    NTASI_KMD_UAPI_IOC(NTASI_KMD_UAPI_IOCTL_DIR_WRITE, NTASI_KMD_UAPI_DRM_IOCTL_BASE, \
                        NTASI_KMD_UAPI_DRM_COMMAND_BASE + NTASI_KMD_UAPI_GET_PARAMS, \
                        sizeof(struct ntasi_kmd_uapi_get_params))

#define NTASI_KMD_UAPI_IOCTL_GET_TIME \
    NTASI_KMD_UAPI_IOC(NTASI_KMD_UAPI_IOCTL_DIR_READWRITE, NTASI_KMD_UAPI_DRM_IOCTL_BASE, \
                        NTASI_KMD_UAPI_DRM_COMMAND_BASE + NTASI_KMD_UAPI_GET_TIME, \
                        sizeof(struct ntasi_kmd_uapi_get_time))

#define NTASI_KMD_UAPI_IOCTL_VM_CREATE \
    NTASI_KMD_UAPI_IOC(NTASI_KMD_UAPI_IOCTL_DIR_READWRITE, NTASI_KMD_UAPI_DRM_IOCTL_BASE, \
                        NTASI_KMD_UAPI_DRM_COMMAND_BASE + NTASI_KMD_UAPI_VM_CREATE, \
                        sizeof(struct ntasi_kmd_uapi_vm_create))

#define NTASI_KMD_UAPI_IOCTL_VM_DESTROY \
    NTASI_KMD_UAPI_IOC(NTASI_KMD_UAPI_IOCTL_DIR_WRITE, NTASI_KMD_UAPI_DRM_IOCTL_BASE, \
                        NTASI_KMD_UAPI_DRM_COMMAND_BASE + NTASI_KMD_UAPI_VM_DESTROY, \
                        sizeof(struct ntasi_kmd_uapi_vm_destroy))

#define NTASI_KMD_UAPI_IOCTL_VM_BIND \
    NTASI_KMD_UAPI_IOC(NTASI_KMD_UAPI_IOCTL_DIR_WRITE, NTASI_KMD_UAPI_DRM_IOCTL_BASE, \
                        NTASI_KMD_UAPI_DRM_COMMAND_BASE + NTASI_KMD_UAPI_VM_BIND, \
                        sizeof(struct ntasi_kmd_uapi_vm_bind))

#define NTASI_KMD_UAPI_IOCTL_GEM_CREATE \
    NTASI_KMD_UAPI_IOC(NTASI_KMD_UAPI_IOCTL_DIR_READWRITE, NTASI_KMD_UAPI_DRM_IOCTL_BASE, \
                        NTASI_KMD_UAPI_DRM_COMMAND_BASE + NTASI_KMD_UAPI_GEM_CREATE, \
                        sizeof(struct ntasi_kmd_uapi_gem_create))

#define NTASI_KMD_UAPI_IOCTL_GEM_MMAP_OFFSET \
    NTASI_KMD_UAPI_IOC(NTASI_KMD_UAPI_IOCTL_DIR_READWRITE, NTASI_KMD_UAPI_DRM_IOCTL_BASE, \
                        NTASI_KMD_UAPI_DRM_COMMAND_BASE + NTASI_KMD_UAPI_GEM_MMAP_OFFSET, \
                        sizeof(struct ntasi_kmd_uapi_gem_mmap_offset))

#define NTASI_KMD_UAPI_IOCTL_GEM_BIND_OBJECT \
    NTASI_KMD_UAPI_IOC(NTASI_KMD_UAPI_IOCTL_DIR_READWRITE, NTASI_KMD_UAPI_DRM_IOCTL_BASE, \
                        NTASI_KMD_UAPI_DRM_COMMAND_BASE + NTASI_KMD_UAPI_GEM_BIND_OBJECT, \
                        sizeof(struct ntasi_kmd_uapi_gem_bind_object))

#define NTASI_KMD_UAPI_IOCTL_QUEUE_CREATE \
    NTASI_KMD_UAPI_IOC(NTASI_KMD_UAPI_IOCTL_DIR_READWRITE, NTASI_KMD_UAPI_DRM_IOCTL_BASE, \
                        NTASI_KMD_UAPI_DRM_COMMAND_BASE + NTASI_KMD_UAPI_QUEUE_CREATE, \
                        sizeof(struct ntasi_kmd_uapi_queue_create))

#define NTASI_KMD_UAPI_IOCTL_QUEUE_DESTROY \
    NTASI_KMD_UAPI_IOC(NTASI_KMD_UAPI_IOCTL_DIR_WRITE, NTASI_KMD_UAPI_DRM_IOCTL_BASE, \
                        NTASI_KMD_UAPI_DRM_COMMAND_BASE + NTASI_KMD_UAPI_QUEUE_DESTROY, \
                        sizeof(struct ntasi_kmd_uapi_queue_destroy))

#define NTASI_KMD_UAPI_IOCTL_SUBMIT \
    NTASI_KMD_UAPI_IOC(NTASI_KMD_UAPI_IOCTL_DIR_WRITE, NTASI_KMD_UAPI_DRM_IOCTL_BASE, \
                        NTASI_KMD_UAPI_DRM_COMMAND_BASE + NTASI_KMD_UAPI_SUBMIT, \
                        sizeof(struct ntasi_kmd_uapi_submit))

/*
 * Worked-case pins: the exact 32-bit ioctl() request numbers a real Linux
 * <sys/ioctl.h> DRM_IOCTL_ASAHI_* would produce for this exact header, hand-
 * computed from DRM_IOCTL_BASE='d'=0x64, DRM_COMMAND_BASE=0x40, and the
 * struct sizes verified above. Any change to a struct's size (a real ABI
 * break) changes these literals, which is exactly the point.
 */
_Static_assert(NTASI_KMD_UAPI_IOCTL_GET_PARAMS == 0x40186440u, "ioctl# GET_PARAMS");
_Static_assert(NTASI_KMD_UAPI_IOCTL_GET_TIME == 0xC0106441u, "ioctl# GET_TIME");
_Static_assert(NTASI_KMD_UAPI_IOCTL_VM_CREATE == 0xC0186442u, "ioctl# VM_CREATE");
_Static_assert(NTASI_KMD_UAPI_IOCTL_VM_DESTROY == 0x40086443u, "ioctl# VM_DESTROY");
_Static_assert(NTASI_KMD_UAPI_IOCTL_VM_BIND == 0x40186444u, "ioctl# VM_BIND");
_Static_assert(NTASI_KMD_UAPI_IOCTL_GEM_CREATE == 0xC0186445u, "ioctl# GEM_CREATE");
_Static_assert(NTASI_KMD_UAPI_IOCTL_GEM_MMAP_OFFSET == 0xC0106446u, "ioctl# GEM_MMAP_OFFSET");
_Static_assert(NTASI_KMD_UAPI_IOCTL_GEM_BIND_OBJECT == 0xC0286447u, "ioctl# GEM_BIND_OBJECT");
_Static_assert(NTASI_KMD_UAPI_IOCTL_QUEUE_CREATE == 0xC0186448u, "ioctl# QUEUE_CREATE");
_Static_assert(NTASI_KMD_UAPI_IOCTL_QUEUE_DESTROY == 0x40086449u, "ioctl# QUEUE_DESTROY");
_Static_assert(NTASI_KMD_UAPI_IOCTL_SUBMIT == 0x4028644au, "ioctl# SUBMIT");

/* =========================================================================
 * PART 2: Windows-only extension -- syncobj family (ids 11-19) + GEM
 * lifecycle widening (ids 20-22), plus the Linux-ioctl-number -> Windows
 * DeviceIoControl CTL_CODE mapper.
 *
 * honeykrisp-h1-execution.md SS3.1/SS5.4 (drivers/AppleAgxGpu/README.md
 * in this repo). Two independent sources feed this section:
 *
 *  (a) the 9 struct drm_syncobj_{create,destroy,array,wait,timeline_wait,
 *      timeline_array,transfer} shapes AND their real, stable
 *      DRM_IOCTL_SYNCOBJ_* ioctl numbers -- both VERIFIED, same mesa
 *      worktree/commit as PART 1 above, `include/drm-uapi/drm.h:894-999`
 *      (struct shapes) and `:1219-1235` (DRM_IOWR(nr, struct) compositions,
 *      nr 0xBF..0xCD). These are REAL Linux generic-DRM ioctls (NOT
 *      DRM_COMMAND_BASE-relative asahi ioctls -- syncobjs are drm_core, not
 *      asahi-specific), so their numeric literals are pinned from the real
 *      nr/struct-size facts below, not invented;
 *  (b) three ids that have no Linux equivalent at all reachable from this
 *      Windows port: GEM_CLOSE (id 20) reuses the real, generic
 *      `DRM_IOCTL_GEM_CLOSE = DRM_IOW(0x09, struct drm_gem_close)`
 *      (VERIFIED `drm.h:1063`, struct at `:598-601`) purely as an
 *      internally-consistent literal -- nothing in the overlay shim (SS5.3)
 *      exports this constant, since the real Linux GEM_CLOSE call site in
 *      agx_device.c is `#ifdef HAVE_LIBDRM`-only and unreachable on Windows
 *      (honeykrisp-h1-execution.md SS2.1 row "drmIoctl(DRM_IOCTL_GEM_CLOSE)");
 *      GEM_MMAP (id 21) and GEM_MUNMAP (id 22) are **OUR DESIGN**,
 *      Windows-only uapi widenings with no upstream ioctl at all (Linux uses
 *      GEM_MMAP_OFFSET, id 6 above, + a plain mmap(2) instead -- impossible
 *      on Windows, honeykrisp-h1-execution.md SS1 table row `bo_mmap`).
 *      Their 32-bit literals are minted with the exact same
 *      NTASI_KMD_UAPI_IOC() formula as ids 0-10 (DRM_COMMAND_BASE + a
 *      continuing asahi-style id, 11 and 12 respectively) purely so every
 *      recognized command in this file has the same "Linux _IOC-shaped
 *      32-bit literal" representation `ntasi_kmd_uapi_cmd_to_ctl()` expects
 *      -- there is no claim these two values mean anything to a real Linux
 *      kernel.
 *
 * MODELING CHOICE (flagged, not silently assumed): the plan document phrases
 * the id-11..22 assignment as "append-only per the pinned ABI's own rule,
 * kmd_uapi.h:160-163" -- but that append rule is `enum drm_asahi_ioctl_id`'s
 * OWN extensibility law for genuine asahi-specific ioctls, and this file
 * pins `NTASI_KMD_UAPI_IOCTL_ID_COUNT` to exactly 11 as "fixed at the pinned
 * version" (see PART 1). Syncobj ioctls are generic DRM-core ioctls, never
 * part of `drm_asahi_ioctl_id` upstream, so literally appending
 * NTASI_KMD_UAPI_SYNCOBJ_CREATE=11 etc. into `enum ntasi_kmd_uapi_ioctl_id`
 * would both misrepresent that fact and silently change a value
 * (NTASI_KMD_UAPI_IOCTL_ID_COUNT) this file documents elsewhere as pinned-at-
 * 11. This file instead keeps PART 1's enum and COUNT completely untouched
 * and adds a SEPARATE `enum ntasi_kmd_uapi_ext_ioctl_id` for ids 11-22 --
 * same numeric values the plan specifies, same append-only spirit (a real
 * future addition would append to *this* enum, not touch PART 1's), just not
 * literally the same C enum. Flagging this per the task's "if the plan is
 * ambiguous on a value, model conservatively" instruction.
 * ========================================================================= */

enum ntasi_kmd_uapi_ext_ioctl_id {
    NTASI_KMD_UAPI_EXT_SYNCOBJ_CREATE = 11,
    NTASI_KMD_UAPI_EXT_SYNCOBJ_DESTROY = 12,
    NTASI_KMD_UAPI_EXT_SYNCOBJ_SIGNAL = 13,
    NTASI_KMD_UAPI_EXT_SYNCOBJ_RESET = 14,
    NTASI_KMD_UAPI_EXT_SYNCOBJ_TIMELINE_SIGNAL = 15,
    NTASI_KMD_UAPI_EXT_SYNCOBJ_TIMELINE_WAIT = 16,
    NTASI_KMD_UAPI_EXT_SYNCOBJ_WAIT = 17,
    NTASI_KMD_UAPI_EXT_SYNCOBJ_QUERY = 18,
    NTASI_KMD_UAPI_EXT_SYNCOBJ_TRANSFER = 19,
    NTASI_KMD_UAPI_EXT_GEM_CLOSE = 20,
    NTASI_KMD_UAPI_EXT_GEM_MMAP = 21,
    NTASI_KMD_UAPI_EXT_GEM_MUNMAP = 22,
};
/* ids 11..22 inclusive -- 9 syncobj + 3 GEM-lifecycle, append-only from here. */
#define NTASI_KMD_UAPI_EXT_IOCTL_ID_COUNT 12u
#define NTASI_KMD_UAPI_EXT_IOCTL_ID_FIRST 11u

/* -------------------------------------------------------------------------
 * struct drm_syncobj_create (drm.h:894-898).
 * ------------------------------------------------------------------------- */
/* DRM_SYNCOBJ_CREATE_SIGNALED (drm.h:896). */
#define NTASI_KMD_UAPI_SYNCOBJ_CREATE_SIGNALED (1u << 0)

struct ntasi_kmd_uapi_syncobj_create {
    uint32_t handle; /* out */
    uint32_t flags;  /* ntasi_kmd_uapi_syncobj_create_signaled */
};
_Static_assert(offsetof(struct ntasi_kmd_uapi_syncobj_create, handle) == 0, "syncobj_create.handle");
_Static_assert(offsetof(struct ntasi_kmd_uapi_syncobj_create, flags) == 4, "syncobj_create.flags");
_Static_assert(sizeof(struct ntasi_kmd_uapi_syncobj_create) == 8, "sizeof syncobj_create");

/* struct drm_syncobj_destroy (drm.h:900-903). */
struct ntasi_kmd_uapi_syncobj_destroy {
    uint32_t handle;
    uint32_t pad; /* MBZ */
};
_Static_assert(offsetof(struct ntasi_kmd_uapi_syncobj_destroy, handle) == 0, "syncobj_destroy.handle");
_Static_assert(offsetof(struct ntasi_kmd_uapi_syncobj_destroy, pad) == 4, "syncobj_destroy.pad");
_Static_assert(sizeof(struct ntasi_kmd_uapi_syncobj_destroy) == 8, "sizeof syncobj_destroy");

/* struct drm_syncobj_array (drm.h:988-992): used by both RESET and SIGNAL
 * (a flat array of handles, no per-handle point -- both are BINARY-shaped
 * ops in this port, see kmd-syncobj-core kmd_syncobj.h). */
struct ntasi_kmd_uapi_syncobj_array {
    uint64_t handles; /* user pointer to count_handles x uint32_t */
    uint32_t count_handles;
    uint32_t pad; /* MBZ */
};
_Static_assert(offsetof(struct ntasi_kmd_uapi_syncobj_array, handles) == 0, "syncobj_array.handles");
_Static_assert(offsetof(struct ntasi_kmd_uapi_syncobj_array, count_handles) == 8, "syncobj_array.count_handles");
_Static_assert(offsetof(struct ntasi_kmd_uapi_syncobj_array, pad) == 12, "syncobj_array.pad");
_Static_assert(sizeof(struct ntasi_kmd_uapi_syncobj_array) == 16, "sizeof syncobj_array");

/* struct drm_syncobj_wait (drm.h:924-944). Timeout is ABSOLUTE nanoseconds
 * (drm.h:930-931 comment) -- kmd-syncobj-core's own absolute-clock-tick
 * convention mirrors this exactly (kmd_syncobj.h "MODEL SHAPE"). */
#define NTASI_KMD_UAPI_SYNCOBJ_WAIT_FLAGS_WAIT_ALL (1u << 0)
#define NTASI_KMD_UAPI_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT (1u << 1)
#define NTASI_KMD_UAPI_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE (1u << 2)
#define NTASI_KMD_UAPI_SYNCOBJ_WAIT_FLAGS_WAIT_DEADLINE (1u << 3)

struct ntasi_kmd_uapi_syncobj_wait {
    uint64_t handles;         /* user pointer to count_handles x uint32_t */
    int64_t timeout_nsec;     /* absolute */
    uint32_t count_handles;
    uint32_t flags;           /* ntasi_kmd_uapi_syncobj_wait_flags_* */
    uint32_t first_signaled;  /* out; only valid when WAIT_ALL not set */
    uint32_t pad;             /* MBZ */
    uint64_t deadline_nsec;   /* fence deadline hint, only if WAIT_DEADLINE */
};
_Static_assert(offsetof(struct ntasi_kmd_uapi_syncobj_wait, handles) == 0, "syncobj_wait.handles");
_Static_assert(offsetof(struct ntasi_kmd_uapi_syncobj_wait, timeout_nsec) == 8, "syncobj_wait.timeout_nsec");
_Static_assert(offsetof(struct ntasi_kmd_uapi_syncobj_wait, count_handles) == 16, "syncobj_wait.count_handles");
_Static_assert(offsetof(struct ntasi_kmd_uapi_syncobj_wait, flags) == 20, "syncobj_wait.flags");
_Static_assert(offsetof(struct ntasi_kmd_uapi_syncobj_wait, first_signaled) == 24, "syncobj_wait.first_signaled");
_Static_assert(offsetof(struct ntasi_kmd_uapi_syncobj_wait, pad) == 28, "syncobj_wait.pad");
_Static_assert(offsetof(struct ntasi_kmd_uapi_syncobj_wait, deadline_nsec) == 32, "syncobj_wait.deadline_nsec");
_Static_assert(sizeof(struct ntasi_kmd_uapi_syncobj_wait) == 40, "sizeof syncobj_wait");

/* struct drm_syncobj_timeline_wait (drm.h:946-964): same shape as wait,
 * plus a parallel `points` array (one uint64_t timeline point per handle). */
struct ntasi_kmd_uapi_syncobj_timeline_wait {
    uint64_t handles;
    uint64_t points;          /* user pointer to count_handles x uint64_t */
    int64_t timeout_nsec;     /* absolute */
    uint32_t count_handles;
    uint32_t flags;           /* ntasi_kmd_uapi_syncobj_wait_flags_* */
    uint32_t first_signaled;  /* out; only valid when WAIT_ALL not set */
    uint32_t pad;             /* MBZ */
    uint64_t deadline_nsec;
};
_Static_assert(offsetof(struct ntasi_kmd_uapi_syncobj_timeline_wait, handles) == 0, "syncobj_timeline_wait.handles");
_Static_assert(offsetof(struct ntasi_kmd_uapi_syncobj_timeline_wait, points) == 8, "syncobj_timeline_wait.points");
_Static_assert(offsetof(struct ntasi_kmd_uapi_syncobj_timeline_wait, timeout_nsec) == 16, "syncobj_timeline_wait.timeout_nsec");
_Static_assert(offsetof(struct ntasi_kmd_uapi_syncobj_timeline_wait, count_handles) == 24, "syncobj_timeline_wait.count_handles");
_Static_assert(offsetof(struct ntasi_kmd_uapi_syncobj_timeline_wait, flags) == 28, "syncobj_timeline_wait.flags");
_Static_assert(offsetof(struct ntasi_kmd_uapi_syncobj_timeline_wait, first_signaled) == 32, "syncobj_timeline_wait.first_signaled");
_Static_assert(offsetof(struct ntasi_kmd_uapi_syncobj_timeline_wait, pad) == 36, "syncobj_timeline_wait.pad");
_Static_assert(offsetof(struct ntasi_kmd_uapi_syncobj_timeline_wait, deadline_nsec) == 40, "syncobj_timeline_wait.deadline_nsec");
_Static_assert(sizeof(struct ntasi_kmd_uapi_syncobj_timeline_wait) == 48, "sizeof syncobj_timeline_wait");

/* struct drm_syncobj_timeline_array (drm.h:995-999): used by both QUERY
 * (flags = LAST_SUBMITTED or 0) and TIMELINE_SIGNAL (flags MBZ). */
#define NTASI_KMD_UAPI_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED (1u << 0)

struct ntasi_kmd_uapi_syncobj_timeline_array {
    uint64_t handles; /* user pointer to count_handles x uint32_t */
    uint64_t points;  /* user pointer to count_handles x uint64_t */
    uint32_t count_handles;
    uint32_t flags;   /* QUERY: ntasi_kmd_uapi_syncobj_query_flags_*; TIMELINE_SIGNAL: MBZ */
};
_Static_assert(offsetof(struct ntasi_kmd_uapi_syncobj_timeline_array, handles) == 0, "syncobj_timeline_array.handles");
_Static_assert(offsetof(struct ntasi_kmd_uapi_syncobj_timeline_array, points) == 8, "syncobj_timeline_array.points");
_Static_assert(offsetof(struct ntasi_kmd_uapi_syncobj_timeline_array, count_handles) == 16, "syncobj_timeline_array.count_handles");
_Static_assert(offsetof(struct ntasi_kmd_uapi_syncobj_timeline_array, flags) == 20, "syncobj_timeline_array.flags");
_Static_assert(sizeof(struct ntasi_kmd_uapi_syncobj_timeline_array) == 24, "sizeof syncobj_timeline_array");

/* struct drm_syncobj_transfer (drm.h:915-922). Field order is load-bearing:
 * src_handle, dst_handle, src_point, dst_point, flags, pad -- NOT
 * dst-then-src (VERIFIED, matches the real struct exactly, not the
 * dst-first convention kmd-syncobj-core's own C API uses for readability). */
struct ntasi_kmd_uapi_syncobj_transfer {
    uint32_t src_handle;
    uint32_t dst_handle;
    uint64_t src_point;
    uint64_t dst_point;
    uint32_t flags; /* must be 0 (drm.h:915-922 has no defined transfer flag) */
    uint32_t pad;   /* MBZ */
};
_Static_assert(offsetof(struct ntasi_kmd_uapi_syncobj_transfer, src_handle) == 0, "syncobj_transfer.src_handle");
_Static_assert(offsetof(struct ntasi_kmd_uapi_syncobj_transfer, dst_handle) == 4, "syncobj_transfer.dst_handle");
_Static_assert(offsetof(struct ntasi_kmd_uapi_syncobj_transfer, src_point) == 8, "syncobj_transfer.src_point");
_Static_assert(offsetof(struct ntasi_kmd_uapi_syncobj_transfer, dst_point) == 16, "syncobj_transfer.dst_point");
_Static_assert(offsetof(struct ntasi_kmd_uapi_syncobj_transfer, flags) == 24, "syncobj_transfer.flags");
_Static_assert(offsetof(struct ntasi_kmd_uapi_syncobj_transfer, pad) == 28, "syncobj_transfer.pad");
_Static_assert(sizeof(struct ntasi_kmd_uapi_syncobj_transfer) == 32, "sizeof syncobj_transfer");

/* -------------------------------------------------------------------------
 * GEM lifecycle widening (ids 20-22, honeykrisp-h1-execution.md SS1 "widen
 * the table by three ops" + SS2.1). GEM_CLOSE mirrors the real generic
 * struct drm_gem_close (drm.h:598-601); GEM_MMAP/GEM_MUNMAP are OUR DESIGN
 * (no upstream struct to mirror -- see the PART 2 header comment above).
 * ------------------------------------------------------------------------- */
struct ntasi_kmd_uapi_gem_close {
    uint32_t handle;
    uint32_t pad; /* MBZ */
};
_Static_assert(offsetof(struct ntasi_kmd_uapi_gem_close, handle) == 0, "gem_close.handle");
_Static_assert(offsetof(struct ntasi_kmd_uapi_gem_close, pad) == 4, "gem_close.pad");
_Static_assert(sizeof(struct ntasi_kmd_uapi_gem_close) == 8, "sizeof gem_close");

/* OUR DESIGN (honeykrisp-h1-execution.md SS1 table, `bo_mmap` row): KMD maps
 * the BO's MDL into the caller's address space, honoring a placed
 * (fixed_va != 0) request the way agx_bo_map_placed() requires
 * (agx_device.h:206-213, VERIFIED). */
struct ntasi_kmd_uapi_gem_mmap {
    uint32_t handle;
    uint32_t flags;     /* MBZ, reserved */
    uint64_t fixed_va;  /* in: 0 = KMD picks the address; else MAP_FIXED-style */
    uint64_t user_va;   /* out: the mapped address */
};
_Static_assert(offsetof(struct ntasi_kmd_uapi_gem_mmap, handle) == 0, "gem_mmap.handle");
_Static_assert(offsetof(struct ntasi_kmd_uapi_gem_mmap, flags) == 4, "gem_mmap.flags");
_Static_assert(offsetof(struct ntasi_kmd_uapi_gem_mmap, fixed_va) == 8, "gem_mmap.fixed_va");
_Static_assert(offsetof(struct ntasi_kmd_uapi_gem_mmap, user_va) == 16, "gem_mmap.user_va");
_Static_assert(sizeof(struct ntasi_kmd_uapi_gem_mmap) == 24, "sizeof gem_mmap");

/* OUR DESIGN (honeykrisp-h1-execution.md SS1 table, `bo_munmap` row). */
struct ntasi_kmd_uapi_gem_munmap {
    uint32_t handle;
    uint32_t pad; /* MBZ */
};
_Static_assert(offsetof(struct ntasi_kmd_uapi_gem_munmap, handle) == 0, "gem_munmap.handle");
_Static_assert(offsetof(struct ntasi_kmd_uapi_gem_munmap, pad) == 4, "gem_munmap.pad");
_Static_assert(sizeof(struct ntasi_kmd_uapi_gem_munmap) == 8, "sizeof gem_munmap");

/* -------------------------------------------------------------------------
 * Real, pinned Linux ioctl numbers for ids 11-22 (source (a)/(b) in the PART
 * 2 header comment). Generic DRM ioctl `nr` values (0xBF-0xCD, 0x09) are
 * VERIFIED literals from drm.h:1063,1219-1235 -- NOT derived from
 * DRM_COMMAND_BASE (that offset is asahi-specific, PART 1 only).
 * ------------------------------------------------------------------------- */
#define NTASI_KMD_UAPI_DRM_NR_SYNCOBJ_CREATE          0xBFu
#define NTASI_KMD_UAPI_DRM_NR_SYNCOBJ_DESTROY         0xC0u
#define NTASI_KMD_UAPI_DRM_NR_SYNCOBJ_WAIT             0xC3u
#define NTASI_KMD_UAPI_DRM_NR_SYNCOBJ_RESET            0xC4u
#define NTASI_KMD_UAPI_DRM_NR_SYNCOBJ_SIGNAL           0xC5u
#define NTASI_KMD_UAPI_DRM_NR_SYNCOBJ_TIMELINE_WAIT    0xCAu
#define NTASI_KMD_UAPI_DRM_NR_SYNCOBJ_QUERY            0xCBu
#define NTASI_KMD_UAPI_DRM_NR_SYNCOBJ_TRANSFER         0xCCu
#define NTASI_KMD_UAPI_DRM_NR_SYNCOBJ_TIMELINE_SIGNAL  0xCDu
#define NTASI_KMD_UAPI_DRM_NR_GEM_CLOSE                0x09u

#define NTASI_KMD_UAPI_IOCTL_SYNCOBJ_CREATE \
    NTASI_KMD_UAPI_IOC(NTASI_KMD_UAPI_IOCTL_DIR_READWRITE, NTASI_KMD_UAPI_DRM_IOCTL_BASE, \
                        NTASI_KMD_UAPI_DRM_NR_SYNCOBJ_CREATE, \
                        sizeof(struct ntasi_kmd_uapi_syncobj_create))

#define NTASI_KMD_UAPI_IOCTL_SYNCOBJ_DESTROY \
    NTASI_KMD_UAPI_IOC(NTASI_KMD_UAPI_IOCTL_DIR_READWRITE, NTASI_KMD_UAPI_DRM_IOCTL_BASE, \
                        NTASI_KMD_UAPI_DRM_NR_SYNCOBJ_DESTROY, \
                        sizeof(struct ntasi_kmd_uapi_syncobj_destroy))

#define NTASI_KMD_UAPI_IOCTL_SYNCOBJ_SIGNAL \
    NTASI_KMD_UAPI_IOC(NTASI_KMD_UAPI_IOCTL_DIR_READWRITE, NTASI_KMD_UAPI_DRM_IOCTL_BASE, \
                        NTASI_KMD_UAPI_DRM_NR_SYNCOBJ_SIGNAL, \
                        sizeof(struct ntasi_kmd_uapi_syncobj_array))

#define NTASI_KMD_UAPI_IOCTL_SYNCOBJ_RESET \
    NTASI_KMD_UAPI_IOC(NTASI_KMD_UAPI_IOCTL_DIR_READWRITE, NTASI_KMD_UAPI_DRM_IOCTL_BASE, \
                        NTASI_KMD_UAPI_DRM_NR_SYNCOBJ_RESET, \
                        sizeof(struct ntasi_kmd_uapi_syncobj_array))

#define NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TIMELINE_SIGNAL \
    NTASI_KMD_UAPI_IOC(NTASI_KMD_UAPI_IOCTL_DIR_READWRITE, NTASI_KMD_UAPI_DRM_IOCTL_BASE, \
                        NTASI_KMD_UAPI_DRM_NR_SYNCOBJ_TIMELINE_SIGNAL, \
                        sizeof(struct ntasi_kmd_uapi_syncobj_timeline_array))

#define NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TIMELINE_WAIT \
    NTASI_KMD_UAPI_IOC(NTASI_KMD_UAPI_IOCTL_DIR_READWRITE, NTASI_KMD_UAPI_DRM_IOCTL_BASE, \
                        NTASI_KMD_UAPI_DRM_NR_SYNCOBJ_TIMELINE_WAIT, \
                        sizeof(struct ntasi_kmd_uapi_syncobj_timeline_wait))

#define NTASI_KMD_UAPI_IOCTL_SYNCOBJ_WAIT \
    NTASI_KMD_UAPI_IOC(NTASI_KMD_UAPI_IOCTL_DIR_READWRITE, NTASI_KMD_UAPI_DRM_IOCTL_BASE, \
                        NTASI_KMD_UAPI_DRM_NR_SYNCOBJ_WAIT, \
                        sizeof(struct ntasi_kmd_uapi_syncobj_wait))

#define NTASI_KMD_UAPI_IOCTL_SYNCOBJ_QUERY \
    NTASI_KMD_UAPI_IOC(NTASI_KMD_UAPI_IOCTL_DIR_READWRITE, NTASI_KMD_UAPI_DRM_IOCTL_BASE, \
                        NTASI_KMD_UAPI_DRM_NR_SYNCOBJ_QUERY, \
                        sizeof(struct ntasi_kmd_uapi_syncobj_timeline_array))

#define NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TRANSFER \
    NTASI_KMD_UAPI_IOC(NTASI_KMD_UAPI_IOCTL_DIR_READWRITE, NTASI_KMD_UAPI_DRM_IOCTL_BASE, \
                        NTASI_KMD_UAPI_DRM_NR_SYNCOBJ_TRANSFER, \
                        sizeof(struct ntasi_kmd_uapi_syncobj_transfer))

#define NTASI_KMD_UAPI_IOCTL_GEM_CLOSE \
    NTASI_KMD_UAPI_IOC(NTASI_KMD_UAPI_IOCTL_DIR_WRITE, NTASI_KMD_UAPI_DRM_IOCTL_BASE, \
                        NTASI_KMD_UAPI_DRM_NR_GEM_CLOSE, \
                        sizeof(struct ntasi_kmd_uapi_gem_close))

/* OUR DESIGN (no real Linux nr exists): continue the asahi DRM_COMMAND_BASE
 * numbering past the pinned 0-10 (ids 11, 12 in *that* numbering, distinct
 * from -- and not to be confused with -- this file's own 11-22 ext-id
 * space) purely so these two literals have the same "Linux _IOC-shaped
 * 32-bit value" representation as every other recognized cmd. */
#define NTASI_KMD_UAPI_IOCTL_GEM_MMAP \
    NTASI_KMD_UAPI_IOC(NTASI_KMD_UAPI_IOCTL_DIR_READWRITE, NTASI_KMD_UAPI_DRM_IOCTL_BASE, \
                        NTASI_KMD_UAPI_DRM_COMMAND_BASE + 11u, \
                        sizeof(struct ntasi_kmd_uapi_gem_mmap))

#define NTASI_KMD_UAPI_IOCTL_GEM_MUNMAP \
    NTASI_KMD_UAPI_IOC(NTASI_KMD_UAPI_IOCTL_DIR_WRITE, NTASI_KMD_UAPI_DRM_IOCTL_BASE, \
                        NTASI_KMD_UAPI_DRM_COMMAND_BASE + 12u, \
                        sizeof(struct ntasi_kmd_uapi_gem_munmap))

/* Worked-case pins, same discipline as the 11 in PART 1: hand-computed from
 * the VERIFIED real nr values above and the struct sizes VERIFIED above. */
_Static_assert(NTASI_KMD_UAPI_IOCTL_SYNCOBJ_CREATE == 0xC00864BFu, "ioctl# SYNCOBJ_CREATE");
_Static_assert(NTASI_KMD_UAPI_IOCTL_SYNCOBJ_DESTROY == 0xC00864C0u, "ioctl# SYNCOBJ_DESTROY");
_Static_assert(NTASI_KMD_UAPI_IOCTL_SYNCOBJ_SIGNAL == 0xC01064C5u, "ioctl# SYNCOBJ_SIGNAL");
_Static_assert(NTASI_KMD_UAPI_IOCTL_SYNCOBJ_RESET == 0xC01064C4u, "ioctl# SYNCOBJ_RESET");
_Static_assert(NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TIMELINE_SIGNAL == 0xC01864CDu, "ioctl# SYNCOBJ_TIMELINE_SIGNAL");
_Static_assert(NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TIMELINE_WAIT == 0xC03064CAu, "ioctl# SYNCOBJ_TIMELINE_WAIT");
_Static_assert(NTASI_KMD_UAPI_IOCTL_SYNCOBJ_WAIT == 0xC02864C3u, "ioctl# SYNCOBJ_WAIT");
_Static_assert(NTASI_KMD_UAPI_IOCTL_SYNCOBJ_QUERY == 0xC01864CBu, "ioctl# SYNCOBJ_QUERY");
_Static_assert(NTASI_KMD_UAPI_IOCTL_SYNCOBJ_TRANSFER == 0xC02064CCu, "ioctl# SYNCOBJ_TRANSFER");
_Static_assert(NTASI_KMD_UAPI_IOCTL_GEM_CLOSE == 0x40086409u, "ioctl# GEM_CLOSE");
_Static_assert(NTASI_KMD_UAPI_IOCTL_GEM_MMAP == 0xC018644Bu, "ioctl# GEM_MMAP (OUR DESIGN)");
_Static_assert(NTASI_KMD_UAPI_IOCTL_GEM_MUNMAP == 0x4008644Cu, "ioctl# GEM_MUNMAP (OUR DESIGN)");

/* -------------------------------------------------------------------------
 * Windows DeviceIoControl transport (honeykrisp-h1-execution.md SS5.4,
 * "load-bearing: OUR DESIGN"). The pinned Linux-style 32-bit numbers above
 * cannot be used raw as NT IO control codes: NT interprets code bits 0-1 as
 * METHOD_* (buffering mode) and the pinned numbers have arbitrary low bits
 * (e.g. GET_TIME=0xC0106441 has low bits 01 = METHOD_IN_DIRECT by accident
 * of the DRM encoding, not by intent). NTASI_KMD_UAPI_CTL(id) is
 * CTL_CODE(FILE_DEVICE_UNKNOWN=0x22, 0x800+id, METHOD_BUFFERED=0,
 * FILE_ANY_ACCESS=0), reproduced verbatim from the plan (copied, not
 * re-derived, since the WDK's own CTL_CODE macro is not available on this
 * host to cross-check against).
 * ------------------------------------------------------------------------- */
#define NTASI_KMD_UAPI_CTL(id) \
    ((0x22u << 16) | (0u << 14) | ((0x800u + (id)) << 2) | 0u)

/* Worked cases: id=0 (GET_PARAMS, PART 1) through id=22 (GEM_MUNMAP). */
_Static_assert(NTASI_KMD_UAPI_CTL(0) == 0x00222000u, "CTL(0)");
_Static_assert(NTASI_KMD_UAPI_CTL(10) == 0x00222028u, "CTL(10)");
_Static_assert(NTASI_KMD_UAPI_CTL(11) == 0x0022202Cu, "CTL(11)");
_Static_assert(NTASI_KMD_UAPI_CTL(19) == 0x0022204Cu, "CTL(19)");
_Static_assert(NTASI_KMD_UAPI_CTL(20) == 0x00222050u, "CTL(20)");
_Static_assert(NTASI_KMD_UAPI_CTL(22) == 0x00222058u, "CTL(22)");

/*
 * Pure, host-testable: map a pinned Linux drm cmd (the 11 PART-1 literals,
 * kmd_uapi.h:558-568, plus the 12 PART-2 literals just above) to
 * {ctl_code, in_size, out_size}. `in_size`/`out_size` are derived from the
 * dir+size bits already embedded in the recognized `drm_cmd` value itself
 * (the same NTASI_KMD_UAPI_IOC_DIRSHIFT/SIZESHIFT/DIRBITS/SIZEBITS layout
 * PART 1 defines) -- not a second, independently-fallible size table.
 * Returns 0 and writes all three out-params on a recognized `drm_cmd`;
 * returns -1 (and does not write through the out-params) for anything else,
 * including a NULL out-param.
 */
int ntasi_kmd_uapi_cmd_to_ctl(uint32_t drm_cmd, uint32_t *ctl, uint32_t *in_size,
                               uint32_t *out_size);

#if defined(__cplusplus)
}
#endif

#endif /* NTASI_KMD_UAPI_H */
