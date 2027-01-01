/* SPDX-License-Identifier: MIT */
/* F5, F6, F11 on the real job core (FAILURE-MODES.md): which job whose first command
 * never ran may go to another VM, and what that VM can do with it. The boot,
 * firmware and VM models are the first-compute suite's. That model's expected
 * bytes are older than the driver, so every run counts violations; what the
 * next VM gets is compared with a control: the same work on a job of its own. */
#define AGXW_G17_COLD_ENTRY first_compute_main
#include "../agx-wddm-g17-first-compute/e2e.c"

struct outcome {
    int32_t submitted;
    int served, violations, filled, installs, lost;
    uint32_t compute, render, fence;
};

static int filled(void)
{
    uint32_t v;
    for (uint32_t i = 0; i < PAGE; i += 4) {
        memcpy(&v, fill_cpu + i, 4);
        if (v != 0x11223344u)
            return 0;
    }
    return 1;
}

/* A compute, then a render, in the VM the job is bound to. */
static void work(uint8_t *cmd, uint32_t n, struct outcome *o)
{
    static uint8_t render[CMD_MAX];
    uint32_t rn;
    memset(o, 0, sizeof(*o));
    memset(fill_cpu, 0, PAGE);
    jm.compute_base = STREAM_VA, jm.compute_end = STREAM_VA + 48u;
    o->submitted = km_submit(cmd, n, 2);
    o->served = km_run(20000);
    o->filled = filled();
    o->installs = jm.compute_doorbells;
    rn = render_cmd(render, 0);
    jm.tib = 0u, jm.no_refill = 0;
    o->submitted |= km_submit(render, rn, 3);
    o->served |= km_run(400000);
    o->violations = m.violations;
    o->lost = kb.lost;
    o->compute = job->compute_generation, o->render = job->generation;
    o->fence = kb.nreported != 0u ? kb.reported[kb.nreported - 1u] : 0u;
}

/* Program A opens a compute-first job and its first compute is refused. */
static int refused_open(const char *name, int refusal, uint8_t *cmd, uint32_t *n)
{
    int r;
    cold_start(name, (struct jknobs){0}, cmd, n);
    check(open_cold_direct(cmd, *n) == 0, "F5 %s: A's job opens", name);
    if (refusal == 0)
        st32(stream_cpu, 0, 0x80000000u); /* the program changed its stream after the check */
    else
        jm.k.alloc_fail_at = jm.allocations + refusal;
    r = agxw_g17_job_submit_compute(job, cmd + CMD_HEADER, *n - CMD_HEADER, 1);
    jm.k.alloc_fail_at = 0;
    check(r != 0 && !job->faulted && !boot->faulted && jm.compute_doorbells == 0 && job->compute_generation == 0u,
          "F5 %s: A's first compute is refused, nothing published, no fault (%d)", name, r);
    return r != 0;
}

/* B's VM takes the slot; dev_mapper and the client pages become B's. */
static int to_b(int scrub, const char *name)
{
    struct agxw_g17_job_vm b = {&dev_mapper_b, X_CTX, 0, 0};
    struct agxw_kernel_uat_mapper a;
    int r = device_vm_on(&dev_mapper_b, &b.ttb0, &b.ttb1, 0, 0);
    check(agxw_g17_job_handoff_ready(job), "F5 %s: the job is ready for another program", name);
    if (scrub && r == 0) {
        r = agxw_g17_boot_redirect_context(boot, X_CTX, kb.ttb1, kb.ttb1);
        if (r == 0)
            r = agxw_g17_job_scrub(job);
    }
    if (r == 0)
        r = agxw_g17_boot_replace_context(boot, X_CTX, b.ttb0, b.ttb1);
    if (r == 0)
        r = scrub ? agxw_g17_job_rebind(job, &b) : agxw_g17_job_handoff(job, &b);
    check(r == 0 && job->vm == &dev_mapper_b && job->handoffs == 1u, "F5 %s: B takes the job over (%d)", name, r);
    a = dev_mapper, dev_mapper = dev_mapper_b;
    r |= map_client(STREAM_VA, 1, 0, &stream_cpu) | map_client(FILL_VA, 1, 1, &fill_cpu) |
         map_client(PRESENT_VA, 16, 1, &present_cpu);
    dev_mapper_b = dev_mapper, dev_mapper = a;
    kb.ttb0 = b.ttb0, kb.ttb1 = b.ttb1;
    one_dispatch(0, P_FILL, BARRIER_STRONG);
    kb.has_job = 1;
    return r;
}

