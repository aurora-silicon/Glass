/* SPDX-License-Identifier: MIT */
/*
 * The camera firmware dies in the middle of a stream.  What the driver may get
 * wrong then:
 *
 *   it does not notice, and the picture stands still;
 *   it takes something else for a death: a program that does not read, a slow
 *     first picture, a stream that was just started;
 *   it restarts a camera that is broken for good again and again, or gives up
 *     for ever after a few deaths far apart;
 *   it takes a firmware that is slow to start for a dead one;
 *   it sends commands to a dead firmware, which cost 3 s each, or leaves a
 *     living one streaming because it still takes it for dead;
 *   it touches a register of the ISP while that has no power (the machine is
 *     gone then): the poll, the service thread, a restart after D0;
 *   a picture is copied out of a buffer the restart has freed;
 *   the pin closes meanwhile: a deadlock, or a restart for a pin that is gone;
 *   the restart fails half-way: no second try, or a pin that cannot be closed
 *     or opened again;
 *   it asks for memory in one run, which Windows may have to search for, or
 *     takes pages that lie apart for one run.
 *
 * Threads: the program (0), the worker that processes the pin and the driver's
 * service thread.  One runs at a time.  It hands over where it waits, and
 * with g_preempt also at random at every call into the kernel, so a seed is one
 * order of events that can be repeated.  Time is virtual.
 */
#include "AppleIsp.h"
#include <pthread.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

#define MS 10000ull
#define THREADS 8

static const char *g_case = "";
static unsigned g_seed;
static void fail(const char *what)
{
    printf("FAIL %s (seed %u): %s\n", g_case, g_seed, what);
    fflush(stdout);
    abort();
}
#define CHECK(c) do { if (!(c)) fail(#c); } while (0)

/* ------------------------------------------------------- threads and time */

struct thread {
    int type; /* OBJ_THREAD */
    bool alive;
    pthread_cond_t turn;
    KSTART_ROUTINE *start;
    PVOID context;
    KMUTEX *held[8];
    int held_count, spin;
    /* While it waits: for one of these or for the time, and since when. */
    PVOID *objects;
    ULONG count;
    ULONGLONG until;
    unsigned long since;
    int granted;
};
static struct thread g_threads[THREADS];
static pthread_mutex_t g_baton = PTHREAD_MUTEX_INITIALIZER;
static int g_turn;
static __thread int g_me;
static ULONGLONG g_now = 1000u * MS, g_limit;
static unsigned long g_waits;
static unsigned g_preempt, g_rng;
static bool g_in_dpc;
static KTIMER *g_timer;
static NTASI_ISP_DEVICE *g_dev;
static void fw_run(void);

static unsigned rnd(void)
{
    g_rng = g_rng * 1103515245u + 12345u;
    return g_rng >> 16;
}
static bool signalled(const void *o, int me)
{
    switch (*(const int *)o) {
    case OBJ_THREAD:
        return !((const struct thread *)o)->alive;
    case OBJ_EVENT:
        return ((const KEVENT *)o)->Set;
    case OBJ_MUTEX:
        return ((const KMUTEX *)o)->Depth == 0 || ((const KMUTEX *)o)->Owner == me;
    }
    fail("waits for something that is not an object");
    return false;
}
static bool ready(int n)
{
    const struct thread *t = &g_threads[n];

    if (!t->alive)
        return false;
    if (t->granted != 0 || g_now >= t->until)
        return true;
    for (ULONG i = 0; i < t->count; ++i)
        if (signalled(t->objects[i], n))
            return true;
    return false;
}
static void pass_time(ULONGLONG t)
{
    bool nested = g_in_dpc;

    g_now += t;
    if (g_now > g_limit)
        fail("nothing moves any more");
    if (nested)
        return;
    g_in_dpc = true;
    if (g_timer != NULL && g_timer->Active && g_now >= g_timer->Due) {
        g_timer->Due = g_now + g_timer->Period;
        g_timer->Dpc->Routine(g_timer->Dpc, g_timer->Dpc->Context, NULL, NULL);
    }
    fw_run();
    g_in_dpc = false;
}
/* Let the next thread run that can; a round of all of them takes 1 ms. */
static void give(int n)
{
    pthread_mutex_lock(&g_baton);
    g_turn = n;
    pthread_cond_signal(&g_threads[n].turn);
    while (g_turn != g_me)
        pthread_cond_wait(&g_threads[g_me].turn, &g_baton);
    pthread_mutex_unlock(&g_baton);
}
static int next_thread(void)
{
    int n = g_me;

    do {
        n = (n + 1) % THREADS;
        if (n == 0)
            pass_time(MS);
    } while (!ready(n));
    return n;
}
static void pass(void)
{
    int n;

    if (g_threads[g_me].spin != 0 || g_in_dpc)
        fail("waits with a spin lock or in a DPC");
    n = next_thread();
    if (n != g_me)
        give(n);
}
static void point(void)
{
    if (g_preempt != 0u && !g_in_dpc && g_threads[g_me].spin == 0 && rnd() % g_preempt == 0u)
        pass();
}
static void sleep_100ns(ULONGLONG t)
{
    struct thread *me = &g_threads[g_me];

    me->until = g_now + t;
    pass();
    me->until = 0u;
}
static void sleep_ms(unsigned ms) { sleep_100ns(ms * MS); }
static void *thread_main(void *p)
{
    struct thread *t = p;

    g_me = (int)(t - g_threads);
    pthread_mutex_lock(&g_baton);
    while (g_turn != g_me)
        pthread_cond_wait(&t->turn, &g_baton);
    pthread_mutex_unlock(&g_baton);
    t->start(t->context);
    return NULL;
}
static struct thread *thread_new(KSTART_ROUTINE *start, PVOID context)
{
    for (int i = 1; i < THREADS; ++i) {
        struct thread *t = &g_threads[i];
        pthread_t id;
        if (t->alive)
            continue;
        memset(t, 0, sizeof(*t));
        t->type = OBJ_THREAD;
        t->alive = true;
        t->start = start;
        t->context = context;
        pthread_cond_init(&t->turn, NULL);
        CHECK(pthread_create(&id, NULL, thread_main, t) == 0);
        pthread_detach(id);
        return t;
    }
    fail("too many threads");
    return NULL;
}
static void thread_end(void)
{
    int n;

    CHECK(g_threads[g_me].held_count == 0);
    g_threads[g_me].alive = false;
    n = next_thread();
    pthread_mutex_lock(&g_baton);
    g_turn = n;
    pthread_cond_signal(&g_threads[n].turn);
    pthread_mutex_unlock(&g_baton);
    pthread_exit(NULL);
}

PVOID PsThreadTypeObject, *PsThreadType = &PsThreadTypeObject;
NTSTATUS PsCreateSystemThread(HANDLE *H, ULONG A, PVOID O, HANDLE P, PVOID C, KSTART_ROUTINE *S, PVOID X)
{
    *H = thread_new(S, X);
    return STATUS_SUCCESS;
}
VOID PsTerminateSystemThread(NTSTATUS S) { thread_end(); }
NTSTATUS ObReferenceObjectByHandle(HANDLE H, ULONG A, PVOID T, int M, PVOID *O, PVOID I) { *O = H; return STATUS_SUCCESS; }
VOID ObDereferenceObject(PVOID O) { }

/* ----------------------------------------------------------- waits, locks */

