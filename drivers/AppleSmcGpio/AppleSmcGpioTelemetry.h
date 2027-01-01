/* SPDX-License-Identifier: MIT */
#ifndef APPLE_SMC_GPIO_TELEMETRY_H
#define APPLE_SMC_GPIO_TELEMETRY_H

#include <stddef.h>
#include <stdint.h>

/*
 * Structured start telemetry for AppleSmcGpio, in the shape established by
 * drivers/AppleBcmWifi/AppleBcmWifiTelemetry.h: a fixed-width REG_BINARY
 * record with a stable magic, an append-only field list, and a _Static_assert
 * on the size AND on every offset a decoder reads.
 *
 * WHERE IT IS WRITTEN.  Under PLUGPLAY_REGKEY_DRIVER -- the driver's own
 * software key -- never PLUGPLAY_REGKEY_DEVICE.  A real defect was found in
 * this tree's AppleDisplay implementation, where a device-key open failure hit
 * a bare `return;` and the telemetry silently never landed; every failure path
 * in AppleSmcGpioPublishTelemetry() is logged instead of swallowed.
 *
 * On a running desktop the record is at
 *
 *   HKLM\SYSTEM\CurrentControlSet\Control\Class
 *       \{4D36E97D-E325-11CE-BFC1-08002BE10318}\<NNNN>
 *       \AppleSmcGpioStartTelemetryV1        (REG_BINARY)
 *
 * ({4D36E97D-...} is the System setup class, from AppleSmcGpio.inx.)
 *
 * WHAT IT IS FOR.  NO SMC KEY HAS EVER BEEN READ FROM WINDOWS ON THIS MACHINE.
 * Everything downstream -- the battery miniport, the trackpad reset lines --
 * rests on an RTKit handshake against the SMC coprocessor that has never been
 * observed to complete under NT, and the driver deliberately cannot say so out
 * loud: AppleSmcGpioStartController() returns STATUS_SUCCESS whether or not
 * AppleSmcHwStart() worked, because a transport failure must scope to refused
 * pin operations rather than a dead controller (see AppleSmcGpio.c).  From the
 * desktop, a miniport whose session never booted and one whose session booted
 * perfectly are the same devnode in the same state.
 *
 * So the two things this record exists to prove are:
 *
 *   session_boot_status   the REAL status AppleSmcHwStart() returned, before
 *                         StartController discarded it
 *   shmem_address         the address the coprocessor handed back in its
 *                         SMC_INITIALIZE reply. Non-zero is the single
 *                         strongest statement that the handshake completed:
 *                         it is a value only the SMC can produce.
 *
 * and, once those hold, that a key was actually read:
 *
 *   key_reads_attempted / key_reads_succeeded
 *   first_key_read / first_key_bytes   the 4CC of the first key ever read
 *                                      successfully and its first four
 *                                      payload bytes
 *
 * THE SUCCESS MARKER.  success_marker is written ONLY once the SMC session has
 * booted and shared memory has been validated.  Its absence is evidence: a
 * record with a zero success_marker is a positive statement that the RTKit
 * handshake never completed, which the devnode's own state cannot express.
 *
 * REAL STATUS, NOT THE FRAMEWORK'S.  Every NTSTATUS below is stored at the
 * site that produced it. session_boot_status is the load-bearing one -- it is
 * deliberately thrown away by the caller and exists nowhere else.
 *
 * NO WRITE PATH IS RECORDED AS A CAPABILITY.  pin_writes counts the reset-line
 * writes the miniport actually performed for AppleMtpHid; it is an observation,
 * not an interface, and nothing here can drive a pin.
 */

#define APPLE_SMC_GPIO_TELEMETRY_SIGNATURE UINT32_C(0x54475341) /* "ASGT" */
/*
 * Version 1. Any future version APPENDS fields; it never moves or removes one,
 * and the registry value name stays put so an existing decoder keeps finding
 * the record. `size` (not the value name) is what says how much is there.
 */
#define APPLE_SMC_GPIO_TELEMETRY_VERSION 1u
#define APPLE_SMC_GPIO_TELEMETRY_VALUE L"AppleSmcGpioStartTelemetryV1"

