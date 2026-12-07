/*
 * Interactive digit classifier: the backend of tools/demo/digit_demo.py.
 *
 * Stays resident and answers one request per drawn digit. A request is 784
 * bytes on stdin, a 28x28 image already centred the MNIST way, pixel/255. The
 * reply is one line on stdout:
 *
 *   OK arm=<d> snitch=<d> arm_ns=<t> snitch_ns=<t> jobs=<n> fails=<n>
 *      cycles=<c> driver_ns=<t> device_ns=<t> L=<l0>,...,<l9>
 *
 * with L the Snitch logits for the digit, x1000, signed.
 *
 * The forward pass is mlp_common.c, unchanged, so the demo runs exactly the
 * workload of mlp_snitch_client_nolibc.c: 200 offload jobs of 16x16x16 per
 * forward pass, repetitions = 1. The drawn digit fills column 0 of the
 * 16-wide batch and the other fifteen are zero. Both arms compute all sixteen
 * columns, so the ARM/Snitch comparison is the same work on each side.
 *
 * Unlike the benchmark client this one does not read the PMC block after each
 * job: here the whole forward pass is the number on screen, and the extra
 * ioctl would lengthen it.
 *
 * Built exactly like build/fp32-mlp; see tools/build_fp32_firmware.sh.
 */

#include "int8_job_api.h"
#include "fp32_job_abi.h"
#include "mlp.h"

typedef unsigned int u32;
typedef unsigned long usize;

#define SYS_EXIT 1
#define SYS_READ 3
#define SYS_WRITE 4
#define SYS_OPEN 5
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

/* Truncated to 32 bits; every value this feeds is a difference under 4.29 s. */
struct timespec32 { long tv_sec; long tv_nsec; };

static unsigned long now_ns(void) {
    struct timespec32 ts;
    if (syscall2(SYS_CLOCK_GETTIME, CLOCK_MONOTONIC, (long)&ts) != 0)
        return 0;
    return (unsigned long)ts.tv_sec * 1000000000ul +
           (unsigned long)ts.tv_nsec;
}

/* ----------------------------------------------------------------- output */

static char line[512];
static u32 line_len;

static void put(const char *s) {
    while (*s != 0 && line_len < sizeof(line)) line[line_len++] = *s++;
}

/* Repeated subtraction, not division: no hardware divide on ARMv7-A and no
 * libgcc under -nostdlib. */
static void put_u32(u32 value) {
    static const u32 places[] = {
        1000000000u, 100000000u, 10000000u, 1000000u, 100000u,
        10000u, 1000u, 100u, 10u, 1u
    };
    char digits[11];
    u32 count = 0, i;
    int started = 0;

    for (i = 0; i < sizeof(places) / sizeof(places[0]); ++i) {
        u32 digit = 0;
        while (value >= places[i]) { value -= places[i]; ++digit; }
        if (digit != 0 || started || places[i] == 1u) {
            digits[count++] = (char)('0' + digit);
            started = 1;
        }
    }
    digits[count] = 0;
    put(digits);
}

static void put_i32(int value) {
    if (value < 0) { put("-"); put_u32((u32)(-value)); }
    else put_u32((u32)value);
}

static void flush_line(void) {
    const char *s = line;
    usize len = line_len;
    while (len != 0) {
        long n = syscall3(SYS_WRITE, 1, (long)s, len);
        if (n <= 0) break;
        s += n;
        len -= (usize)n;
    }
    line_len = 0;
}

/* ---------------------------------------------------------------- backend */

static struct i2_matmul_job job;
static long dev_fd = -1;
static struct mlp_profile prof;
static u32 submit_failures;

/* One tile through the job ABI. Same as mlp_snitch_client_nolibc.c: the
 * driver returns A.B, not C + A.B, so the k-tiling accumulation is done here. */