/* The order the driver promises: processing mutex, RestartLock, CommandLock. */
static int lock_rank(const KMUTEX *m)
{
    return m == &g_dev->RestartLock ? 2 : m == &g_dev->CommandLock ? 3 : 1;
}
static void own(KMUTEX *m, int n)
{
    if (m->Depth++ == 0) {
        m->Owner = n;
        g_threads[n].held[g_threads[n].held_count++] = m;
    }
}
static bool take(PVOID o)
{
    if (!signalled(o, g_me))
        return false;
    if (*(int *)o == OBJ_MUTEX)
        own(o, g_me);
    else if (*(int *)o == OBJ_EVENT && ((KEVENT *)o)->Sync)
        ((KEVENT *)o)->Set = FALSE;
    return true;
}
NTSTATUS KeWaitForMultipleObjects(ULONG N, PVOID *O, int T, int R, int M, BOOLEAN A, PLARGE_INTEGER Timeout, PVOID B)
{
    ULONGLONG until = Timeout == NULL ? ~0ull : g_now + (ULONGLONG)-Timeout->QuadPart;
    struct thread *me = &g_threads[g_me];

    CHECK(Timeout == NULL || Timeout->QuadPart <= 0);
    if (g_in_dpc || me->spin != 0)
        fail("waits with a spin lock or in a DPC");
    point();
    me->since = ++g_waits;
    for (;;) {
        int got = me->granted;

        me->objects = NULL;
        me->count = 0u;
        me->until = 0u;
        me->granted = 0;
        if (got != 0)
            return got - 1;
        for (ULONG i = 0; i < N; ++i)
            if (take(O[i]))
                return (NTSTATUS)i;
        if (g_now >= until)
            return STATUS_TIMEOUT;
        me->objects = O;
        me->count = N;
        me->until = until;
        pass();
    }
}
NTSTATUS KeWaitForSingleObject(PVOID O, int R, int M, BOOLEAN A, PLARGE_INTEGER Timeout)
{
    const struct thread *t = &g_threads[g_me];

    if (*(int *)O == OBJ_MUTEX && (Timeout == NULL || Timeout->QuadPart != 0))
        for (int i = 0; i < t->held_count; ++i)
            if (t->held[i] != O && lock_rank(t->held[i]) > lock_rank(O))
                fail("takes two locks in the wrong order");
    return KeWaitForMultipleObjects(1, &O, WaitAny, R, M, A, Timeout, NULL);
}
VOID KeInitializeMutex(KMUTEX *M, ULONG L) { memset(M, 0, sizeof(*M)); M->Type = OBJ_MUTEX; }
LONG KeReleaseMutex(KMUTEX *M, BOOLEAN W)
{
    struct thread *t = &g_threads[g_me];

    CHECK(M->Depth > 0 && M->Owner == g_me);
    if (--M->Depth == 0) {
        struct thread *next = NULL;
        int at = 0;

        for (int i = 0; i < t->held_count; ++i)
            if (t->held[i] == M) {
                t->held[i] = t->held[--t->held_count];
                break;
            }
        /* The kernel hands it to the one that has waited longest. */
        for (int n = 0; n < THREADS; ++n)
            for (ULONG i = 0; g_threads[n].alive && g_threads[n].granted == 0 && i < g_threads[n].count; ++i)
                if (g_threads[n].objects[i] == M && (next == NULL || g_threads[n].since < next->since)) {
                    next = &g_threads[n];
                    at = (int)i;
                }
        if (next != NULL) {
            own(M, (int)(next - g_threads));
            next->granted = at + 1;
        }
    }
    point();
    return 0;
}
VOID KeInitializeEvent(KEVENT *E, int T, BOOLEAN S) { E->Type = OBJ_EVENT; E->Sync = T == SynchronizationEvent; E->Set = S; }
LONG KeSetEvent(KEVENT *E, int I, BOOLEAN W) { CHECK(E->Type == OBJ_EVENT); E->Set = TRUE; return 0; }
VOID KeInitializeTimerEx(KTIMER *T, int X) { memset(T, 0, sizeof(*T)); }
BOOLEAN KeSetTimerEx(KTIMER *T, LARGE_INTEGER D, LONG P, PKDPC Dpc)
{
    T->Due = g_now + (ULONGLONG)-D.QuadPart;
    T->Period = (ULONGLONG)P * MS;
    T->Dpc = Dpc;
    T->Active = TRUE;
    g_timer = T;
    return FALSE;
}
BOOLEAN KeCancelTimer(KTIMER *T) { T->Active = FALSE; return TRUE; }
VOID KeInitializeDpc(PKDPC D, KDEFERRED_ROUTINE *R, PVOID C) { D->Routine = R; D->Context = C; }
VOID KeFlushQueuedDpcs(VOID) { point(); }
VOID KeInitializeSpinLock(KSPIN_LOCK *L) { L->Held = 0; }
VOID KeAcquireSpinLock(KSPIN_LOCK *L, KIRQL *Q) { point(); CHECK(!L->Held); L->Held = 1; g_threads[g_me].spin++; *Q = 0; }
VOID KeReleaseSpinLock(KSPIN_LOCK *L, KIRQL Q) { CHECK(L->Held); L->Held = 0; g_threads[g_me].spin--; point(); }
KIRQL KeAcquireInterruptSpinLock(PKINTERRUPT I) { return 0; }
VOID KeReleaseInterruptSpinLock(PKINTERRUPT I, KIRQL Q) { }
KIRQL KeGetCurrentIrql(VOID) { return PASSIVE_LEVEL; }
ULONGLONG KeQueryInterruptTime(VOID) { return g_now; }
VOID KeStallExecutionProcessor(ULONG Us) { pass_time(Us * 10u); point(); }
NTSTATUS KeDelayExecutionThread(int M, BOOLEAN A, PLARGE_INTEGER I)
{
    sleep_100ns((ULONGLONG)-I->QuadPart);
    return STATUS_SUCCESS;
}

/* ----------------------------------------------------------------- memory */

static int g_surfaces; /* allocations that are still there */
static unsigned g_runs; /* how often it asked for one run of memory */
PVOID MmAllocateContiguousMemorySpecifyCache(SIZE_T S, PHYSICAL_ADDRESS L, PHYSICAL_ADDRESS H, PHYSICAL_ADDRESS B, int C)
{
    PVOID p = malloc(S);
    CHECK(p != NULL);
    g_surfaces++;
    g_runs++;
    point();
    return p;
}
VOID MmFreeContiguousMemorySpecifyCache(PVOID P, SIZE_T S, int C) { point(); CHECK(P != NULL); g_surfaces--; memset(P, 0xdd, S); free(P); }

/*
 * Memory whose pages lie apart: runs of one to four 16 KiB chunks.  A physical
 * address is an address in g_ram; what the driver maps is a second view of the
 * same pages, in order.
 */
#define CHUNK 0x4000u
#define CHUNKS 0x8000u /* 512 MiB, used as far as needed */
#define PER_CHUNK (CHUNK / PAGE_SIZE)
struct _MDL { ULONG Bytes; bool Freed; PVOID View; PFN_NUMBER Pfn[]; };
static PUCHAR g_ram;
static int g_ram_fd;
static bool g_ram_used[CHUNKS];
/* What Windows answers to one request in so many (0: always as asked). */
static unsigned g_no_pages, g_no_view, g_bad_pages, g_no_map;