/*
 * Written into success_marker the first time the SMC session boots and its
 * shared-memory window validates. Zero means the handshake never completed.
 */
#define APPLE_SMC_GPIO_TELEMETRY_SUCCESS_MARKER UINT32_C(0x504D4853) /* "SHMP" */

/*
 * Bring-up stage, monotonically increasing along the miniport's own sequence.
 * Because StartController cannot fail, the stage is the only thing that says
 * how far the controller actually got.
 */
enum apple_smc_gpio_stage {
    APPLE_SMC_GPIO_STAGE_NONE = 0,
    /* EvtDeviceAdd ran; GpioClx has a controller device. */
    APPLE_SMC_GPIO_STAGE_DEVICE_ADD = 1,
    /* CLIENT_PrepareController mapped and validated the two _CRS windows. */
    APPLE_SMC_GPIO_STAGE_RESOURCES_MAPPED = 2,
    /* CLIENT_StartController ran (it succeeds regardless of the transport). */
    APPLE_SMC_GPIO_STAGE_START_ATTEMPTED = 3,
    /* AppleSmcHwStart() succeeded: RTKit booted and shmem validated. */
    APPLE_SMC_GPIO_STAGE_SESSION_UP = 4,
    /* A GpioIo consumer connected at least one reset pin. */
    APPLE_SMC_GPIO_STAGE_PINS_CONNECTED = 5,
    /* An SMC key was read end to end -- the thing never yet observed. */
    APPLE_SMC_GPIO_STAGE_KEY_READ = 6,
    /* A reset line was actually driven. */
    APPLE_SMC_GPIO_STAGE_PIN_WRITTEN = 7,
    APPLE_SMC_GPIO_STAGE_COMPLETE = 8,
};

/* Boolean state, kept in one word so no field below duplicates another. */
#define APPLE_SMC_GPIO_TELEMETRY_FLAG_RESOURCES_MAPPED UINT32_C(0x00000001)
#define APPLE_SMC_GPIO_TELEMETRY_FLAG_INTERFACE_PUBLISHED UINT32_C(0x00000002)
#define APPLE_SMC_GPIO_TELEMETRY_FLAG_SESSION_UP       UINT32_C(0x00000004)
#define APPLE_SMC_GPIO_TELEMETRY_FLAG_SESSION_BOOTED   UINT32_C(0x00000008)
#define APPLE_SMC_GPIO_TELEMETRY_FLAG_SESSION_CRASHED  UINT32_C(0x00000010)
#define APPLE_SMC_GPIO_TELEMETRY_FLAG_SHMEM_VALID      UINT32_C(0x00000020)
#define APPLE_SMC_GPIO_TELEMETRY_FLAG_EVER_SESSION_UP  UINT32_C(0x00000040)
#define APPLE_SMC_GPIO_TELEMETRY_FLAG_KEY_READ_OBSERVED UINT32_C(0x00000080)
#define APPLE_SMC_GPIO_TELEMETRY_FLAG_PINS_CONNECTED   UINT32_C(0x00000100)
#define APPLE_SMC_GPIO_TELEMETRY_FLAG_PIN_WRITTEN      UINT32_C(0x00000200)
/* Something other than the two MTP reset lines asked to be connected. */
#define APPLE_SMC_GPIO_TELEMETRY_FLAG_PIN_REFUSED      UINT32_C(0x00000400)
/*
 * The WDM DEVICE_CONTROL preprocess registered, so the diagnostic surface
 * is servable on the GUID_DEVINTERFACE_APPLE_SMC handle.  Absent, the
 * battery transport is back to unreachable-by-construction: GpioClx routes
 * the diagnostic IOCTL to the miniport only for resource-hub connection
 * handles and refuses it on the interface handle (measured, msgpioclx
 * 26100 ARM64), and BAT0 can only ever hold an interface handle.
 */
