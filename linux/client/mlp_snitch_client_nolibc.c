/*
 * MNIST MLP inference offloaded to the Snitch cluster, tile by tile.
 *
 * This is the first workload in the project that is not a benchmark. Every
 * previous FP32 measurement submitted one shape with repetitions up to 64,
 * which amortises the per-job fixed cost. Here each of the 200 tiles per batch
 * is a distinct shape submitted once, repetitions = 1, and the fixed cost is
 * paid in full every time.
 *
 * Earlier GEMM measurements already establish what that costs. At 16x16x16 the kernel speed-up
 * survives de-amortisation almost unchanged (6.08x on device cycles at
 * reps = 1 against 6.26x at reps = 64) while the end-to-end speed-up collapses
 * from 5.49x to 1.28x, because the cluster spends 175 us computing and
 * 1,778 us on fixed cost per job.
 *
 * So this client is not here to check whether SSR and FREP work. It measures
 * how much of their benefit an application can reach, and it splits that
 * 1,778 us into named phases -- in particular into irq_ns and wakeup_ns, which
 * no committed CSV carries and which decide whether the largest single piece
 * of it is on the device or in Linux.
 *
 * See include/mlp.h for the tiling derivation and why the batch has to be the
 * GEMM N dimension.
 *
 * Two backends run over the same forward pass, on the same board, in the same
 * process:
 *
 *   mlp_gemm_reference   plain C triple loop on the Cortex-A9
 *   gemm_snitch          one offload round-trip per tile
 *
 * Running both here is what makes the comparison trustworthy: the reference is
 * not a number remembered from another session, and the verification is a
 * direct argmax comparison between the two on identical inputs.
 *
 * Bit-exactness is NOT asserted -- the eight-accumulator kernel sums k in a
 * different order than the triple loop, and trained weights are not exactly
 * representable. mlp.h explains why argmax agreement is the claim and the
 * relative error is reported rather than thresholded.
 *
 * libc-free, raw ARM syscalls, matching the other clients here. Built for
 * hardware VFP so float arithmetic compiles to VFP instructions rather than
 * calls into libgcc, which -nostdlib does not link. That also rules out
 * integer division: every quotient this program would want is left to the
 * analysis of its CSV instead.
 */

#include "int8_job_api.h"
#include "fp32_job_abi.h"
#include "mlp.h"

typedef unsigned int u32;
typedef unsigned long usize;

#define SYS_EXIT 1
#define SYS_WRITE 4
#define SYS_OPEN 5
#define SYS_CLOSE 6
#define SYS_IOCTL 54
#define SYS_CLOCK_GETTIME 263
#define CLOCK_MONOTONIC 1
#define O_RDWR 2

#ifndef DEVICE_PATH
#define DEVICE_PATH "/dev/snitch_job"
#endif

static long syscall1(long n, long a0) {
    register long r7 __asm__("r7") = n;
    register long r0 __asm__("r0") = a0;
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r7) : "memory");
    return r0;
}

static long syscall2(long n, long a0, long a1) {
    register long r7 __asm__("r7") = n;
    register long r0 __asm__("r0") = a0;
    register long r1 __asm__("r1") = a1;
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r1), "r"(r7) : "memory");
    return r0;
}

static long syscall3(long n, long a0, long a1, long a2) {
    register long r7 __asm__("r7") = n;
    register long r0 __asm__("r0") = a0;
    register long r1 __asm__("r1") = a1;
    register long r2 __asm__("r2") = a2;
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r7) : "memory");
    return r0;
}

/*
 * Monotonic nanoseconds, truncated to 32 bits.
 *
 * Truncation is safe because every value this feeds is a difference, and
 * unsigned subtraction wraps correctly as long as the interval is under 2^32
 * ns = 4.29 s. The longest interval measured here is a single ioctl, which is
 * microseconds; the whole-run wall time is accumulated per batch for the same
 * reason rather than measured across the entire program.
 */
struct timespec32 { long tv_sec; long tv_nsec; };

static unsigned long now_ns(void) {
    struct timespec32 ts;
    if (syscall2(SYS_CLOCK_GETTIME, CLOCK_MONOTONIC, (long)&ts) != 0)
        return 0;
    return (unsigned long)ts.tv_sec * 1000000000ul +
           (unsigned long)ts.tv_nsec;
}

static usize cstr_len(const char *s) {
    usize n = 0;
    while (s[n] != 0) ++n;
    return n;
}

static void write_all(const char *s) {
    usize len = cstr_len(s);
    while (len != 0) {
        long n = syscall3(SYS_WRITE, 1, (long)s, len);
        if (n <= 0) return;
        s += n;
        len -= (usize)n;
    }
}

/* Repeated subtraction, not division: ARMv7-A has no hardware integer divide
 * and -nostdlib does not link libgcc, so "/ 10" here would be an undefined
 * reference to __aeabi_uidivmod at link time. */