static void compute_first(void)
{
    static uint8_t cmd[CMD_MAX];
    struct outcome own, got;
    char name[64];
    uint32_t n;
    int before, allocations;
    cold_start("control", (struct jknobs){0}, cmd, &n);
    before = jm.allocations;
    check(open_cold_direct(cmd, n) == 0, "control: a job of its own opens");
    allocations = jm.allocations;
    kb.has_job = 1;
    work(cmd, n, &own);
    check(before < allocations && own.submitted == KM_SUCCESS && own.filled && own.installs == 2 && own.compute == 1u,
          "control: the compute ran and wrote its page (served %d, %d violations)", own.served, own.violations);
    check(own.render == 1u && !own.lost && own.fence == 3u, "control: the render ran");
    boot_end();
    for (int scrub = 0; scrub < 2; scrub++)
        for (int refusal = 0; refusal <= 6; refusal++) { /* 0: the stream; 1..6: compute_allocate's objects */
            snprintf(name, sizeof(name), "%s-%d", scrub ? "destroyed" : "live", refusal);
            if (refused_open(name, refusal, cmd, &n) && to_b(scrub, name) == 0) {
                work(cmd, n, &got);
                check(got.filled && got.compute == 1u, "F5 %s: B's compute writes B's page", name);
                check(memcmp(&got, &own, sizeof(got)) == 0,
                      "F5 %s: B's compute and render end as on a job of B's own (s 0x%x r %d v %d c %u r %u lost %d f %u)",
                      name, (uint32_t)got.submitted, got.served, got.violations, got.compute, got.render, got.lost, got.fence);
            }
            boot_end();
        }
}

/* The jobs that must stay where they are. */
static void not_ready(void)
{
    static uint8_t cmd[CMD_MAX];
    struct agxw_g17_job_vm a, b = {&dev_mapper_b, X_CTX, 0, 0};
    uint32_t n;
    int r;
    boot_begin("render-first", (struct jknobs){0});
    n = render_cmd(cmd, 0);
    a = (struct agxw_g17_job_vm){&dev_mapper, X_CTX, kb.ttb0, kb.ttb1};
    r = agxw_g17_job_open(job, boot, &job_ops, jm.gfx, &a, cmd + CMD_HEADER, n - CMD_HEADER);
    if (r == 0)
        r = agxw_g17_boot_publish_context(boot, X_CTX, kb.ttb0, kb.ttb1);
    check(r == 0 && job->graphics_ready && !job->succeeded, "F6 render-first: opened, never ran (%d)", r);
    check(!agxw_g17_job_handoff_ready(job), "F6 render-first: not ready, it holds A's draw");
    check(device_vm_on(&dev_mapper_b, &b.ttb0, &b.ttb1, 0, 0) == 0 && agxw_g17_job_handoff(job, &b) != 0 &&
              job->vm == &dev_mapper && job->handoffs == 0u,
          "F6 render-first: the hand-off is refused and moves nothing");
    boot_end();

    cold_start("in-flight", (struct jknobs){0}, cmd, &n);
    check(open_cold_direct(cmd, n) == 0 && agxw_g17_job_submit_compute(job, cmd + CMD_HEADER, n - CMD_HEADER, 1) == 0,
          "F5 in-flight: A's first compute is published");
    check(!agxw_g17_job_handoff_ready(job), "F5 in-flight: not ready before it retired");
    boot_end();

    cold_start("faulted", (struct jknobs){.compute_install_never = 1}, cmd, &n);
    check(open_cold_direct(cmd, n) == 0, "F5 faulted: A's job opens");
    kb.has_job = 1;
    (void)km_submit(cmd, n, 1);
    (void)km_run(20000);
    check(job->faulted && job->compute_generation == 0u && !agxw_g17_job_handoff_ready(job),
          "F5 faulted: a first compute that hung leaves the job lost, never ready");
    boot_end();
}

