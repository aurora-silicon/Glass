/* SPDX-License-Identifier: MIT
 * Execute the verbatim production PrepareHardware admission boundary.
 * See docs/j813-n1-resource-admission.md for the pre-change failure model.
 * The host descriptor ABI is a model; the native build checks the WDK ABI. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../drivers/AppleCentauriCommon/CentauriPlatformCore.h"
#include "../../drivers/AppleCentauriCommon/CentauriPcieCore.h"

typedef uint32_t ULONG;
typedef uint64_t UINT64;
typedef int32_t NTSTATUS;
typedef struct { int64_t QuadPart; } PHYSICAL_ADDRESS;
typedef struct {
    uint8_t Type, ShareDisposition;
    uint16_t Flags;
    union {
        struct { PHYSICAL_ADDRESS Start; ULONG Length; } Memory;
        struct { ULONG Level, Vector; uint64_t Affinity; } Interrupt;
        uint32_t DevicePrivate[4];
    } u;
} CM_PARTIAL_RESOURCE_DESCRIPTOR, *PCM_PARTIAL_RESOURCE_DESCRIPTOR;
typedef struct {
    CM_PARTIAL_RESOURCE_DESCRIPTOR d[25];
    ULONG count;
    int null_index;
} RESOURCE_LIST, *WDFCMRESLIST;
typedef struct {
    void (*Recover)(void *, ULONG, ULONG, int);
    void *RecoverContext;
    void (*Standby)(void *, ULONG, int (*)(void *, int), void *);
    void *StandbyContext;
    int (*Interrupt)(void *, ULONG, void (*)(void *), void *);
    void *InterruptContext;
} STUB_PROVIDER;
typedef struct {
    int ResourcesHeld;
    volatile long Closing;
    void *Children[2], *Mapped[5], *Lock, *Firmware;
    UINT64 WindowBases[6];
    ULONG FirmwareLength, ChipId, BoardId;
    int InitialDrain, ColdAdmitted, Suspended, WarmSuspended, StandbyClamped;
    ULONG ResetStep, ResetStatus, RomRead, RomStage;
    volatile long RecoveryRequested, ResumeRequested;
    struct cen_pcie Pcie;
    STUB_PROVIDER Provider;
} BUS_CONTEXT, *WDFDEVICE;
#define BusContext(d) (d)
#define RtlZeroMemory(p, n) memset((p), 0, (n))
#define RtlEqualMemory(a, b, n) (memcmp((a), (b), (n)) == 0)
#define TRUE 1
#define FALSE 0
typedef int BOOLEAN;
#define NT_SUCCESS(s) ((s) >= 0)
#define STATUS_SUCCESS ((NTSTATUS)0)
#define STATUS_INVALID_DEVICE_STATE ((NTSTATUS)0xc0000184)
#define STATUS_DEVICE_CONFIGURATION_ERROR ((NTSTATUS)0xc0000182)
#define STATUS_OBJECT_NAME_NOT_FOUND ((NTSTATUS)0xc0000034)
#define STATUS_INSUFFICIENT_RESOURCES ((NTSTATUS)0xc000009a)
#define STATUS_DEVICE_HARDWARE_ERROR ((NTSTATUS)0xc0000483)
#define STATUS_DEVICE_NOT_READY ((NTSTATUS)0xc00000a3)
#define CmResourceTypeInterrupt 2
#define CmResourceTypeMemory 3
#define CmResourceTypeDevicePrivate 129
#define CmResourceShareDeviceExclusive 1
#define CmResourceShareShared 3
#define CM_RESOURCE_INTERRUPT_LEVEL_SENSITIVE 0
#define CM_RESOURCE_INTERRUPT_LATCHED 1
#define CM_RESOURCE_INTERRUPT_MESSAGE 2
#define CM_RESOURCE_INTERRUPT_WAKE_HINT 0x20
#define CM_RESOURCE_MEMORY_READ_WRITE 0
#define PAGE_READWRITE 4
#define PAGE_NOCACHE 0x200
/* drivers/AppleCentauriCommon/Centauri.h */
#define CEN_ALPHA 1

