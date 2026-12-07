/*
 * FP32 GEMM benchmark: SSR + FREP against the baseline kernel.
 *
 * Both arms run on the same bitstream, the same firmware image and the same
 * loaded driver. The only difference is the descriptor FLAGS word, which the
 * driver publishes from a runtime module parameter:
 *
 *   echo 0 > /sys/module/snitch_job/parameters/kernel_variant   baseline
 *   echo 1 > /sys/module/snitch_job/parameters/kernel_variant   SSR + FREP
 *
 * This client submits jobs and reports; it does not set the parameter. Run it
 * once per setting so nothing about the process differs between arms either.
 *
 * libc-free, raw ARM syscalls, matching the INT8 clients. Unlike those it is
 * built for hardware VFP (-mfpu=vfpv3-d16 -mfloat-abi=softfp) so float
 * arithmetic compiles to vmla.f32 rather than calls into libgcc, which is not
 * linked under -nostdlib.
 *
 * Operands are exact small integers held as floats. Every product and partial
 * sum is then exactly representable in binary32 well inside the 24-bit
 * significand, so the device result must match the host reference bit for bit
 * and the comparison needs no tolerance. A tolerance would hide precisely the
 * kind of streaming or addressing error this experiment is looking for.
 */

#include "int8_job_api.h"
#include "fp32_job_abi.h"

typedef unsigned int u32;
typedef unsigned long usize;

#define SYS_EXIT 1
#define SYS_WRITE 4
#define SYS_OPEN 5
#define SYS_CLOSE 6
#define SYS_IOCTL 54
#define O_RDWR 2

#ifndef DEVICE_PATH
#define DEVICE_PATH "/dev/snitch_job"
#endif

/* Square matrices from setup-dominated to the largest size that fits in the
 * 4 KiB host-visible operand window. */
#define BENCH_SIZES 4
#define BENCH_REPS 4
#define BENCH_TRIALS 5

static const u32 sizes[BENCH_SIZES] = { 2, 4, 8, 16 };
static const u32 ks[BENCH_SIZES] = { 2, 4, 8, 16 };
static const u32 reps[BENCH_REPS] = { 1, 4, 16, 64 };

static struct i2_matmul_job job;
static struct i8_pmc_report pmc;
static float expected[FP32_JOB_MAX_C_ELEMENTS];

static long syscall1(long n, long a0) {
    register long r7 __asm__("r7") = n;
    register long r0 __asm__("r0") = a0;
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r7) : "memory");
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
 * and -nostdlib does not link libgcc, so a "/ 10" here becomes an undefined
 * reference to __aeabi_uidivmod at link time. */