#define APPLE_SMC_GPIO_TELEMETRY_FLAG_DIAG_PREPROCESS  UINT32_C(0x00000800)
/* The SMC said no HELLO: this session goes on where the driver before left it. */
#define APPLE_SMC_GPIO_TELEMETRY_FLAG_SESSION_ADOPTED  UINT32_C(0x00001000)

/*
 * Fixed-width REG_BINARY record.
 *
 * The 64-bit fields lead so natural alignment inserts no compiler padding
 * anywhere; every offset asserted below is load-bearing for the decoder and is
 * exercised by tests/AppleSmcGpioTelemetryTests.c, which round-trips the
 * struct through a byte buffer.
 */
struct apple_smc_gpio_start_telemetry_v1 {
    /* The SMC_INITIALIZE reply. Non-zero here is the proof that the RTKit
     * handshake completed; nothing else in the system can produce it. */
    uint64_t shmem_address;
    /* The two _CRS windows, as translated. */
    uint64_t asc_physical;
    uint64_t sram_physical;
    /* Pins a GpioIo consumer currently holds (bit 25 afe-reset, 26 stm-reset). */
    uint64_t connected_mask;

    uint32_t signature;
    uint32_t version;
    uint32_t size;
    uint32_t stage;
    uint32_t flags;
    uint32_t success_marker;

    /* -- real statuses, stored where they were produced ------------------- */
    /* The last status a controller callback returned to GpioClx. */
    int32_t terminal_status;
    int32_t prepare_status;
    /*
     * THE load-bearing field. AppleSmcHwStart()'s own result, kept before
     * AppleSmcGpioStartController() throws it away and returns
     * STATUS_SUCCESS so a dead transport cannot poison NTAS0050's resource
     * binding. It exists nowhere else, in any log, after the fact.
     */
    int32_t session_boot_status;
    /* The most recent bounded re-boot attempt from AppleSmcGpioEnsureSession. */
    int32_t last_retry_status;
    int32_t last_connect_status;
    int32_t last_write_status;
    int32_t last_diag_status;

    uint32_t asc_length;
    uint32_t sram_length;
    uint32_t interrupt_resource_count;

    /* -- RTKit / SMC session state (struct ntasi_smc_session) ------------- */
    uint32_t iop_power;
    uint32_t ap_power;
    uint32_t system_endpoints;
    uint32_t notification_count;
    uint32_t last_result_code;
    uint32_t boot_attempts;
    uint32_t boot_successes;

    /* -- the observation this driver exists to make ---------------------- */
    uint32_t key_reads_attempted;
    uint32_t key_reads_succeeded;
    uint32_t pin_writes;
    /* The first key ever read successfully, as four ASCII characters (not
     * NUL-terminated), and its first four payload bytes in the order the SMC
     * returned them. All zero means no key has ever been read. */
    char first_key_read[4];
    uint32_t first_key_bytes;

    /*
     * Diagnostic calls serviced by the WDM DEVICE_CONTROL preprocess --
     * the battery transport's actual delivery path -- as opposed to
     * GpioClx's connection-handle dispatch, which key_reads_* alone cannot
     * distinguish.  Claimed from the reserved0 tail-padding slot: same
     * offset, same size, and every existing field is untouched, so an old
     * decoder still reads every value it knew (it saw a guaranteed zero
     * here, which is exactly what a build without the preprocess reports).
     */
    uint32_t diag_preprocess_served;
    /* Explicit, so the struct's 8-byte alignment inserts no IMPLICIT tail
     * padding that a decoder would have to guess at. */
    uint32_t reserved1;
};

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
/*
 * Size AND offsets. This repository has repeatedly been burned by struct
 * offsets that were believed rather than verified, so the decoder's view of
 * this record is pinned field by field: a reordered or resized field breaks
 * the build here instead of silently relabelling every value after it.
 * AppleSmcGpioTelemetry.layout.json carries the same numbers and
 * tests/test_ntasi_driver_telemetry.py asserts the two agree.
 */