static void write_u32(u32 value) {
    static const u32 places[] = {
        1000000000u, 100000000u, 10000000u, 1000000u, 100000u,
        10000u, 1000u, 100u, 10u, 1u
    };
    char output[11];
    u32 count = 0, i;
    int started = 0;

    for (i = 0; i < sizeof(places) / sizeof(places[0]); ++i) {
        u32 digit = 0;
        while (value >= places[i]) { value -= places[i]; ++digit; }
        if (digit != 0 || started || places[i] == 1u) {
            output[count++] = (char)('0' + digit);
            started = 1;
        }
    }
    output[count] = 0;
    write_all(output);
}

static void write_csv(u32 v, int last) {
    write_u32(v);
    write_all(last ? "\n" : ",");
}

static float absf(float x) {
    union { float f; u32 u; } v;
    v.f = x;
    v.u &= 0x7fffffffu;
    return v.f;
}

/* ---------------------------------------------------------------- backend */

static struct i2_matmul_job job;
static struct i8_pmc_report pmc;
static long dev_fd = -1;
static struct mlp_profile prof;
static u32 submit_failures;
static unsigned long retired_total;
static unsigned long congested_total;
static u32 last_kernel = 0xffu;

/*
 * One tile through the job ABI.
 *
 * The driver zeroes the device-side C region before every job and never
 * uploads the caller's C -- see the c_count loop in h6_prepare_job -- so what
 * comes back is A.B and not C + A.B. The accumulation k-tiling needs is
 * therefore done here, on the host, and timed as accum_ns. mlp.h explains why
 * this is preferred over changing the driver.
 *
 * repetitions is 1, and that is the entire point of this workload.
 */
static void gemm_snitch(unsigned m, unsigned n, unsigned k,
                        const float *a, const float *b, float *c) {
    float *ja = (float *)job.a;
    float *jb = (float *)job.b;
    const float *jc = (const float *)job.c;
    unsigned long t0, t1;
    u32 i;

    for (i = 0; i < sizeof(job) / sizeof(u32); ++i)
        ((u32 *)&job)[i] = 0;

    job.m = m; job.n = n; job.k = k;
    job.repetitions = 1;

    for (i = 0; i < m * k; ++i) ja[i] = a[i];
    for (i = 0; i < k * n; ++i) jb[i] = b[i];

    t0 = now_ns();
    if (syscall3(SYS_IOCTL, dev_fd, I2_MATMUL_IOCTL_SUBMIT, (long)&job) != 0) {
        ++submit_failures;
        return;
    }
    t1 = now_ns();

    prof.jobs++;
    prof.wall_ns += t1 - t0;
    prof.preflight_ns += job.preflight_ns;
    prof.prepare_ns += job.prepare_ns;
    prof.device_ns += job.device_ns;
    prof.irq_ns += job.irq_ns;
    prof.wakeup_ns += job.wakeup_ns;
    prof.complete_ns += job.complete_ns;
    prof.collect_ns += job.collect_ns;
    prof.driver_ns += job.driver_ns;
    prof.device_cycles += job.device_cycles_lo;

    t0 = now_ns();
    for (i = 0; i < m * n; ++i) c[i] += jc[i];
    prof.accum_ns += now_ns() - t0;

    /*
     * Retired instructions per job, so the FPU-utilisation figure can be
     * compared against the CV32E40P arm -- that driver reports retired
     * instructions in the job structure itself, this one only through the PMC
     * block. The read is a separate ioctl and touches no register the job path
     * uses, so it cannot disturb a measurement; it lands after every timed
     * region above and only lengthens the run.
     */
    for (i = 0; i < sizeof(pmc) / sizeof(u32); ++i) ((u32 *)&pmc)[i] = 0;
    if (syscall3(SYS_IOCTL, dev_fd, I8_PMC_IOCTL_READ, (long)&pmc) == 0 &&
        pmc.magic == FP32_PMC_MAGIC) {
        retired_total += pmc.values[FP32_PMC_VALUE_RETIRED_TOTAL];
        congested_total += pmc.values[FP32_PMC_VALUE_TCDM_CONGESTED];
        last_kernel = pmc.values[FP32_PMC_VALUE_KERNEL];
    }
}

/* ------------------------------------------------------------------- data */

static float x[MLP_IN_DIM * MLP_BATCH];
static float hidden[MLP_HIDDEN * MLP_BATCH];
static float logits[MLP_OUT_DIM * MLP_BATCH];
static float ref_hidden[MLP_HIDDEN * MLP_BATCH];
static float ref_logits[MLP_OUT_DIM * MLP_BATCH];
static unsigned char pred[MLP_BATCH];
static unsigned char ref_pred[MLP_BATCH];

/* samples are stored [sample][pixel]; the forward pass wants [pixel][batch] */
static void load_batch(u32 batch) {
    u32 j, p;
    for (j = 0; j < MLP_BATCH; ++j)
        for (p = 0; p < MLP_IN_DIM; ++p)
            x[p * MLP_BATCH + j] =
                mlp_samples[(batch * MLP_BATCH + j) * MLP_IN_DIM + p];
}