static bool one_in(unsigned n) { return n != 0u && rnd() % n == 0u; }
static void ram_init(void)
{
    PUCHAR p;

#ifdef __linux__
    g_ram_fd = memfd_create("ram", 0);
#else
    char tmpl[] = "/tmp/isp-ram-XXXXXX";
    g_ram_fd = mkstemp(tmpl);
    if (g_ram_fd >= 0)
        unlink(tmpl);
#endif
    CHECK(g_ram_fd >= 0 && ftruncate(g_ram_fd, (off_t)CHUNKS * CHUNK) == 0);
    p = mmap(NULL, (size_t)CHUNKS * CHUNK + CHUNK, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(p != MAP_FAILED);
    p = (PUCHAR)(((uintptr_t)p + CHUNK - 1u) & ~(uintptr_t)(CHUNK - 1u));
    g_ram = mmap(p, (size_t)CHUNKS * CHUNK, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, g_ram_fd, 0);
    CHECK(g_ram == p);
}
PMDL MmAllocatePagesForMdlEx(PHYSICAL_ADDRESS L, PHYSICAL_ADDRESS H, PHYSICAL_ADDRESS Skip,
                             SIZE_T Total, int C, ULONG Flags)
{
    const ULONG chunks = (ULONG)(Total / CHUNK);
    unsigned at = 0, group = 0;
    PMDL m;

    point();
    CHECK(g_threads[g_me].spin == 0 && Total != 0u && Total % CHUNK == 0u && Skip.QuadPart == CHUNK);
    /* Without these Windows gives single pages, or fewer than asked for. */
    CHECK(Flags == (MM_ALLOCATE_REQUIRE_CONTIGUOUS_CHUNKS | MM_ALLOCATE_FULLY_REQUIRED));
    if (one_in(g_no_pages))
        return NULL;
    m = malloc(sizeof(*m) + chunks * PER_CHUNK * sizeof(m->Pfn[0]));
    CHECK(m != NULL);
    m->Bytes = (ULONG)Total;
    m->Freed = false;
    m->View = NULL;
    for (ULONG i = 0; i < chunks; ++i) {
        if (group == 0u || at + 1u == CHUNKS || g_ram_used[at + 1u]) {
            /* the first free chunk that leaves the one before it free */
            group = 1u + rnd() % 4u;
            for (at = 1u; at < CHUNKS && (g_ram_used[at] || g_ram_used[at - 1u]); ++at)
                ;
            CHECK(at < CHUNKS);
        } else {
            ++at;
        }
        group--;
        g_ram_used[at] = true;
        memset(g_ram + (size_t)at * CHUNK, 0, CHUNK);
        for (ULONG p = 0; p < PER_CHUNK; ++p)
            m->Pfn[i * PER_CHUNK + p] = ((uintptr_t)g_ram + (size_t)at * CHUNK) / PAGE_SIZE + p;
    }
    if (one_in(g_bad_pages)) {
        ULONG i = rnd() % (chunks * PER_CHUNK - 1u);
        PFN_NUMBER p = m->Pfn[i];
        m->Pfn[i] = m->Pfn[i + 1u];
        m->Pfn[i + 1u] = p;
    }
    g_surfaces++;
    point();
    return m;
}
VOID MmFreePagesFromMdl(PMDL M)
{
    point();
    CHECK(!M->Freed && M->View == NULL);
    for (ULONG i = 0; i < M->Bytes / PAGE_SIZE; ++i) {
        PUCHAR page = (PUCHAR)(uintptr_t)(M->Pfn[i] * PAGE_SIZE);
        memset(page, 0xdd, PAGE_SIZE);
        g_ram_used[(size_t)(page - g_ram) / CHUNK] = false;
    }
    M->Freed = true;
    g_surfaces--;
}
VOID ExFreePool(PVOID P) { CHECK(((PMDL)P)->Freed); free(P); }
ULONG MmGetMdlByteCount(PMDL M) { return M->Bytes; }
PFN_NUMBER *MmGetMdlPfnArray(PMDL M) { CHECK(!M->Freed); return M->Pfn; }
PVOID MmMapLockedPagesSpecifyCache(PMDL M, int Mode, int C, PVOID At, ULONG BugCheck, ULONG Priority)
{
    PUCHAR v;

    point();
    CHECK(!M->Freed && M->View == NULL && Mode == KernelMode && C == MmCached && BugCheck == FALSE);
    if (one_in(g_no_view))
        return NULL;
    v = mmap(NULL, M->Bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(v != MAP_FAILED);
    for (ULONG i = 0, n; i < M->Bytes / PAGE_SIZE; i += n) {
        for (n = 1u; i + n < M->Bytes / PAGE_SIZE && M->Pfn[i + n] == M->Pfn[i] + n; ++n)
            ;
        CHECK(mmap(v + (size_t)i * PAGE_SIZE, (size_t)n * PAGE_SIZE, PROT_READ | PROT_WRITE,
                   MAP_SHARED | MAP_FIXED, g_ram_fd,
                   (off_t)(M->Pfn[i] * PAGE_SIZE - (uintptr_t)g_ram)) != MAP_FAILED);
    }
    M->View = v;
    return v;
}
VOID MmUnmapLockedPages(PVOID P, PMDL M)
{
    point();
    CHECK(P != NULL && P == M->View);
    CHECK(munmap(P, M->Bytes) == 0);
    M->View = NULL;
}
PVOID MmAllocateContiguousMemory(SIZE_T S, PHYSICAL_ADDRESS H) { abort(); }
VOID MmFreeContiguousMemory(PVOID P) { abort(); }
PHYSICAL_ADDRESS MmGetPhysicalAddress(PVOID P) { PHYSICAL_ADDRESS a = { (LONGLONG)(uintptr_t)P }; return a; }
PVOID MmMapIoSpaceEx(PHYSICAL_ADDRESS P, SIZE_T S, ULONG X) { abort(); }
VOID MmUnmapIoSpace(PVOID P, SIZE_T S) { abort(); }
PVOID ExAllocatePool2(ULONGLONG F, SIZE_T S, ULONG T) { return calloc(1, S); }
VOID ExFreePoolWithTag(PVOID P, ULONG T) { free(P); }

/* A picture takes a while: others run meanwhile. */
VOID RtlCopyMemory(PVOID To, const void *From, SIZE_T Size)
{
    SIZE_T half = Size > 0x10000u ? Size / 2u : 0u;

    memcpy(To, From, half);
    if (half != 0u)
        point();
    memcpy((PUCHAR)To + half, (const UCHAR *)From + half, Size - half);
}

/* The DART: what the firmware may reach. */
static PUCHAR g_dart[0x100000000ull / CHUNK];
static int g_map_count;
static NTSTATUS dart_map(APPLE_ISP_DIRECT_STATE *s, ULONGLONG iova, ULONGLONG phys, ULONGLONG size, ULONGLONG flags)
{
    CHECK(size != 0u && (iova | phys | size) % CHUNK == 0u && iova + size <= 0x100000000ull);
    /* no table left; only for the pages that lie apart */
    if (phys - (uintptr_t)g_ram < (ULONGLONG)CHUNKS * CHUNK && one_in(g_no_map))
        return STATUS_INSUFFICIENT_RESOURCES;
    for (ULONGLONG at = 0; at < size; at += CHUNK) {
        CHECK(g_dart[(iova + at) / CHUNK] == NULL);
        g_dart[(iova + at) / CHUNK] = (PUCHAR)(uintptr_t)(phys + at);
        g_map_count++;
    }
    return STATUS_SUCCESS;
}
static VOID dart_unmap(APPLE_ISP_DIRECT_STATE *s, ULONGLONG iova, ULONGLONG size)
{
    for (ULONGLONG at = 0; at < size; at += CHUNK)
        if (g_dart[(iova + at) / CHUNK] != NULL) {
            g_dart[(iova + at) / CHUNK] = NULL;
            g_map_count--;
        }
}
static VOID dart_nop(APPLE_ISP_DIRECT_STATE *s) { }
static void dart_reach(ULONGLONG iova, ULONGLONG size)
{
    for (ULONGLONG p = iova / CHUNK; p <= (iova + size - 1u) / CHUNK; ++p)
        if (p >= RTL_NUMBER_OF(g_dart) || g_dart[p] == NULL)
            fail("the firmware reaches memory that is not mapped");
}
/* What the firmware reads or writes at once lies in one chunk, or in one run. */
static PUCHAR dart(ULONGLONG iova, ULONGLONG size)
{
    dart_reach(iova, size);
    for (ULONGLONG p = iova / CHUNK; p < (iova + size - 1u) / CHUNK; ++p)
        CHECK(g_dart[p + 1u] == g_dart[p] + CHUNK);
    return g_dart[iova / CHUNK] + iova % CHUNK;
}

/* -------------------------------------------------- registers of the ISP */

enum { BLK_PMGR = 1, BLK_MBOX, BLK_MBOX2, BLK_GPIO, BLK_COPROC, BLK_WDT };
#define BLOCK(b) ((PUCHAR)((uintptr_t)(b) << 28))
#define CPU_DOMAIN 0x4000u /* T8142_PS_ISP_CPU, compared below */
static ULONG g_pmgr[0x8000 / 4], g_gpio0;
static bool powered(void) { return g_pmgr[CPU_DOMAIN / 4u] == 0xffu; }
static void fw_power_lost(void);

/* On the machine this is an SError, and the end. */
static void power_check(void)
{
    if (!powered())
        fail("touches a register of the ISP while it has no power");
}
ULONG READ_REGISTER_ULONG(volatile ULONG *R)
{
    ULONG blk = (ULONG)((uintptr_t)R >> 28), off = (ULONG)((uintptr_t)R & 0xfffffffu);

    point();
    if (blk == BLK_PMGR)
        return g_pmgr[off / 4u];
    power_check();
    return blk == BLK_GPIO ? g_gpio0 : blk == BLK_COPROC ? ~0u : 0u;
}
VOID WRITE_REGISTER_ULONG(volatile ULONG *R, ULONG V)
{
    ULONG blk = (ULONG)((uintptr_t)R >> 28), off = (ULONG)((uintptr_t)R & 0xfffffffu);

    point();
    if (blk != BLK_PMGR) {
        power_check();
        if (blk == BLK_GPIO && off == 0u)
            g_gpio0 = V;
        return;
    }
    if (off == CPU_DOMAIN && (V & 0xfu) == 0u && powered())
        fw_power_lost();
    g_pmgr[off / 4u] = (V & 0xfu) | (V & 0xfu) << 4;
}
ULONGLONG READ_REGISTER_ULONG64(volatile ULONGLONG *R) { abort(); }
VOID WRITE_REGISTER_ULONG64(volatile ULONGLONG *R, ULONGLONG V) { abort(); }

/* ---------------------------------------------------------- the firmware */

#define RING_MESSAGES 8u
#define RING_SPACE 0x1000u
#define LIST_SPACE 0x1000u /* one list of returned buffers per T2H message */
enum { DEAD, NO_PICTURES };

/* What goes wrong.  Kept over a restart: a new firmware meets the same. */
static struct {
    unsigned after;     /* pictures of a start until it goes wrong; 0: never */
    int starts;         /* so many starts go wrong that way, -1: all */
    int kind;           /* it stops altogether, or only sends no pictures */
    int start_dies;     /* so many CH_START are never answered, -1: all */
    int bring_fails;    /* so many bring-ups fail, -1: all */
    unsigned first_ms;  /* until the first picture */
    /* CH_START: so many buffers it asks for, one every so many ms (0: 3 at
     * once), and after so many of them it dies (0: never). */
    unsigned asks, ask_ms, asks_until;
} g_fault;

static struct {
    bool alive, streaming, configured, off, broken;
    ULONGLONG ipc, log, lists, next;
    uint32_t cursor[NTASI_ISP_CHAN_ROLE_COUNT];
    ULONG op;           /* the command it works on, 0 for none */
    int wants;          /* SHAREDMALLOC requests to send */
    int asked;          /* and sent, not answered yet */
    ULONG asked_size[RING_MESSAGES];
    uint32_t answers;   /* the slot of the next answer */
    unsigned got;       /* buffers of this CH_START */
    ULONGLONG ask_at;   /* the next request not before this */
    struct ntasi_isp_buflist_entry has[64];
    unsigned count, pictures;
} fw;
static uint32_t g_sequence;
static struct ntasi_isp_frame_geometry g_geometry;
static ULONGLONG g_broke_at;
static bool g_polite; /* a living firmware must be told before it loses power */
static unsigned g_boots;

static void fw_power_lost(void)
{
    if (fw.alive && g_polite && !fw.off && !fw.broken)
        fail("cuts the power of a firmware that works");
    memset(&fw, 0, sizeof(fw));
}
static PUCHAR fw_slot(int role, uint32_t i)
{
    return dart(fw.ipc + (ULONGLONG)role * RING_SPACE + i * NTASI_ISP_IPC_MESSAGE_SIZE,
                NTASI_ISP_IPC_MESSAGE_SIZE);
}
static bool fw_send(int role, uint64_t a0, uint64_t a1, uint64_t a2)
{
    PUCHAR slot = fw_slot(role, fw.cursor[role]);
    struct ntasi_isp_message m;

    ntasi_isp_message_decode(slot, &m);
    if (!ntasi_isp_message_rx_done(m.arg[0]))
        return false;
    memset(&m, 0, sizeof(m));
    m.arg[0] = a0;
    m.arg[1] = a1;
    m.arg[2] = a2;
    ntasi_isp_message_encode_tail(slot, &m);
    ntasi_isp_message_encode_arg0(slot, a0);
    fw.cursor[role] = ntasi_isp_channel_next_cursor(fw.cursor[role], RING_MESSAGES);
    return true;
}
/* Give `n` buffers back.  False: the driver has not read the old messages. */
static bool fw_return(const unsigned *which, unsigned n, bool rendered)
{
    ULONGLONG iova = fw.lists + (ULONGLONG)fw.cursor[NTASI_ISP_CHAN_BUF_T2H] * LIST_SPACE;
    size_t len = (size_t)ntasi_isp_buflist_request_length(n);
    struct ntasi_isp_message m;
    PUCHAR list;

    ntasi_isp_message_decode(fw_slot(NTASI_ISP_CHAN_BUF_T2H, fw.cursor[NTASI_ISP_CHAN_BUF_T2H]), &m);
    if (!ntasi_isp_message_rx_done(m.arg[0]))
        return false;
    list = dart(iova, LIST_SPACE);
    memset(list, 0, LIST_SPACE);
    CHECK(len <= LIST_SPACE && ntasi_isp_buflist_write_header(list, len, n));
    for (unsigned i = 0; i < n; ++i)
        CHECK(ntasi_isp_buflist_write_entry(list, len, i, &fw.has[which[i]]));
    CHECK(fw_send(NTASI_ISP_CHAN_BUF_T2H, iova, len, rendered ? NTASI_ISP_BUFEXC_FLAG_RENDER : 0u));
    for (unsigned i = n; i-- > 0u; ) /* `which` goes up */
        fw.has[which[i]] = fw.has[--fw.count];
    return true;
}
static void fw_break(void)
{
    static const char last_words[] = "ASSERT\n";

    fw.broken = true;
    g_broke_at = g_now;
    if (g_fault.starts > 0)
        g_fault.starts--;
    if (g_fault.kind == DEAD) {
        memcpy(dart(fw.log, sizeof(last_words)), last_words, sizeof(last_words));
        (void)fw_send(NTASI_ISP_CHAN_TERMINAL, fw.log, sizeof(last_words) - 1u, 0u);
        fw.alive = false;
    }
}
static int by_index(const void *a, const void *b)
{
    return (int)*(const unsigned *)a - (int)*(const unsigned *)b;
}
static void fw_picture(void)
{
    static const ULONG pools[3] = { 0x0u, 0x2u, 0x9u }; /* meta, capture meta, picture */
    unsigned which[3];

    for (unsigned p = 0; p < 3u; ++p) {
        for (which[p] = 0; which[p] < fw.count && fw.has[which[p]].pool_type != pools[p]; ++which[p])
            ;
        if (which[p] == fw.count)
            return;
    }
    if (g_fault.after != 0u && g_fault.starts != 0 && fw.pictures == g_fault.after) {
        fw_break();
        return;
    }
    /* The number of the picture in its first and its last bytes. */
    ++g_sequence;
    memcpy(dart(fw.has[which[2]].iova[0], 4u), &g_sequence, 4u);
    memcpy(dart(fw.has[which[2]].iova[0] + g_geometry.total_size - 4u, 4u), &g_sequence, 4u);
    qsort(which, 3, sizeof(which[0]), by_index);
    if (!fw_return(which, 3u, true))
        return;
    fw.pictures++;
    fw.next = g_now + 333333u;
}
static void fw_take_buffers(void)
{
    PUCHAR slot = fw_slot(NTASI_ISP_CHAN_BUF_H2T, fw.cursor[NTASI_ISP_CHAN_BUF_H2T]);
    struct ntasi_isp_message m;
    uint64_t type = 0, n = 0;

    ntasi_isp_message_decode(slot, &m);
    if (m.arg[0] == 0u || (m.arg[0] & NTASI_ISP_IPC_FLAG_ACK) != 0u)
        return;
    CHECK(m.arg[2] == NTASI_ISP_BUFEXC_FLAG_COMMAND && fw.configured);
    CHECK(ntasi_isp_buflist_read_header(dart(m.arg[0], m.arg[1]), (size_t)m.arg[1], &type, &n));
    for (uint32_t i = 0; i < n; ++i) {
        struct ntasi_isp_buflist_entry e;
        CHECK(ntasi_isp_buflist_read_entry(dart(m.arg[0], m.arg[1]), (size_t)m.arg[1], i, &e));
        for (unsigned h = 0; h < fw.count; ++h)
            if (fw.has[h].iova[0] == e.iova[0])
                fail("gives the firmware a buffer it already has");
        CHECK(fw.count < RTL_NUMBER_OF(fw.has));
        fw.has[fw.count++] = e;
    }
    ntasi_isp_message_encode_arg0(slot, m.arg[0] | NTASI_ISP_IPC_FLAG_ACK);
    fw.cursor[NTASI_ISP_CHAN_BUF_H2T] =
        ntasi_isp_channel_next_cursor(fw.cursor[NTASI_ISP_CHAN_BUF_H2T], RING_MESSAGES);
}
static void fw_command(void)
{
    PUCHAR slot = fw_slot(NTASI_ISP_CHAN_IO, fw.cursor[NTASI_ISP_CHAN_IO]);
    struct ntasi_isp_message m;
    uint64_t word;

    ntasi_isp_message_decode(slot, &m);
    if (fw.op == 0u) {
        if (m.arg[0] == 0u || (m.arg[0] & NTASI_ISP_IPC_FLAG_ACK) != 0u)
            return;
        memcpy(&word, dart(m.arg[0], m.arg[1]), 8u);
        fw.op = ntasi_isp_cisp_opcode_get(word);
        fw.next = g_now + 2u * MS;
        switch (fw.op) {
        case NTASI_ISP_CMD_CH_CAMERA_CONFIG_SELECT:
            if (fw.count != 0u || fw.streaming)
                fail("configures a firmware that still has buffers");
            fw.configured = true;
            break;
        case NTASI_ISP_CMD_CH_START:
            CHECK(fw.configured && !fw.streaming);
            if (g_fault.start_dies != 0) {
                g_fault.start_dies -= g_fault.start_dies > 0;
                fw.broken = true;
                fw.alive = false;
                g_broke_at = g_now;
                return;
            }
            /* buffers of its own, answered while CH_START waits */
            fw.wants = g_fault.asks != 0u ? (int)g_fault.asks : 3;
            fw.got = 0u;
            fw.next = g_now + 60u * MS;
            break;
        case NTASI_ISP_CMD_CH_STOP:
            CHECK(fw.streaming);
            fw.streaming = false;
            break;
        case NTASI_ISP_CMD_POWER_DOWN:
            fw.off = true;
            g_gpio0 = NTASI_ISP_FW_MAGIC_ALIVE;
            break;
        }
    }
    if (g_now < fw.next || fw.wants + fw.asked != 0)
        return;
    if (fw.op == NTASI_ISP_CMD_CH_BUFFER_RETURN)
        for (unsigned all[RTL_NUMBER_OF(fw.has)]; fw.count != 0u; ) {
            for (unsigned i = 0; i < fw.count; ++i)
                all[i] = i;
            if (!fw_return(all, fw.count, false))
                return;
        }
    if (fw.op == NTASI_ISP_CMD_CH_START) {
        fw.streaming = true;
        fw.pictures = 0u;
        fw.next = g_now + g_fault.first_ms * MS;
    }
    fw.op = 0u;
    ntasi_isp_message_encode_arg0(slot, m.arg[0] | NTASI_ISP_IPC_FLAG_ACK);
    fw.cursor[NTASI_ISP_CHAN_IO] =
        ntasi_isp_channel_next_cursor(fw.cursor[NTASI_ISP_CHAN_IO], RING_MESSAGES);
}
static void fw_memory(void)
{
    struct ntasi_isp_message m;

    if (fw.asked != 0) {
        ntasi_isp_message_decode(fw_slot(NTASI_ISP_CHAN_SHAREDMALLOC, fw.answers), &m);
        if (!ntasi_isp_message_rx_done(m.arg[0]))
            return;
        m.arg[0] &= ~(uint64_t)NTASI_ISP_IPC_FLAG_MASK;
        CHECK(m.arg[0] != 0u);
        dart_reach(m.arg[0], fw.asked_size[fw.answers]);
        if (fw.log == 0u)
            fw.log = m.arg[0];
        else if (fw.lists == 0u)
            fw.lists = m.arg[0];
        fw.answers = ntasi_isp_channel_next_cursor(fw.answers, RING_MESSAGES);
        fw.asked--;
        if (fw.op == NTASI_ISP_CMD_CH_START && g_fault.asks != 0u) {
            fw.ask_at = g_now + g_fault.ask_ms * MS;
            if (++fw.got == g_fault.asks_until) {
                fw.broken = true;
                fw.alive = false;
                g_broke_at = g_now;
                return;
            }
        }
    }
    if (fw.wants != 0 && fw.asked == 0 && g_now >= fw.ask_at) {
        /* some more than 1 MiB: those the driver itself does not map */
        ULONG size = fw.log == 0u ? 0x8000u : fw.lists == 0u ? NTASI_ISP_SM_BT_SURFACE_SIZE :
                     fw.wants % 3 == 0 ? 0x10a000u : 0x10000u;

        fw.asked_size[fw.cursor[NTASI_ISP_CHAN_SHAREDMALLOC]] = size;
        if (fw_send(NTASI_ISP_CHAN_SHAREDMALLOC, 0u, size,
                    fw.log == 0u ? NTASI_ISP_SM_SURFACE_TYPE_LOG : NTASI_ISP_SM_SURFACE_TYPE_MISC)) {
            fw.wants--;
            fw.asked++;
        }
    }
}
static void fw_run(void)
{
    if (!fw.alive || fw.off)
        return;
    fw_memory();
    if (fw.lists == 0u)
        return;
    fw_take_buffers();
    fw_command();
    if (fw.alive && fw.streaming && fw.op == 0u && !fw.broken && g_now >= fw.next)
        fw_picture();
}
/* -------------------------------------------- the rest of the driver, cut */

static VOID T8142DartDeactivateAndFree(APPLE_ISP_DIRECT_STATE *s) { }
/* The neural engine's part of the firmware's endpoint: a command, like there. */
VOID AppleIspAneUnset(PNTASI_ISP_DEVICE d)
{
    if (d->Direct.AneSet) {
        size_t n = ntasi_isp_cmd_ch_buffer_recycle_start(d->CommandBlock, 0x1000u, 0u);
        d->Direct.AneSet = FALSE;
        (VOID)AppleIspDirectCommandSend(d, (ULONG)n, 0u);
    }
}
VOID AppleIspAneDetach(PNTASI_ISP_DEVICE d) { d->Direct.AneSet = d->Direct.AneAttached = FALSE; }
VOID AppleIspAneAttach(PNTASI_ISP_DEVICE d) { }
static const KSFILTER_DESCRIPTOR g_DeskViewFilterDescriptor;
static BOOLEAN AppleIspModeFromFormat(const KSDATAFORMAT *f, ULONG *mode) { *mode = (ULONG)f->Mode; return TRUE; }
static BOOLEAN AppleIspFormatIsRgb32(const KSDATAFORMAT *f) { return f->Rgb32; }
static BOOLEAN AppleIspFormatIsFast(const KSDATAFORMAT *f) { return f->Fast; }

/* The other two kinds of ISP are not under test. */
#define OTHER_V(n) VOID n(PNTASI_ISP_DEVICE d) { abort(); }
#define OTHER_S(n, ...) NTSTATUS n(PNTASI_ISP_DEVICE d, ##__VA_ARGS__) { abort(); }
OTHER_V(AppleIspT8152StreamHalt) OTHER_V(AppleIspT8152Teardown) OTHER_V(AppleIspT8152ServiceChannels)
OTHER_V(AppleIspT8152WdtKick) OTHER_V(AppleIspT8152StreamRelease)
OTHER_S(AppleIspT8152Bring) OTHER_S(AppleIspT8152StreamStart)
OTHER_S(AppleIspT8152ConfigureCapture, ULONG m)
OTHER_S(AppleIspT8152StreamAllocate, const struct ntasi_isp_frame_geometry *g)
OTHER_S(AppleIspT8152StreamSubmit, BOOLEAN p)
VOID AppleIspT8152LogTagHex(PNTASI_ISP_DEVICE d, const CHAR *t, ULONGLONG v) { abort(); }
OTHER_S(AppleIspBring) OTHER_V(AppleIspShutdownFirmware) OTHER_V(AppleIspReleaseSurfaces)
OTHER_V(AppleIspDartRelease) OTHER_V(AppleIspPowerDown) OTHER_V(AppleIspServiceChannels)
OTHER_S(AppleIspConfigureCapture, ULONG m) OTHER_S(AppleIspCommandSend, ULONG i, ULONG o)
OTHER_S(AppleIspSurfaceCreate, ULONGLONG n, PNTASI_ISP_SURFACE s)
VOID AppleIspSurfaceDestroy(PNTASI_ISP_DEVICE d, PNTASI_ISP_SURFACE s) { abort(); }
VOID AppleIspRingDoorbell(PNTASI_ISP_DEVICE d, const struct ntasi_isp_channel *c) { abort(); }
VOID AppleIspReadMessage(PNTASI_ISP_DEVICE d, const struct ntasi_isp_channel *c, ULONG i, struct ntasi_isp_message *m) { abort(); }
VOID AppleIspWriteMessage(PNTASI_ISP_DEVICE d, const struct ntasi_isp_channel *c, ULONG i, const struct ntasi_isp_message *m) { abort(); }
const NTASI_ISP_DIRECT_BACKEND g_AppleIspBackendT6030, g_AppleIspBackendT6034, g_AppleIspBackendT6031;
#include "stream_loss.inc"
C_ASSERT(CPU_DOMAIN == T8142_PS_ISP_CPU);

/* ------------------------------------- the backend, as far as it is faked */

/* What the bring-up of the T8142 leaves behind, without the machine. */
static NTSTATUS Bring(PNTASI_ISP_DEVICE d)
{
    APPLE_ISP_DIRECT_STATE *s = &d->Direct;
    bool fails = g_fault.bring_fails != 0, early = fails && rnd() % 2u != 0u;

    g_fault.bring_fails -= g_fault.bring_fails > 0;
    if (s->PmgrSysUp || s->PmgrSubUp || d->IpcSurface.Mapped)
        fail("starts a firmware on top of the old one");
    AppleIspDelayMs(20);
    if (early) {
        AppleIspRecordFailure(d, STATUS_IO_TIMEOUT);
        return STATUS_IO_TIMEOUT;
    }
    CHECK(ntasi_isp_iova_init(&d->Iova, 0x1800000ull, 0xe0000000ull) == NTASI_ISP_IOVA_OK);
    CHECK(NT_SUCCESS(AppleIspDirectPmgrSet("test", s->Pmgr, T8142_PS_ISP_SYS, NTASI_ISP_PMGR_PS_ACTIVE)));
    s->PmgrSysUp = TRUE;
    CHECK(NT_SUCCESS(AppleIspDirectSurfaceCreate(d, 0x20000u, &d->IpcSurface)));
    CHECK(NT_SUCCESS(AppleIspDirectSurfaceCreate(d, 0x4000u, &d->DataSurface)));
    CHECK(NT_SUCCESS(AppleIspDirectSubDomainsUp(d, "test", s->Pmgr, g_T8142SubDomains,
                                               RTL_NUMBER_OF(g_T8142SubDomains))));
    d->Layout.cmd_space = 0x8000u;
    d->CommandBlock = (PUCHAR)d->IpcSurface.Virtual + 0x10000u;
    d->CommandIova = d->IpcSurface.Iova + 0x10000u;
    d->Channels.count = NTASI_ISP_CHAN_ROLE_COUNT;
    for (ULONG r = 0; r < NTASI_ISP_CHAN_ROLE_COUNT; ++r) {
        struct ntasi_isp_channel *c = &d->Channels.channels[r];
        memset(c, 0, sizeof(*c));
        c->num = RING_MESSAGES;
        c->doorbell = 1u << r;
        c->offset = r * RING_SPACE;
        c->iova = d->IpcSurface.Iova + c->offset;
        c->role = (enum ntasi_isp_chan_role)r;
        d->Channels.role_index[r] = r;
        if (r == NTASI_ISP_CHAN_TERMINAL || r == NTASI_ISP_CHAN_BUF_T2H || r == NTASI_ISP_CHAN_SHAREDMALLOC)
            for (ULONG i = 0; i < RING_MESSAGES; ++i)
                ((PUCHAR)d->IpcSurface.Virtual)[c->offset + i * NTASI_ISP_IPC_MESSAGE_SIZE] = 1u;
    }
    if (fails) {
        AppleIspRecordFailure(d, STATUS_IO_TIMEOUT);
        return STATUS_IO_TIMEOUT;
    }
    s->CoprocStarted = TRUE;
    CHECK(powered());
    memset(&fw, 0, sizeof(fw));
    fw.alive = true;
    fw.ipc = d->IpcSurface.Iova;
    fw.wants = 2;
    g_boots++;
    for (ULONG i = 0; i < 300u; ++i) {
        AppleIspDirectServiceChannels(d);
        AppleIspDelayMs(1);
    }
    CHECK(fw.lists != 0u);
    if (!s->AneFailed)
        s->AneAttached = s->AneSet = TRUE;
    AppleIspAdvancePhase(d, NtasiIspPhaseSensorIdentified);
    return STATUS_SUCCESS;
}
static NTSTATUS ConfigureCapture(PNTASI_ISP_DEVICE Device, ULONG ModeIndex)
{
    NTSTATUS st;

#include "cold_restart.inc"
    CHECK(ntasi_isp_mode_geometry(ModeIndex, &g_geometry));
    memset(Device->CommandBlock, 0, 0x10u);
    AppleIspPut64(Device->CommandBlock, ntasi_isp_cisp_opcode(NTASI_ISP_CMD_CH_CAMERA_CONFIG_SELECT));
    st = AppleIspDirectCommandSend(Device, 0x10u, 0u);
    if (NT_SUCCESS(st))
        AppleIspAdvancePhase(Device, NtasiIspPhaseConfigSelected);
    return st;
}
const NTASI_ISP_DIRECT_BACKEND g_AppleIspBackendT6050 = {0};
const NTASI_ISP_DIRECT_BACKEND g_AppleIspBackendT8142 = {
    .Name = "test", .FwIovaMask = 0xfffffffffull, .MetaPoolType = 0x0u, .CapMetaPoolType = 0x2u,
    .RenderedPoolType = 0x9u, .MetaStride = 0x8000u, .CapMetaBuffers = 8u, .CapMetaStride = 0x4000u,
    .HasCapMeta = TRUE, .DeferFramesUntilStart = TRUE, .HasFastRate = TRUE, .FwIdleMs = 5000u,
    .WdtKick = AppleIspT8142WdtKick, .DartMapRange = dart_map, .DartUnmapRange = dart_unmap,
    .DartFlushSid0 = dart_nop, .DartCaptureErrors = dart_nop,
    .Bring = Bring, .Teardown = AppleIspT8142Teardown, .ConfigureCapture = ConfigureCapture,
};

/* ----------------------------------------------- the stream classes and the program */

struct pin { struct _KSPIN ks; bool open; };
static struct pin *g_pin;
static struct _KSDEVICE g_ks_device;
static KSFILTER_DESCRIPTOR g_descriptor;
static struct { const KSFILTER_DESCRIPTOR *Descriptor; } g_filter = { &g_descriptor };
static KEVENT g_work;
static bool g_worker_busy, g_worker_stop, g_reading;
static struct { KSSTREAM_HEADER h; KS_FRAME_INFO i; } g_header;
static struct { PKSSTREAM_HEADER StreamHeader; KSOFFSET OffsetOut; } g_leading;
static uint32_t g_last_sequence;
static ULONGLONG g_last_picture;
static unsigned g_delivered;

PKSDEVICE KsPinGetDevice(PKSPIN Pin) { return Pin->Device; }
PKSFILTER KsPinGetParentFilter(PKSPIN Pin) { return Pin->Filter; }
VOID KsPinAcquireProcessingMutex(PKSPIN Pin) { (void)KeWaitForSingleObject(&Pin->ProcessingMutex, 0, 0, 0, NULL); }
VOID KsPinReleaseProcessingMutex(PKSPIN Pin) { KeReleaseMutex(&Pin->ProcessingMutex, FALSE); }
VOID KsPinAttemptProcessing(PKSPIN Pin, BOOLEAN Asynchronous)
{
    point();
    if (!((struct pin *)Pin)->open) /* the sanitizer says it for freed memory */
        fail("pokes a pin that is closed");
    CHECK(Asynchronous);
    KeSetEvent(&g_work, 0, FALSE);
}
NTSTATUS KsPinGetReferenceClockInterface(PKSPIN Pin, PVOID *Interface) { *Interface = NULL; return STATUS_NOT_FOUND; }
PKSSTREAM_POINTER KsPinGetLeadingEdgeStreamPointer(PKSPIN Pin, KSSTREAM_POINTER_STATE State)
{
    point();
    if (!g_reading)
        return NULL;
    g_header.h.Size = sizeof(g_header);
    g_leading.StreamHeader = &g_header.h;
    return (PKSSTREAM_POINTER)&g_leading;
}
VOID KsStreamPointerUnlock(PKSSTREAM_POINTER P, BOOLEAN Eject) { fail("throws a picture away"); }
VOID KsStreamPointerAdvanceOffsetsAndUnlock(PKSSTREAM_POINTER P, ULONG In, ULONG Out, BOOLEAN Eject)
{
    uint32_t first, last;

    memcpy(&first, g_leading.OffsetOut.Data, 4u);
    memcpy(&last, g_leading.OffsetOut.Data + Out - 4u, 4u);
    if (Out != g_geometry.total_size || first != last || (LONG)(first - g_last_sequence) <= 0)
        fail("a picture that is torn, old or empty");
    g_last_sequence = first;
    g_last_picture = g_now;
    g_delivered++;
    point();
}
static VOID worker(PVOID Context)
{
    for (;;) {
        (void)KeWaitForSingleObject(&g_work, 0, 0, 0, NULL);
        if (g_worker_stop)
            break;
        g_worker_busy = true;
        if (g_pin != NULL) {
            PKSPIN pin = &g_pin->ks;
            KsPinAcquireProcessingMutex(pin);
            if (pin->State >= KSSTATE_PAUSE && g_reading)
                CHECK(AppleIspPinProcess(pin) == STATUS_PENDING);
            KsPinReleaseProcessingMutex(pin);
        }
        g_worker_busy = false;
    }
    thread_end();
}

static const KSDATAFORMAT g_format = { .Mode = 8 }; /* 640x480 */
static ULONGLONG g_slowest_close;

static void pin_new(void)
{
    CHECK(g_pin == NULL);
    g_pin = calloc(1, sizeof(*g_pin));
    CHECK(g_pin != NULL);
    g_pin->open = true;
    g_pin->ks.ConnectionFormat = &g_format;
    g_pin->ks.Device = &g_ks_device;
    g_pin->ks.Filter = (PKSFILTER)&g_filter;
    KeInitializeMutex(&g_pin->ks.ProcessingMutex, 0);
}
static NTSTATUS pin_go(KSSTATE to)
{
    while (g_pin->ks.State != to) {
        KSSTATE from = g_pin->ks.State, next = to > from ? from + 1 : from - 1;
        NTSTATUS st = AppleIspPinSetDeviceState(&g_pin->ks, next, from);

        CHECK(g_threads[g_me].held_count == 0);
        if (!NT_SUCCESS(st) && next > from)
            return st;
        g_pin->ks.State = next;
    }
    return STATUS_SUCCESS;
}
static NTSTATUS open_camera(void)
{
    NTSTATUS st;

    pin_new();
    st = pin_go(KSSTATE_RUN);
    if (NT_SUCCESS(st))
        KeSetEvent(&g_work, 0, FALSE);
    return st;
}
/* Returns how long it took, in ms. */
static unsigned close_camera(void)
{
    struct pin *old = g_pin;
    ULONGLONG start = g_now;

    (void)pin_go(KSSTATE_STOP);
    CHECK(g_dev->CapturePin == NULL && !g_dev->Streaming && !g_dev->PollActive && !g_dev->Direct.StreamLost);
    CHECK(!g_dev->SurfacesAllocated);
    g_pin = NULL;
    while (g_worker_busy)
        sleep_ms(1);
    old->open = false;
    free(old);
    if (g_now - start > g_slowest_close)
        g_slowest_close = g_now - start;
    return (unsigned)((g_now - start) / MS);
}

/* ------------------------------------------------------------- what happens */

static void begin(const char *name, unsigned seed, unsigned preempt)
{
    static NTASI_ISP_DEVICE device;

    g_case = name;
    g_seed = seed;
    g_rng = seed * 7919u + 1u;
    g_preempt = preempt;
    memset(&g_fault, 0, sizeof(g_fault));
    g_fault.first_ms = 100u;
    g_polite = true;
    g_reading = true;
    g_worker_stop = false;
    g_boots = g_delivered = g_runs = 0u;
    g_no_pages = g_no_view = g_bad_pages = g_no_map = 0u;
    g_dev = &device;
    memset(g_dev, 0, sizeof(*g_dev));
    g_ks_device.Context = g_dev;
    g_dev->Backend = &g_AppleIspBackendT8142;
    g_dev->Direct.Pmgr = BLOCK(BLK_PMGR);
    g_dev->Direct.Mbox = BLOCK(BLK_MBOX);
    g_dev->Direct.Mbox2 = BLOCK(BLK_MBOX2);
    g_dev->Direct.Gpio = BLOCK(BLK_GPIO);
    g_dev->Direct.Coproc = BLOCK(BLK_COPROC);
    g_dev->Direct.Wdt = BLOCK(BLK_WDT);
    KeInitializeMutex(&g_dev->RestartLock, 0);
    KeInitializeMutex(&g_dev->CommandLock, 0);
    KeInitializeMutex(&g_dev->Direct.AneLock, 0);
    KeInitializeEvent(&g_work, SynchronizationEvent, FALSE);
    CHECK(ntasi_isp_mode_geometry((ULONG)g_format.Mode, &g_geometry));
    g_leading.OffsetOut.Data = malloc(g_geometry.total_size);
    g_leading.OffsetOut.Remaining = g_geometry.total_size;
    g_limit = g_now + 1200000u * MS;
    g_threads[0].alive = true;
    (void)thread_new(worker, NULL);
    CHECK(NT_SUCCESS(AppleIspStartRuntime(g_dev)));
}
static void power_off(void)
{
    AppleIspTeardownRuntime(g_dev);
    CHECK(!powered() && !g_dev->PollActive && g_dev->ServiceThread == NULL);
    CHECK(g_surfaces == 0 && g_map_count == 0);
    CHECK(g_dev->RestartLock.Depth == 0 && g_dev->CommandLock.Depth == 0);
}
static void end(void)
{
    power_off();
    CHECK(g_dev->Telemetry.ReturnsUnmatched == 0u && g_dev->Telemetry.ShortKsBuffers == 0u);
    g_worker_stop = true;
    KeSetEvent(&g_work, 0, FALSE);
    while (g_threads[1].alive || g_threads[2].alive || g_threads[3].alive || g_threads[4].alive)
        sleep_ms(1);
    free(g_leading.OffsetOut.Data);
    g_timer = NULL;
}
static unsigned pictures_in(unsigned ms)
{
    unsigned before = g_delivered;

    sleep_ms(ms);
    return g_delivered - before;
}
static void works(void)
{
    CHECK(pictures_in(2000u) >= 50u);
}
/* One that answers but sends no pictures, and the driver does not know yet. */
static bool ill(void) { return fw.alive && fw.broken; }
/* After a start; an ill one is found by the stream that was started. */
static void works_soon(bool was_ill)
{
    sleep_ms(was_ill ? 7000u : 500u);
    works();
}
/* The camera can be used as if nothing had happened. */
static void again(void)
{
    ULONG lost = g_dev->Telemetry.StreamsLost;
    bool was_ill = ill();

    memset(&g_fault, 0, sizeof(g_fault));
    g_fault.first_ms = 100u;
    CHECK(NT_SUCCESS(open_camera()));
    works_soon(was_ill);
    CHECK(g_dev->Telemetry.StreamsLost <= lost + was_ill);
    CHECK(close_camera() < 300u);
}
static void wait_broken(void)
{
    ULONGLONG until = g_now + 20000u * MS;

    g_broke_at = 0u;
    while (g_broke_at == 0u) {
        CHECK(g_now < until);
        sleep_ms(1);
    }
}

static void healthy(unsigned seed, unsigned preempt)
{
    begin("a healthy camera", seed, preempt);
    CHECK(NT_SUCCESS(open_camera()));
    sleep_ms(500u);
    CHECK(pictures_in(10000u) >= 280u);
    /* The program does not read for a while. */
    g_reading = false;
    sleep_ms(8000u + rnd() % 100u);
    g_reading = true;
    works();
    /* The machine sleeps, not in the middle of a message; the clock goes on. */
    while (g_dev->CommandLock.Depth != 0)
        sleep_ms(1);
    g_now += 60000u * MS;
    works();
    /* Pause and go on. */
    CHECK(NT_SUCCESS(pin_go(KSSTATE_PAUSE)));
    CHECK(pictures_in(6000u) <= NTASI_ISP_FRAME_BUFFERS); /* those that were ready */
    CHECK(NT_SUCCESS(pin_go(KSSTATE_RUN)));
    sleep_ms(500u);
    works();
    CHECK(close_camera() < 300u);
    again();
    CHECK(g_boots == 1u);
    /* Nobody uses it: off, and on again. */
    sleep_ms(6000u);
    CHECK(!powered());
    again();
    CHECK(g_boots == 2u);
    /* A first picture that takes its time. */
    g_fault.first_ms = 4500u;
    CHECK(NT_SUCCESS(open_camera()));
    sleep_ms(5500u);
    works();
    CHECK(close_camera() < 300u);
    CHECK(g_boots == 2u);
    CHECK(g_dev->Telemetry.StreamsLost == 0u && g_dev->Telemetry.StreamsRestarted == 0u);
    CHECK(g_dev->Telemetry.CommandTimeouts == 0u && !g_dev->Direct.AneFailed);
    end();
}
/* Memory in one run is slow to find, and not needed for a stream. */
static void no_long_runs(unsigned seed, unsigned preempt)
{
    unsigned runs;

    begin("a stream without memory in one run", seed, preempt);
    CHECK(NT_SUCCESS(open_camera()));
    CHECK(close_camera() < 300u);
    runs = g_runs;
    again();
    CHECK(g_runs == runs);
    CHECK(g_runs == g_boots * 2u); /* the mailbox and the data of the firmware */
    for (ULONG i = 0; i < g_dev->SharedSurfaceCount; ++i) {
        const NTASI_ISP_SURFACE *sf = &g_dev->SharedSurface[i];
        ULONGLONG *phys, size;
        ULONG pages;

        CHECK(sf->Pages != NULL && (sf->Virtual != NULL) == (sf->Size <= 0x100000u));
        for (ULONGLONG at = 0; sf->Virtual != NULL && at < sf->Size; at += CHUNK) {
            /* the driver and the firmware see the same byte */
            ((PUCHAR)sf->Virtual)[at + 5u] ^= 0x5au;
            CHECK(((PUCHAR)sf->Virtual)[at + 5u] == dart(sf->Iova + at, CHUNK)[5]);
            ((PUCHAR)sf->Virtual)[at + 5u] ^= 0x5au;
        }
        /* and so does the neural engine */
        g_dev->Direct.SharedId[i] = 100u + i;
        CHECK(NT_SUCCESS(AppleIspAneGetSurface(g_dev, 100u + i, &phys, &pages, &size)));
        CHECK(size == sf->Size && pages == size / CHUNK);
        for (ULONG p = 0; p < pages; ++p)
            CHECK((PUCHAR)(uintptr_t)phys[p] == g_dart[sf->Iova / CHUNK + p]);
        ExFreePoolWithTag(phys, APPLE_ANE_PEER_POOL_TAG);
    }
    end();
}
/* No such pages, no addresses for them, others than asked for, or the DART does
 * not take them: one run each, the old way. */
static void short_of_pages(unsigned seed, unsigned preempt)
{
    begin("a machine that is short of memory", seed, preempt);
    g_no_pages = rnd() % 4u;
    g_no_view = rnd() % 4u;
    g_bad_pages = rnd() % 4u;
    g_no_map = 2u + rnd() % 9u;
    again();
    again();
    CHECK(g_runs > g_boots * 2u);
    CHECK(g_dev->Telemetry.StreamsLost == 0u && g_dev->Telemetry.CommandTimeouts == 0u);
    end();
}
/* CH_START takes as long as the firmware needs for its buffers. */
static void slow_start(unsigned seed, unsigned preempt)
{
    ULONGLONG start;

    begin("a start that takes its time", seed, preempt);
    g_fault.asks = 30u + rnd() % 40u;
    g_fault.ask_ms = 120u + rnd() % 60u; /* 3.6 s to 12.6 s */
    start = g_now;
    CHECK(NT_SUCCESS(open_camera()));
    CHECK(g_now - start > 3500u * MS);
    works_soon(false);
    CHECK(g_dev->Telemetry.CommandTimeouts == 0u && !g_dev->Direct.AneFailed && g_boots == 1u);
    CHECK(close_camera() < 300u);

    /* It dies half-way: 3 s after its last buffer that is over. */
    g_fault.asks_until = 1u + rnd() % 20u;
    g_broke_at = 0u;
    CHECK(!NT_SUCCESS(open_camera()));
    CHECK(g_broke_at != 0u && g_now - g_broke_at > 2900u * MS && g_now - g_broke_at < 3500u * MS);
    CHECK(g_dev->Telemetry.CommandTimeouts == 1u);
    (void)close_camera();

    /* It asks for ever. */
    g_fault.asks_until = 0u;
    g_fault.asks = 100000u;
    g_fault.ask_ms = 400u;
    g_polite = false; /* it is alive, but it does not listen */
    start = g_now;
    CHECK(!NT_SUCCESS(open_camera()));
    CHECK(g_now - start > 14000u * MS && g_now - start < 17000u * MS);
    CHECK(g_dev->Telemetry.CommandTimeouts == 1u); /* counted per firmware */
    (void)close_camera();
    again();
    end();
}
static void one_loss(unsigned seed, unsigned preempt)
{
    ULONGLONG gap;

    begin("a firmware that stops once", seed, preempt);
    g_fault.kind = rnd() % 2u != 0u ? DEAD : NO_PICTURES;
    g_fault.after = 1u + rnd() % 60u;
    g_fault.starts = 1;
    CHECK(NT_SUCCESS(open_camera()));
    wait_broken();
    if (rnd() % 3u == 0u) { /* the program did not read when it happened */
        g_reading = false;
        sleep_ms(rnd() % 4000u);
        g_reading = true;
        g_broke_at = g_now;
    }
    while (g_last_picture < g_broke_at + 200u * MS && g_now < g_broke_at + 10000u * MS)
        sleep_ms(1);
    gap = (g_now - g_broke_at) / MS;
    CHECK(gap < 4000u);
    works();
    CHECK(g_dev->Telemetry.StreamsLost == 1u && g_dev->Telemetry.StreamsRestarted == 1u);
    CHECK(!g_dev->Direct.AneFailed && g_boots == 2u);
    CHECK(close_camera() < 300u);
    again();
    CHECK(g_boots == 2u);
    end();
}
static void for_good(unsigned seed, unsigned preempt)
{
    begin("a camera that is broken for good", seed, preempt);
    g_fault.kind = rnd() % 2u != 0u ? DEAD : NO_PICTURES;
    g_fault.after = 1u + rnd() % 40u;
    g_fault.starts = -1;
    CHECK(NT_SUCCESS(open_camera()));
    sleep_ms(60000u);
    CHECK(g_dev->Telemetry.StreamsRestarted == 3u && g_dev->Telemetry.StreamsLost == 4u && g_boots == 4u);
    CHECK(g_dev->Direct.AneFailed);
    CHECK(pictures_in(5000u) == 0u && g_boots == 4u);
    CHECK(close_camera() < 300u);
    again();
    /* And a new stream may restart again. */
    g_fault.after = 5u;
    g_fault.starts = 1;
    CHECK(NT_SUCCESS(open_camera()));
    sleep_ms(6000u);
    works();
    CHECK(close_camera() < 300u);
    end();
}
static void far_apart(unsigned seed, unsigned preempt)
{
    begin("a loss now and then", seed, preempt);
    g_fault.after = 2200u; /* 73 s */
    g_fault.starts = 5;
    CHECK(NT_SUCCESS(open_camera()));
    sleep_ms(5u * 80000u);
    CHECK(g_dev->Telemetry.StreamsLost == 5u && g_dev->Telemetry.StreamsRestarted == 5u);
    works();
    CHECK(close_camera() < 300u);
    end();
}
static void restart_fails(unsigned seed, unsigned preempt)
{
    unsigned times = 1u + rnd() % 4u; /* 3 is the limit */
    bool in_start = rnd() % 2u != 0u;

    begin("a restart that fails", seed, preempt);
    g_fault.after = 1u + rnd() % 30u;
    g_fault.starts = 1;
    CHECK(NT_SUCCESS(open_camera()));
    wait_broken();
    if (in_start)
        g_fault.start_dies = (int)times;
    else
        g_fault.bring_fails = (int)times;
    sleep_ms(30000u);
    CHECK(g_dev->Telemetry.StreamsLost == 1u);
    if (times < 3u) {
        CHECK(g_dev->Telemetry.StreamsRestarted == 1u);
        works();
        CHECK(close_camera() < 300u);
    } else {
        CHECK(g_dev->Telemetry.StreamsRestarted == 0u && !g_dev->PollActive);
        CHECK(pictures_in(5000u) == 0u);
        CHECK(close_camera() < 300u);
    }
    again();
    end();
}
/* The program does something else at any moment around the restart. */
static void meanwhile(unsigned seed, unsigned preempt)
{
    unsigned what, took;
    bool was_ill;

    begin("a program that does not wait for the restart", seed, preempt);
    what = rnd() % 4u;
    g_fault.kind = rnd() % 3u != 0u ? DEAD : NO_PICTURES;
    g_fault.after = 1u + rnd() % 10u;
    g_fault.starts = 1 + (int)(rnd() % 3u);
    CHECK(NT_SUCCESS(open_camera()));
    wait_broken();
    if (rnd() % 3u == 0u)
        g_fault.start_dies = 1;
    else if (rnd() % 3u == 0u)
        g_fault.bring_fails = 1 + (int)(rnd() % 3u);
    sleep_100ns((rnd() % 9000u) * MS / (1u + rnd() % 4u));
    if (what == 0u) { /* pause, and on */
        (void)pin_go(KSSTATE_PAUSE);
        CHECK(!g_dev->PollActive && !g_dev->Streaming);
        sleep_ms(rnd() % 3000u);
        g_fault.after = 0u;
        g_fault.start_dies = g_fault.bring_fails = 0;
        was_ill = ill();
        CHECK(NT_SUCCESS(pin_go(KSSTATE_RUN)));
        works_soon(was_ill);
    } else if (what == 1u) { /* the machine takes the device away */
        power_off();
        sleep_ms(rnd() % 3000u);
        g_fault.after = 0u;
        g_fault.start_dies = g_fault.bring_fails = 0;
        CHECK(NT_SUCCESS(AppleIspStartRuntime(g_dev)));
        sleep_ms(rnd() % 7000u);
    }
    took = close_camera();
    /* One command that nobody answers takes 3 s, a start of the firmware less
     * than one, and a close waits for at most one of each. */
    CHECK(took < 4500u);
    sleep_ms(rnd() % 7000u);
    again();
    end();
}

/* Pictures flow, and the camera is closed or its power taken away. */
static void any_moment(unsigned seed, unsigned preempt)
{
    begin("a camera that is stopped at any moment", seed, preempt);
    for (unsigned i = 0; i < 6u; ++i) {
        CHECK(NT_SUCCESS(open_camera()));
        sleep_100ns(200u * MS + rnd() * 100u); /* up to 0.9 s, in steps of 10 us */
        while (rnd() % 8u != 0u)
            pass();
        if (i % 2u != 0u) {
            power_off();
            CHECK(NT_SUCCESS(AppleIspStartRuntime(g_dev)));
        }
        CHECK(close_camera() < 300u);
    }
    again();
    CHECK(g_dev->Telemetry.StreamsLost == 0u && g_dev->Telemetry.CommandTimeouts == 0u);
    end();
}

/* The power goes and comes in one thread, the program opens and closes in another. */
static bool g_power_done;
static VOID power_thread(PVOID Context)
{
    for (unsigned i = 0; i < 4u; ++i) {
        sleep_100ns((rnd() % 1500u) * MS + rnd() % 10000u);
        AppleIspTeardownRuntime(g_dev);
        CHECK(!powered());
        sleep_ms(rnd() % 400u);
        CHECK(!powered() && !g_dev->PollActive);
        CHECK(NT_SUCCESS(AppleIspStartRuntime(g_dev)));
    }
    g_power_done = true;
    thread_end();
}
static void two_at_once(unsigned seed, unsigned preempt)
{
    begin("power that goes while a program opens the camera", seed, preempt);
    g_power_done = false;
    (void)thread_new(power_thread, NULL);
    while (!g_power_done) {
        (void)open_camera(); /* may fail */
        sleep_ms(rnd() % 400u);
        CHECK(close_camera() < 4500u);
    }
    again();
    end();
}

/* StreamLossTests [FIRST LAST]: the seeds to run. */
int main(int argc, char **argv)
{
    static void (*const cases[])(unsigned, unsigned) = {
        healthy, no_long_runs, short_of_pages, slow_start, one_loss, for_good, restart_fails, meanwhile, any_moment,
        two_at_once,
    };
    static const unsigned often[] = { 0u, 200u, 20u, 5u };
    unsigned first = argc > 2 ? (unsigned)atoi(argv[1]) : 1u;
    unsigned last = argc > 2 ? (unsigned)atoi(argv[2]) : 20u;
    unsigned runs = 1u;

    pthread_cond_init(&g_threads[0].turn, NULL);
    ram_init();
    far_apart(first, often[first % RTL_NUMBER_OF(often)]);
    for (unsigned seed = first; seed <= last; ++seed)
        for (unsigned c = 0; c < RTL_NUMBER_OF(cases); ++c) {
            if (cases[c] == healthy && seed % 5u != 0u)
                continue;
            cases[c](seed, often[seed % RTL_NUMBER_OF(often)]);
            runs++;
        }
    printf("AppleIsp stream loss: seeds %u to %u, %u runs passed, slowest close %u ms\n",
           first, last, runs, (unsigned)(g_slowest_close / MS));
    return 0;
}