static unsigned firmware, maps, references, unmaps, count_reads, descriptor_reads;
static ULONG fake_adt_chip_id;
static const char *scenario;
static void event(const char *name) {
    printf("{\"case\":\"%s\",\"event\":\"%s\"}\n", scenario, name);
}
static ULONG BusDetectAdtChipId(void) { return fake_adt_chip_id; }
static void BusMark(BUS_CONTEXT *b, ULONG step, NTSTATUS status) {
    (void)b; (void)step; (void)status;
}
static inline long InterlockedCompareExchange(volatile long *target, long value, long comparand) {
    long old = *target; if (old == comparand) *target = value; return old;
}
static long InterlockedExchange(volatile long *target, long value) {
    long old = *target; *target = value; return old;
}
static ULONG FirmwareRevision(const void *image, ULONG length) {
    (void)image; (void)length; abort();
}
static void BusRecover(void *c, ULONG f, ULONG r, BOOLEAN cap) {
    (void)c; (void)f; (void)r; (void)cap; abort();
}
static ULONG WdfCmResourceListGetCount(WDFCMRESLIST r) { ++count_reads; return r->count; }
static PCM_PARTIAL_RESOURCE_DESCRIPTOR WdfCmResourceListGetDescriptor(WDFCMRESLIST r, ULONG i) {
    ++descriptor_reads;
    assert(i < r->count && i < 25);
    return i == (ULONG)r->null_index ? NULL : &r->d[i];
}
static NTSTATUS LoadFirmware(BUS_CONTEXT *b) {
    (void)b; ++firmware; event("firmware-boundary"); return STATUS_OBJECT_NAME_NOT_FOUND;
}
static void Unmap(BUS_CONTEXT *b) { (void)b; ++unmaps; event("cleanup"); }
static void *MmMapIoSpaceEx(PHYSICAL_ADDRESS p, ULONG n, ULONG f) {
    (void)p; (void)n; (void)f; ++maps; abort();
}
static void WdfObjectReference(WDFDEVICE d) { (void)d; ++references; abort(); }
/* These dependencies must never execute in an admission-boundary replay. */
static int ReadPcie(void *c, enum cen_pcie_space s, unsigned f, uint32_t o, unsigned w, uint32_t *v) {
    (void)c; (void)s; (void)f; (void)o; (void)w; (void)v; abort();
}
static int WritePcie(void *c, enum cen_pcie_space s, unsigned f, uint32_t o, unsigned w, uint32_t v) {
    (void)c; (void)s; (void)f; (void)o; (void)w; (void)v; abort();
}
static void DelayUs(void *c, unsigned n) { (void)c; (void)n; abort(); }
static uint64_t NowUs(void *c) { (void)c; abort(); }
static int Relink(void *c, uint32_t i[4]) { (void)c; (void)i; abort(); }
static int TryRelink(void *c, uint32_t i[4], BOOLEAN *u) { (void)c; (void)i; (void)u; abort(); }
static int ResetHeld(void *c) { (void)c; abort(); }
int cen_pcie_cold(struct cen_pcie *p) { (void)p; abort(); }
static void BusStandbyRegister(void *c, ULONG f, BOOLEAN (*q)(void *, BOOLEAN), void *qc) {
    (void)c; (void)f; (void)q; (void)qc; abort();
}
static void BusStandbyOpen(BUS_CONTEXT *b) { (void)b; abort(); }
static void RecordStart(WDFDEVICE d, BUS_CONTEXT *b, ULONG p, NTSTATUS s) {
    (void)d; (void)b; (void)p; (void)s; abort();
}
static int Allocate(void *c, size_t n, struct cen_memory *m) { (void)c; (void)n; (void)m; abort(); }
static void Free(void *c, struct cen_memory *m) { (void)c; (void)m; abort(); }
static int ReadCore(void *c, enum cen_space s, unsigned f, uint32_t o, uint32_t *v) {
    (void)c; (void)s; (void)f; (void)o; (void)v; abort();
}
static int WriteCore(void *c, enum cen_space s, unsigned f, uint32_t o, uint32_t v) {
    (void)c; (void)s; (void)f; (void)o; (void)v; abort();
}
static int Barrier(void *c) { (void)c; abort(); }
static void DelayMs(void *c, unsigned n) { (void)c; (void)n; abort(); }
static int Quiet(void *c, int f) { (void)c; (void)f; abort(); }
static int PrepareRadio(void *c, unsigned f, uint64_t a) { (void)c; (void)f; (void)a; abort(); }
static int Cycle(void *c) { (void)c; abort(); }
static int Authenticate(void *c, const void *p, size_t n) { (void)c; (void)p; (void)n; abort(); }
int cen_pcie_init(struct cen_pcie *p, const struct cen_pcie_io *i) { (void)p; (void)i; abort(); }
static int MapBar(BUS_CONTEXT *b, unsigned f) { (void)b; (void)f; abort(); }
static NTSTATUS CenPlatformProviderInitialize(STUB_PROVIDER *p, WDFDEVICE d, void *l,
                                             const struct cen_host *h, const struct cen_config *c) {
    (void)p; (void)d; (void)l; (void)h; (void)c; abort();
}
static NTSTATUS CenPlatformProviderBoot(STUB_PROVIDER *p, void *f, ULONG n) { (void)p; (void)f; (void)n; abort(); }
static NTSTATUS MakeChildren(BUS_CONTEXT *b) { (void)b; abort(); }
static void BusStandbyRegister(void *c, ULONG f, int (*q)(void *, int), void *x) {
    (void)c; (void)f; (void)q; (void)x; abort();
}
static void BusStandbyOpen(BUS_CONTEXT *b) { (void)b; abort(); }
/* The object is made after the firmware is loaded, never at admission. */
static NTSTATUS BusInterruptCreate(BUS_CONTEXT *b, PCM_PARTIAL_RESOURCE_DESCRIPTOR r,
                                   PCM_PARTIAL_RESOURCE_DESCRIPTOR t) {
    (void)b; (void)r; (void)t; abort();
}
static int BusInterruptRegister(void *c, ULONG f, void (*n)(void *), void *x) {
    (void)c; (void)f; (void)n; (void)x; abort();
}