int run(void) {
    u32 b, j, i;
    u32 correct = 0, ref_correct = 0, agree = 0, total = 0;
    float maxrel = 0.0f;
    unsigned long ref_wall_ns = 0;

    dev_fd = syscall3(SYS_OPEN, (long)DEVICE_PATH, O_RDWR, 0);
    if (dev_fd < 0) {
        write_all("MLP_OPEN_FAIL\n");
        return 1;
    }

    write_all("# tile 16x16x16, repetitions=1, jobs/batch=");
    write_u32(MLP_JOBS_PER_BATCH);
    write_all(", batches=");
    write_u32(MLP_NUM_BATCHES);
    write_all("\n");
    write_all("batch,jobs,device_cycles,retired,tcdm_congested,pack_ns,"
              "accum_ns,preflight_ns,prepare_ns,device_ns,irq_ns,wakeup_ns,"
              "complete_ns,collect_ns,driver_ns,ioctl_wall_ns,ref_wall_ns,"
              "agree,snitch_correct,ref_correct\n");

    for (b = 0; b < MLP_NUM_BATCHES; ++b) {
        struct mlp_profile before = prof;
        unsigned long pack_before = mlp_pack_ns;
        unsigned long ref_before = ref_wall_ns;
        unsigned long retired_before = retired_total;
        unsigned long congested_before = congested_total;
        unsigned long t0;

        load_batch(b);

        /* Reference arm first, with the pack hook off so its cost lands in
         * ref_wall_ns as part of the ordinary loop rather than double-counted. */
        mlp_clock_ns = 0;
        t0 = now_ns();
        mlp_forward(mlp_gemm_reference, x, ref_hidden, ref_logits);
        ref_wall_ns += now_ns() - t0;

        /* Offload arm. */
        mlp_clock_ns = now_ns;
        mlp_forward(gemm_snitch, x, hidden, logits);
        mlp_clock_ns = 0;

        mlp_argmax(logits, pred);
        mlp_argmax(ref_logits, ref_pred);

        for (j = 0; j < MLP_BATCH; ++j) {
            unsigned char lbl = mlp_labels[b * MLP_BATCH + j];
            if (pred[j] == lbl) ++correct;
            if (ref_pred[j] == lbl) ++ref_correct;
            if (pred[j] == ref_pred[j]) ++agree;
            ++total;
        }
        for (i = 0; i < MLP_OUT_DIM * MLP_BATCH; ++i) {
            float mag = absf(ref_logits[i]);
            float err = absf(logits[i] - ref_logits[i]);
            if (mag > 1e-6f && err / mag > maxrel) maxrel = err / mag;
        }

        write_csv(b, 0);
        write_csv((u32)(prof.jobs - before.jobs), 0);
        write_csv((u32)(prof.device_cycles - before.device_cycles), 0);
        write_csv((u32)(retired_total - retired_before), 0);
        write_csv((u32)(congested_total - congested_before), 0);
        write_csv((u32)(mlp_pack_ns - pack_before), 0);
        write_csv((u32)(prof.accum_ns - before.accum_ns), 0);
        write_csv((u32)(prof.preflight_ns - before.preflight_ns), 0);
        write_csv((u32)(prof.prepare_ns - before.prepare_ns), 0);
        write_csv((u32)(prof.device_ns - before.device_ns), 0);
        write_csv((u32)(prof.irq_ns - before.irq_ns), 0);
        write_csv((u32)(prof.wakeup_ns - before.wakeup_ns), 0);
        write_csv((u32)(prof.complete_ns - before.complete_ns), 0);
        write_csv((u32)(prof.collect_ns - before.collect_ns), 0);
        write_csv((u32)(prof.driver_ns - before.driver_ns), 0);
        write_csv((u32)(prof.wall_ns - before.wall_ns), 0);
        write_csv((u32)(ref_wall_ns - ref_before), 0);
        write_csv(agree, 0);
        write_csv(correct, 0);
        write_csv(ref_correct, 1);
    }

    syscall1(SYS_CLOSE, dev_fd);

    /* The firmware publishes the kernel it actually executed, so a sysfs write
     * that was ignored cannot masquerade as a result. A kernel_ran of 0 when
     * you asked for 1 or 3 means none of SSR, FREP or dual-A is in these
     * numbers and the run is void. */
    write_all("# kernel_ran=");
    write_u32(last_kernel);
    write_all(" worker_count=");
    write_u32(pmc.magic == FP32_PMC_MAGIC
                  ? pmc.values[FP32_PMC_VALUE_WORKER_COUNT] : 0u);
    write_all("\n");

    /* Relative error as parts per million, because there is no float
     * formatter here and none is worth writing for one number. */
    write_all("# max_rel_error_ppm=");
    write_u32((u32)(maxrel * 1000000.0f));
    write_all(" submit_failures=");
    write_u32(submit_failures);
    write_all("\n# ");

    if (submit_failures == 0 && agree == total)
        write_all("MLP_PASS agree=");
    else
        write_all("MLP_FAIL agree=");
    write_u32(agree);
    write_all("/");
    write_u32(total);
    write_all(" snitch_correct=");
    write_u32(correct);
    write_all(" ref_correct=");
    write_u32(ref_correct);
    write_all("\n");

    return (submit_failures == 0 && agree == total) ? 0 : 1;
}

void _start(void) {
    syscall1(SYS_EXIT, run());
}