static void write_u32(u32 value) {
    static const u32 places[] = {
        1000000000u, 100000000u, 10000000u, 1000000u, 100000u,
        10000u, 1000u, 100u, 10u, 1u
    };
    char output[11];
    u32 count = 0;
    u32 i;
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

/*
 * Operand values.
 *
 * Small integers, and deliberately not all equal: a kernel that streamed the
 * same element repeatedly, or walked A where it should walk B, would still
 * produce the right answer for constant operands. Varying both matrices makes
 * the address pattern observable in the result.
 *
 * The shifted sums avoid division -- see write_u32 -- and, more importantly,
 * avoid a period that divides the row length. A plain (i & 7) would repeat
 * every eight elements, so with K = 16 every row of A would be identical and a
 * kernel reading the wrong row would still pass.
 */
static float a_value(u32 i) {
    return (float)(int)(1u + ((i + (i >> 2) + (i >> 5)) & 7u));
}
static float b_value(u32 i) {
    return (float)(int)(1u + ((i + (i >> 3) + (i >> 4)) & 3u));
}

/* Bit-exact float comparison; see the header comment on why no tolerance. */
static int floats_differ(float x, float y) {
    union { float f; u32 u; } a, b;
    a.f = x; b.f = y;
    return a.u != b.u;
}

static void fill(u32 m, u32 n, u32 k, u32 repetitions) {
    float *a = (float *)job.a;
    float *b = (float *)job.b;
    u32 i, j, p, r;

    for (i = 0; i < m * k; ++i) a[i] = a_value(i);
    for (i = 0; i < k * n; ++i) b[i] = b_value(i);

    /* The device accumulates into C across repetitions and C starts zeroed,
     * so the reference has to do the same rather than compute a single pass. */
    for (i = 0; i < m * n; ++i) expected[i] = 0.0f;
    for (r = 0; r < repetitions; ++r)
        for (i = 0; i < m; ++i)
            for (j = 0; j < n; ++j) {
                float acc = expected[i * n + j];
                for (p = 0; p < k; ++p)
                    acc += a[i * k + p] * b[p * n + j];
                expected[i * n + j] = acc;
            }
}

int run(void) {
    long fd = syscall3(SYS_OPEN, (long)DEVICE_PATH, O_RDWR, 0);
    u32 si, ri, t;
    u32 failures = 0, submitted = 0;

    if (fd < 0) {
        write_all("FP32_BENCH_OPEN_FAIL\n");
        return 1;
    }

    write_all("m,n,k,reps,trial,kernel_ran,status,device_cycles,"
              "retired_instr,tcdm_congested,icache_hit,icache_miss,"
              "device_ns,driver_ns,correct,retired_hart0,retired_hart1,"
              "icache_hit_hart0,icache_hit_hart1,icache_miss_hart0,"
              "icache_miss_hart1,tcdm_accessed,worker_count\n");

    for (si = 0; si < BENCH_SIZES; ++si) {
        u32 dim = sizes[si];
        u32 k = ks[si];

        for (ri = 0; ri < BENCH_REPS; ++ri) {
            for (t = 0; t < BENCH_TRIALS; ++t) {
                u32 i, bad = 0;
                float *c;

                for (i = 0; i < sizeof(job) / sizeof(u32); ++i)
                    ((u32 *)&job)[i] = 0;

                job.m = dim; job.n = dim; job.k = k;
                job.repetitions = reps[ri];
                fill(dim, dim, k, reps[ri]);

                if (syscall3(SYS_IOCTL, fd, I2_MATMUL_IOCTL_SUBMIT,
                             (long)&job) != 0) {
                    write_all("FP32_BENCH_IOCTL_FAIL\n");
                    syscall1(SYS_CLOSE, fd);
                    return 1;
                }
                ++submitted;

                for (i = 0; i < sizeof(pmc) / sizeof(u32); ++i)
                    ((u32 *)&pmc)[i] = 0;
                syscall3(SYS_IOCTL, fd, I8_PMC_IOCTL_READ, (long)&pmc);

                c = (float *)job.c;
                for (i = 0; i < dim * dim; ++i)
                    if (floats_differ(c[i], expected[i])) { bad = 1; break; }
                if (bad) ++failures;

                /* Dump the first mismatch once. Values are exact small
                 * integers, so printing them as unsigned after a cast shows
                 * the structure of the error: a wrong row, a wrong column or a
                 * stale accumulator all look different. */
                if (bad && failures == 1) {
                    u32 q;
                    write_all("# first mismatch m=");
                    write_u32(dim); write_all(" k="); write_u32(k);
                    write_all(" reps="); write_u32(reps[ri]);
                    write_all("\n# got     :");
                    for (q = 0; q < 24 && q < dim * dim; ++q) {
                        write_all(" "); write_u32((u32)(int)c[q]);
                    }
                    write_all("\n# expected:");
                    for (q = 0; q < 24 && q < dim * dim; ++q) {
                        write_all(" "); write_u32((u32)(int)expected[q]);
                    }
                    write_all("\n");
                }

                write_csv(dim, 0); write_csv(dim, 0); write_csv(k, 0);
                write_csv(reps[ri], 0); write_csv(t + 1, 0);
                /* kernel_ran comes from the firmware, not the request. The
                 * ioctl structure has no flags field; values[4] carries it. */
                write_csv(pmc.magic == FP32_PMC_MAGIC ? pmc.values[4] : 0xff, 0);
                write_csv(job.status, 0);
                write_csv(job.device_cycles_lo, 0);
                write_csv(pmc.magic == FP32_PMC_MAGIC ? pmc.values[0] : 0, 0);
                write_csv(pmc.magic == FP32_PMC_MAGIC ? pmc.values[1] : 0, 0);
                write_csv(pmc.magic == FP32_PMC_MAGIC ? pmc.values[2] : 0, 0);
                write_csv(pmc.magic == FP32_PMC_MAGIC ? pmc.values[3] : 0, 0);
                write_csv(job.device_ns, 0);
                write_csv(job.driver_ns, 0);
                write_csv(bad ? 0 : 1, 0);
                write_csv(pmc.magic == FP32_PMC_MAGIC ? pmc.values[5] : 0, 0);
                write_csv(pmc.magic == FP32_PMC_MAGIC ? pmc.values[6] : 0, 0);
                write_csv(pmc.magic == FP32_PMC_MAGIC ? pmc.values[7] : 0, 0);
                write_csv(pmc.magic == FP32_PMC_MAGIC ? pmc.values[8] : 0, 0);
                write_csv(pmc.magic == FP32_PMC_MAGIC ? pmc.values[9] : 0, 0);
                write_csv(pmc.magic == FP32_PMC_MAGIC ? pmc.values[10] : 0, 0);
                write_csv(pmc.magic == FP32_PMC_MAGIC ? pmc.values[11] : 0, 0);
                write_csv(pmc.magic == FP32_PMC_MAGIC ? pmc.values[12] : 0, 1);
            }
        }
    }

    syscall1(SYS_CLOSE, fd);

    write_all("# ");
    if (failures == 0) write_all("FP32_BENCH_PASS jobs=");
    else write_all("FP32_BENCH_FAIL jobs=");
    write_u32(submitted);
    write_all(" mismatches=");
    write_u32(failures);
    write_all("\n");
    return failures == 0 ? 0 : 1;
}

void _start(void) {
    syscall1(SYS_EXIT, run());
}