#include "bus-prepare-production.inc"

/* Independent expected ownership contract; do not initialize fixtures from
 * production Bases/Sizes, otherwise an accidental resource change could pass. */
static const uint64_t expected_base[6] = {
    0x1cb0000000, 0x488000000, 0x488028000, 0x48f010000, 0x39a000300, 0xb80000000
};
static const uint32_t expected_size[6] = {0x200000, 0x20000, 0x4000, 0x1000, 4, 0x600000};
static RESOURCE_LIST raw, translated;
static BUS_CONTEXT bus;
static unsigned cases, failures;
static void fresh(void) {
    memset(&raw, 0, sizeof(raw)); memset(&bus, 0, sizeof(bus));
    fake_adt_chip_id = 0;
    raw.count = 6; raw.null_index = -1;
    for (unsigned i = 0; i < 6; ++i) {
        raw.d[i].Type = CmResourceTypeMemory;
        raw.d[i].ShareDisposition = CmResourceShareDeviceExclusive;
        raw.d[i].Flags = CM_RESOURCE_MEMORY_READ_WRITE;
        raw.d[i].u.Memory.Start.QuadPart = (int64_t)expected_base[i];
        raw.d[i].u.Memory.Length = expected_size[i];
    }
    translated = raw;
}
static void private_descriptor(CM_PARTIAL_RESOURCE_DESCRIPTOR *d, unsigned seed) {
    memset(d, (int)seed, sizeof(*d));
    d->Type = CmResourceTypeDevicePrivate;
}
static void insert_private(RESOURCE_LIST *r, unsigned index, unsigned seed) {
    assert(r->count < 25 && index <= r->count);
    memmove(&r->d[index + 1], &r->d[index], (r->count - index) * sizeof(r->d[0]));
    private_descriptor(&r->d[index], seed); ++r->count;
}
/* The one line Mu may describe: edge, exclusive. Raw and translated name
 * different vectors, which must not matter. */