#define APPLE_SMC_GPIO_TELEMETRY_ASSERT_OFFSET(_field, _offset)              \
    _Static_assert(offsetof(struct apple_smc_gpio_start_telemetry_v1,        \
                            _field) == (_offset),                            \
                   "ASGT offset moved: " #_field)

_Static_assert(sizeof(struct apple_smc_gpio_start_telemetry_v1) == 152u,
               "ASGT ABI size changed without a version bump");

APPLE_SMC_GPIO_TELEMETRY_ASSERT_OFFSET(shmem_address, 0u);
APPLE_SMC_GPIO_TELEMETRY_ASSERT_OFFSET(asc_physical, 8u);
APPLE_SMC_GPIO_TELEMETRY_ASSERT_OFFSET(sram_physical, 16u);
APPLE_SMC_GPIO_TELEMETRY_ASSERT_OFFSET(connected_mask, 24u);
APPLE_SMC_GPIO_TELEMETRY_ASSERT_OFFSET(signature, 32u);
APPLE_SMC_GPIO_TELEMETRY_ASSERT_OFFSET(version, 36u);
APPLE_SMC_GPIO_TELEMETRY_ASSERT_OFFSET(size, 40u);
APPLE_SMC_GPIO_TELEMETRY_ASSERT_OFFSET(stage, 44u);
APPLE_SMC_GPIO_TELEMETRY_ASSERT_OFFSET(flags, 48u);
APPLE_SMC_GPIO_TELEMETRY_ASSERT_OFFSET(success_marker, 52u);
APPLE_SMC_GPIO_TELEMETRY_ASSERT_OFFSET(terminal_status, 56u);
APPLE_SMC_GPIO_TELEMETRY_ASSERT_OFFSET(prepare_status, 60u);
APPLE_SMC_GPIO_TELEMETRY_ASSERT_OFFSET(session_boot_status, 64u);
APPLE_SMC_GPIO_TELEMETRY_ASSERT_OFFSET(last_retry_status, 68u);
APPLE_SMC_GPIO_TELEMETRY_ASSERT_OFFSET(last_connect_status, 72u);
APPLE_SMC_GPIO_TELEMETRY_ASSERT_OFFSET(last_write_status, 76u);
APPLE_SMC_GPIO_TELEMETRY_ASSERT_OFFSET(last_diag_status, 80u);
APPLE_SMC_GPIO_TELEMETRY_ASSERT_OFFSET(asc_length, 84u);
APPLE_SMC_GPIO_TELEMETRY_ASSERT_OFFSET(sram_length, 88u);
APPLE_SMC_GPIO_TELEMETRY_ASSERT_OFFSET(interrupt_resource_count, 92u);
APPLE_SMC_GPIO_TELEMETRY_ASSERT_OFFSET(iop_power, 96u);
APPLE_SMC_GPIO_TELEMETRY_ASSERT_OFFSET(ap_power, 100u);
APPLE_SMC_GPIO_TELEMETRY_ASSERT_OFFSET(system_endpoints, 104u);
APPLE_SMC_GPIO_TELEMETRY_ASSERT_OFFSET(notification_count, 108u);
APPLE_SMC_GPIO_TELEMETRY_ASSERT_OFFSET(last_result_code, 112u);
APPLE_SMC_GPIO_TELEMETRY_ASSERT_OFFSET(boot_attempts, 116u);
APPLE_SMC_GPIO_TELEMETRY_ASSERT_OFFSET(boot_successes, 120u);
APPLE_SMC_GPIO_TELEMETRY_ASSERT_OFFSET(key_reads_attempted, 124u);
APPLE_SMC_GPIO_TELEMETRY_ASSERT_OFFSET(key_reads_succeeded, 128u);
APPLE_SMC_GPIO_TELEMETRY_ASSERT_OFFSET(pin_writes, 132u);
APPLE_SMC_GPIO_TELEMETRY_ASSERT_OFFSET(first_key_read, 136u);
APPLE_SMC_GPIO_TELEMETRY_ASSERT_OFFSET(first_key_bytes, 140u);
APPLE_SMC_GPIO_TELEMETRY_ASSERT_OFFSET(diag_preprocess_served, 144u);
APPLE_SMC_GPIO_TELEMETRY_ASSERT_OFFSET(reserved1, 148u);
#endif

#endif