static void gemm_snitch(unsigned m, unsigned n, unsigned k,
                        const float *a, const float *b, float *c) {
    float *ja = (float *)job.a;
    float *jb = (float *)job.b;
    const float *jc = (const float *)job.c;
    u32 i;

    for (i = 0; i < sizeof(job) / sizeof(u32); ++i)
        ((u32 *)&job)[i] = 0;

    job.m = m; job.n = n; job.k = k;
    job.repetitions = 1;

    for (i = 0; i < m * k; ++i) ja[i] = a[i];
    for (i = 0; i < k * n; ++i) jb[i] = b[i];

    if (syscall3(SYS_IOCTL, dev_fd, I2_MATMUL_IOCTL_SUBMIT, (long)&job) != 0) {
        ++submit_failures;
        return;
    }

    prof.jobs++;
    prof.device_ns += job.device_ns;
    prof.driver_ns += job.driver_ns;
    prof.device_cycles += job.device_cycles_lo;

    for (i = 0; i < m * n; ++i) c[i] += jc[i];
}

/* ------------------------------------------------------------------- data */

static float x[MLP_IN_DIM * MLP_BATCH];
static float hidden[MLP_HIDDEN * MLP_BATCH];
static float logits[MLP_OUT_DIM * MLP_BATCH];
static float ref_hidden[MLP_HIDDEN * MLP_BATCH];
static float ref_logits[MLP_OUT_DIM * MLP_BATCH];
static unsigned char pred[MLP_BATCH];
static unsigned char ref_pred[MLP_BATCH];
static unsigned char image[MLP_IN_DIM];

/* Reads exactly one request; returns 0 on end of input. */
static int read_image(void) {
    u32 got = 0;
    while (got < MLP_IN_DIM) {
        long n = syscall3(SYS_READ, 0, (long)&image[got], MLP_IN_DIM - got);
        if (n <= 0) return 0;
        got += (u32)n;
    }
    return 1;
}

static void classify(void) {
    unsigned long t0, arm_ns, snitch_ns;
    u32 p, i;

    for (i = 0; i < MLP_IN_DIM * MLP_BATCH; ++i) x[i] = 0.0f;
    for (p = 0; p < MLP_IN_DIM; ++p)
        x[p * MLP_BATCH] = (float)image[p] / 255.0f;

    t0 = now_ns();
    mlp_forward(mlp_gemm_reference, x, ref_hidden, ref_logits);
    arm_ns = now_ns() - t0;

    prof.jobs = prof.device_ns = prof.driver_ns = prof.device_cycles = 0;
    submit_failures = 0;
    t0 = now_ns();
    mlp_forward(gemm_snitch, x, hidden, logits);
    snitch_ns = now_ns() - t0;

    mlp_argmax(ref_logits, ref_pred);
    mlp_argmax(logits, pred);

    put("OK arm="); put_u32(ref_pred[0]);
    put(" snitch="); put_u32(pred[0]);
    put(" arm_ns="); put_u32((u32)arm_ns);
    put(" snitch_ns="); put_u32((u32)snitch_ns);
    put(" jobs="); put_u32((u32)prof.jobs);
    put(" fails="); put_u32(submit_failures);
    put(" cycles="); put_u32((u32)prof.device_cycles);
    put(" driver_ns="); put_u32((u32)prof.driver_ns);
    put(" device_ns="); put_u32((u32)prof.device_ns);
    put(" L=");
    for (i = 0; i < MLP_OUT_DIM; ++i) {
        float v = logits[i * MLP_BATCH] * 1000.0f;
        put_i32((int)(v < 0.0f ? v - 0.5f : v + 0.5f));
        put(i + 1 < MLP_OUT_DIM ? "," : "\n");
    }
    flush_line();
}

static int run(void) {
    dev_fd = syscall3(SYS_OPEN, (long)DEVICE_PATH, O_RDWR, 0);
    if (dev_fd < 0) {
        put("ERR open " DEVICE_PATH "\n");
        flush_line();
        return 1;
    }
    put("READY\n");
    flush_line();

    while (read_image())
        classify();
    return 0;
}

void _start(void) {
    syscall1(SYS_EXIT, run());
}