static void insert_interrupt(unsigned index) {
    CM_PARTIAL_RESOURCE_DESCRIPTOR d;
    assert(raw.count < 25 && index <= raw.count);
    memset(&d, 0, sizeof(d));
    d.Type = CmResourceTypeInterrupt; d.ShareDisposition = CmResourceShareDeviceExclusive;
    d.Flags = CM_RESOURCE_INTERRUPT_LATCHED; d.u.Interrupt.Level = d.u.Interrupt.Vector = 950;
    memmove(&raw.d[index + 1], &raw.d[index], (raw.count - index) * sizeof(raw.d[0]));
    memmove(&translated.d[index + 1], &translated.d[index], (translated.count - index) * sizeof(raw.d[0]));
    raw.d[index] = d; d.u.Interrupt.Level = 8; d.u.Interrupt.Vector = 0x81; d.u.Interrupt.Affinity = 0x3ff;
    translated.d[index] = d; ++raw.count; ++translated.count;
}
static void run(const char *name, NTSTATUS expected, unsigned expected_firmware) {
    scenario = name; firmware = maps = references = unmaps = count_reads = descriptor_reads = 0;
    NTSTATUS actual = BusPrepare(&bus, &raw, &translated);
    int passed = actual == expected && firmware == expected_firmware && !maps && !references &&
                 unmaps == expected_firmware &&
                 (expected != STATUS_INVALID_DEVICE_STATE || (!count_reads && !descriptor_reads));
    ++cases; if (!passed) ++failures;
    printf("{\"case\":\"%s\",\"event\":\"%s\",\"status\":%u,\"expected_status\":%u,"
           "\"firmware_calls\":%u,\"maps\":%u,\"references\":%u,\"cleanup_calls\":%u,"
           "\"count_reads\":%u,\"descriptor_reads\":%u}\n", name, passed ? "pass" : "fail",
           (uint32_t)actual, (uint32_t)expected, firmware, maps, references, unmaps, count_reads, descriptor_reads);
}
static void reject(const char *name) { run(name, STATUS_DEVICE_CONFIGURATION_ERROR, 0); }
static void admit(const char *name) { run(name, STATUS_OBJECT_NAME_NOT_FOUND, 1); }