/* What the driver's report of a stuck job looks at (AgxwG17rFirstRenderRefusedLocked), nothing in flight. */
static int stuck(void) { return job->graphics_ready && !job->succeeded; }

/* The first render of a compute-first job. ran: A's compute ran before; moved: B took the job over since. */
static void first_render(int ran, int moved)
{
    static uint8_t cmd[CMD_MAX], render[CMD_MAX];
    struct agxw_g17_job_vm c = {&dev_mapper_b, X_CTX, 0, 0};
    char name[64];
    uint32_t n, rn;
    int r;
    snprintf(name, sizeof(name), "render-%s-%s", ran ? "after-compute" : "first", moved ? "by-b" : "by-a");
    cold_start(name, (struct jknobs){0}, cmd, &n);
    check(open_cold_direct(cmd, n) == 0, "F11 %s: A's compute-first job opens", name);
    kb.has_job = 1;
    if (ran) {
        (void)km_submit(cmd, n, 1);
        (void)km_run(20000);
        check(job->compute_generation == 1u, "F11 %s: A's compute ran", name);
    }
    if (moved)
        (void)to_b(0, name);
    rn = render_cmd(render, 0);
    memset(render + CMD_HEADER, 0, rn - CMD_HEADER); /* no size, no samples: not a render */
    r = agxw_g17_job_prepare_graphics(job, render + CMD_HEADER, rn - CMD_HEADER);
    check(r != 0 && !job->faulted && !job->graphics_ready && !stuck() && agxw_g17_job_handoff_ready(job),
          "F11 %s: a render refused by the preparation builds nothing, the job is free (%d)", name, r);
    rn = render_cmd(render, 0);
    r = agxw_g17_job_prepare_graphics(job, render + CMD_HEADER, rn - CMD_HEADER);
    check(r == 0 && job->inflight_count == 0u && !job->faulted && job->generation == 0u && stuck() &&
              !agxw_g17_job_handoff_ready(job),
          "F11 %s: once prepared, a render that is then refused leaves the job stuck (%d)", name, r);
    if (!moved) /* dev_mapper_b is B's own otherwise */
        check(device_vm_on(&dev_mapper_b, &c.ttb0, &c.ttb1, 0, 0) == 0 && agxw_g17_job_handoff(job, &c) != 0 &&
                  job->handoffs == 0u, "F11 %s: no other program gets it", name);
    jm.tib = 0u, jm.no_refill = 0;
    r = agxw_g17_job_submit(job, render + CMD_HEADER, rn - CMD_HEADER, 9, NULL);
    check(r == 0 && job->inflight_count == 1u && job->generation == 0u && stuck(),
          "F11 %s: while the first render runs the job looks the same (%d)", name, r);
    kb.inflight = 1, kb.inflight_fence = 9;
    (void)km_run(400000);
    check(job->generation == 1u && !job->faulted && !stuck() && agxw_g17_job_handoff_ready(job),
          "F11 %s: after it ran the job is ready for another program", name);
    boot_end();
}

int main(int argc, char **argv)
{
    size_t size = 0;
    uint8_t *data;
    if (argc < 2)
        return 2;
    out_dir = argv[1];
    setvbuf(stdout, NULL, _IOLBF, 0);
    job = calloc(1, sizeof(*job)), job2 = calloc(1, sizeof(*job2)), boot = calloc(1, sizeof(*boot));
    jm.gfx = calloc(1, 0x134000), jm.gfx_shadow = calloc(1, 0x134000);
    data = synthetic_bundle(&size);
    jm.pixels = synthetic_pixels(), jm.bundle = &bundle;
    if (agxw_g17_bundle_parse(data, size, &bundle) != 0)
        return 2;
    agxw_g17_sha256(data, size, expectation.bundle_sha256);
    agxw_g17_sha256(jm.pixels, AGXW_G17_TRIANGLE_BYTES, expectation.output_sha256);
    for (uint32_t i = 0; i < bundle.page_count; i++) {
        uint64_t va;
        const uint8_t *page;
        if (agxw_g17_bundle_page(&bundle, i, &va, NULL, &page) == 0 && va == UINT64_C(0x1000068000))
            jm.captured_deflake = page;
    }
    compute_first();
    not_ready();
    for (int i = 0; i < 4; i++)
        first_render(i & 1, i >> 1);
    printf("%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