int main(void) {
    (void)InterlockedCompareExchange;
    char name[96];
    fresh(); admit("six-exact-memory-ranges");
    fresh(); bus.ResourcesHeld = 1; run("owner-already-held", STATUS_INVALID_DEVICE_STATE, 0);
    /* A completed stop (Closing=1, ResourcesHeld=0) clears Closing & RecoveryRequested
     * and admits cleanly on PnP restart; Closing=1 with ResourcesHeld=1 still refuses. */
    fresh(); bus.Closing = 1; bus.RecoveryRequested = 1;
    bus.ResumeRequested = bus.StandbyClamped = bus.InitialDrain = bus.ColdAdmitted = 1;
    bus.Pcie.link_up = bus.Pcie.ready = bus.Pcie.msi_multi = 1;
    bus.Pcie.reset_held = ResetHeld;
    admit("owner-restart-after-stop");
    assert(!bus.Closing && !bus.RecoveryRequested && !bus.ResumeRequested);
    assert(!bus.StandbyClamped && !bus.InitialDrain && !bus.ColdAdmitted);
    assert(!bus.Pcie.link_up && !bus.Pcie.ready && !bus.Pcie.msi_multi && !bus.Pcie.reset_held);
    fresh(); bus.ResourcesHeld = 1; bus.Closing = 1;
    bus.Pcie.ready = 1; bus.Pcie.reset_held = ResetHeld;
    run("owner-held-and-closing", STATUS_INVALID_DEVICE_STATE, 0);
    assert(bus.Pcie.ready && bus.Pcie.reset_held == ResetHeld);
    for (unsigned i = 0; i <= 6; ++i) {
        fresh(); insert_private(&raw, i, 0xa5); insert_private(&translated, i, 0x5a);
        snprintf(name, sizeof(name), "opaque-metadata-at-%u", i); admit(name);
    }
    fresh();
    for (unsigned i = 0; i < 6; ++i) {
        insert_private(&raw, i * 2 + 1, 0xa5 + i);
        insert_private(&translated, i * 2 + 1, 0x5a + i);
    }
    admit("windows-interleaved-private-metadata");
    fresh();
    for (unsigned i = 0; i < 18; ++i) {
        insert_private(&raw, i, i + 1); insert_private(&translated, i, i + 127);
    }
    admit("maximum-24-descriptors");
    insert_private(&raw, 24, 17); insert_private(&translated, 24, 43);
    reject("over-limit-25-descriptors");
    fresh(); raw.count = translated.count = 0; reject("empty-lists");
    fresh(); raw.count = translated.count = 5; reject("too-few-descriptors");
    fresh(); raw.count = 5; reject("raw-count-mismatch");
    fresh(); translated.count = 5; reject("translated-count-mismatch");
    fresh(); raw.count = translated.count = UINT32_MAX; reject("unbounded-count");
    fresh();
    for (unsigned i = 0; i < 6; ++i) {
        private_descriptor(&raw.d[i], 0x31); private_descriptor(&translated.d[i], 0x91);
    }
    reject("all-private-no-memory");
    for (unsigned range = 0; range < 6; ++range) {
        /* Distinct memory orderings cannot change the six-range identity. */
        fresh();
        for (unsigned i = 0; i < 6; ++i) translated.d[i] = raw.d[(i + range) % 6];
        raw = translated; snprintf(name, sizeof(name), "memory-rotation-%u", range); admit(name);
        for (unsigned mutation = 0; mutation < 18; ++mutation) {
            fresh();
            switch (mutation) {
            case 0: raw.null_index = (int)range; break;
            case 1: translated.null_index = (int)range; break;
            case 2: raw.d[range].Type = 1; break;
            case 3: translated.d[range].Type = 1; break;
            case 4: raw.d[range].Type = translated.d[range].Type = 1; break;
            case 5: raw.d[range].u.Memory.Start.QuadPart += 4; break;
            case 6: translated.d[range].u.Memory.Start.QuadPart += 4; break;
            case 7: raw.d[range].u.Memory.Length += 4; break;
            case 8: translated.d[range].u.Memory.Length += 4; break;
            case 9: raw.d[range].ShareDisposition = 3; break;
            case 10: translated.d[range].ShareDisposition = 3; break;
            case 11: raw.d[range].Flags = 1; break;
            case 12: translated.d[range].Flags = 1; break;
            case 13: raw.d[range].u.Memory.Start.QuadPart += 4; translated = raw; break;
            case 14: raw.d[range].u.Memory.Length += 4; translated = raw; break;
            case 15: raw.d[range] = raw.d[(range + 1) % 6]; translated = raw; break;
            case 16: private_descriptor(&raw.d[range], 0xa5); translated = raw; break;
            case 17: raw.d[range].Type = translated.d[range].Type = 7; break;
            }
            snprintf(name, sizeof(name), "range-%u-reject-mutation-%u", range, mutation); reject(name);
        }
        /* No unsupported protection bit may be accepted on either side. */
        for (unsigned bit = 0; bit < 16; ++bit) {
            fresh(); raw.d[range].Flags = translated.d[range].Flags = (uint16_t)(1u << bit);
            snprintf(name, sizeof(name), "range-%u-reject-protection-bit-%u", range, bit); reject(name);
        }
    }
    /* The optional Wi-Fi interrupt (BUS.md I1, I2). */
    for (unsigned i = 0; i <= 6; ++i) {
        fresh(); insert_interrupt(i);
        snprintf(name, sizeof(name), "interrupt-at-%u", i); admit(name);
    }
    fresh(); insert_interrupt(6);
    raw.d[6].Flags = translated.d[6].Flags = CM_RESOURCE_INTERRUPT_LATCHED | CM_RESOURCE_INTERRUPT_WAKE_HINT;
    admit("interrupt-with-wake-hint");
    fresh(); insert_interrupt(2); insert_private(&raw, 3, 0xa5); insert_private(&translated, 3, 0x5a);
    admit("interrupt-with-private-metadata");
    fresh(); insert_interrupt(6); insert_interrupt(7); reject("two-interrupts");
    fresh(); insert_interrupt(6); raw.count = translated.count = 6;
    raw.d[5] = raw.d[6]; translated.d[5] = translated.d[6]; reject("interrupt-instead-of-a-range");
    for (unsigned mutation = 0; mutation < 8; ++mutation) {
        fresh(); insert_interrupt(3);
        switch (mutation) {
        case 0: raw.d[3].Flags = translated.d[3].Flags = CM_RESOURCE_INTERRUPT_LEVEL_SENSITIVE; break;
        case 1: raw.d[3].Flags = CM_RESOURCE_INTERRUPT_LEVEL_SENSITIVE; break;
        case 2: translated.d[3].Flags = CM_RESOURCE_INTERRUPT_LEVEL_SENSITIVE; break;
        case 3: raw.d[3].Flags = translated.d[3].Flags = CM_RESOURCE_INTERRUPT_LATCHED | CM_RESOURCE_INTERRUPT_MESSAGE; break;
        case 4: raw.d[3].ShareDisposition = translated.d[3].ShareDisposition = CmResourceShareShared; break;
        case 5: raw.d[3].ShareDisposition = CmResourceShareShared; break;
        case 6: translated.d[3].ShareDisposition = CmResourceShareShared; break;
        case 7: translated.d[3].Type = CmResourceTypeDevicePrivate; break;
        }
        snprintf(name, sizeof(name), "interrupt-reject-mutation-%u", mutation); reject(name);
    }
    /* Multi-SoC profiles (J804/T8152, T6050, T6051) + WindowBases[] + ADT-gated fallback. */
    {
        static const uint64_t j804_base[6] = {
            0x1cb0000000ULL, 0x388000000ULL, 0x388028000ULL,
            0x38f010000ULL, 0x31a00000cULL, 0xb80000000ULL
        };
        static const uint64_t t6050_base[6] = {
            0x1cb0000000ULL, 0x410000000ULL, 0x410028000ULL,
            0x417010000ULL, 0x29c000100ULL, 0xb80000000ULL
        };
        static const uint64_t novel_t6051_base[6] = {
            0x1cb0000000ULL, 0x420000000ULL, 0x420028000ULL,
            0x427010000ULL, 0x29c080004ULL, 0xc80000000ULL
        };
        fresh();
        for (unsigned i = 0; i < 6; ++i)
            raw.d[i].u.Memory.Start.QuadPart = (int64_t)j804_base[i];
        translated = raw;
        admit("j804-t8152-six-memory-ranges");
        assert(bus.ChipId == 0x8152u && bus.Pcie.t8152 == 1u &&
               bus.WindowBases[4] == 0x31a00000cULL &&
               bus.WindowBases[5] == 0xb80000000ULL);

        /* Non-J804 T8152 board with alternate PERST pad inside pinctrl_ap range
         * [0x31a000000, 0x31a044000) must be admitted via kProfiles[1] pad range. */
        fresh();
        for (unsigned i = 0; i < 6; ++i)
            raw.d[i].u.Memory.Start.QuadPart = (int64_t)j804_base[i];
        raw.d[4].u.Memory.Start.QuadPart = (int64_t)0x31a000100ULL;
        translated = raw;
        admit("t8152-non-j804-perst-pad-in-range");
        assert(bus.ChipId == 0x8152u && bus.Pcie.t8152 == 1u &&
               bus.WindowBases[4] == 0x31a000100ULL &&
               bus.WindowBases[5] == 0xb80000000ULL);

        /* T8152 PERST pad outside [0x31a000000, 0x31a044000) rejected without ADT. */
        fresh();
        for (unsigned i = 0; i < 6; ++i)
            raw.d[i].u.Memory.Start.QuadPart = (int64_t)j804_base[i];
        raw.d[4].u.Memory.Start.QuadPart = (int64_t)0x31a044000ULL;
        translated = raw;
        reject("t8152-perst-pad-out-of-range-without-adt");

        /* Non-J804 T8152 board with shifted MMIO bases admitted via live ADT fallback. */
        fresh();
        for (unsigned i = 0; i < 6; ++i)
            raw.d[i].u.Memory.Start.QuadPart = (int64_t)novel_t6051_base[i];
        translated = raw;
        fake_adt_chip_id = 0x8152u;
        admit("novel-t8152-bases-admitted-with-adt");
        assert(bus.ChipId == 0x8152u && bus.Pcie.t8152 == 1u &&
               bus.WindowBases[5] == 0xc80000000ULL);

        fresh();
        for (unsigned i = 0; i < 6; ++i)
            raw.d[i].u.Memory.Start.QuadPart = (int64_t)t6050_base[i];
        translated = raw;
        admit("t6050-six-memory-ranges");
        assert(bus.ChipId == 0x6050u && bus.Pcie.t8152 == 0u &&
               bus.WindowBases[4] == 0x29c000100ULL &&
               bus.WindowBases[5] == 0xb80000000ULL);

        fresh();
        for (unsigned i = 0; i < 6; ++i)
            raw.d[i].u.Memory.Start.QuadPart = (int64_t)t6050_base[i];
        translated = raw;
        fake_adt_chip_id = 0x6051u;
        admit("t6051-disambiguated-from-live-adt");
        assert(bus.ChipId == 0x6051u && bus.Pcie.t8152 == 0u &&
               bus.WindowBases[5] == 0xb80000000ULL);

        /* Novel bases rejected without live ADT confirmation... */
        fresh();
        for (unsigned i = 0; i < 6; ++i)
            raw.d[i].u.Memory.Start.QuadPart = (int64_t)novel_t6051_base[i];
        translated = raw;
        reject("novel-t6051-bases-rejected-without-adt");

        /* ...and admitted via ADT-gated size/alignment fallback with WindowBases[5] captured. */
        fresh();
        for (unsigned i = 0; i < 6; ++i)
            raw.d[i].u.Memory.Start.QuadPart = (int64_t)novel_t6051_base[i];
        translated = raw;
        fake_adt_chip_id = 0x6051u;
        admit("novel-t6051-bases-admitted-with-adt");
        assert(bus.ChipId == 0x6051u && bus.WindowBases[5] == 0xc80000000ULL);

        /* Misaligned non-PAD window rejected even with live ADT chip ID. */
        fresh();
        for (unsigned i = 0; i < 6; ++i)
            raw.d[i].u.Memory.Start.QuadPart = (int64_t)novel_t6051_base[i];
        raw.d[5].u.Memory.Start.QuadPart += 0x100;
        translated = raw;
        fake_adt_chip_id = 0x6051u;
        reject("adt-fallback-rejects-misaligned-bar");

        /* Overlapping windows rejected even with live ADT chip ID. */
        fresh();
        for (unsigned i = 0; i < 6; ++i)
            raw.d[i].u.Memory.Start.QuadPart = (int64_t)novel_t6051_base[i];
        raw.d[2].u.Memory.Start.QuadPart = raw.d[1].u.Memory.Start.QuadPart + 0x1000;
        translated = raw;
        fake_adt_chip_id = 0x6051u;
        reject("adt-fallback-rejects-overlapping-windows");

        /* Unsupported ADT chip ID rejected by fallback. */
        fresh();
        for (unsigned i = 0; i < 6; ++i)
            raw.d[i].u.Memory.Start.QuadPart = (int64_t)novel_t6051_base[i];
        translated = raw;
        fake_adt_chip_id = 0x6031u;
        reject("adt-fallback-rejects-non-n1-chip");
    }
    printf("{\"result\":\"%s\",\"cases\":%u,\"failures\":%u,\"hardware_accessed\":false}\n",
           failures ? "failed" : "passed", cases, failures);
    return failures ? 1 : 0;
}
