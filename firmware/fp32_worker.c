/*
 * FP32 resident worker.
 *
 * Implements the same externally observable protocol as the INT8 firmware, so
 * the Linux driver and client need no changes:
 *
 *   0x3000   doorbell -- non-zero means a job is pending, zero means released
 *   0x4000   job descriptor and operand data, 4 KiB
 *   0x2000   completion write, raises the host interrupt
 *
 * Per job: validate, stage operands into TCDM, read mcycle, run the kernel,
 * read mcycle, write results back, publish counters, signal completion, then
 * wait for the host to lower the doorbell.
 *
 * F0 and F1 are single-core. The barriers are retained so the same source
 * serves the two-core F2 build, where they become meaningful; on one core
 * csrr 0x7c2 completes immediately.
 */

#include "fp32_job_abi.h"
#include "fp32_gemm.h"

typedef unsigned int u32;

#define MMIO32(a) (*(volatile u32 *)(a))

#define DOORBELL_ADDR   0x3000u
#define JOB_ADDR        0x4000u
#define COMPLETION_ADDR 0x2000u

#define JOB32(off) MMIO32(JOB_ADDR + (off))

#ifndef FP32_WORKER_COUNT
#define FP32_WORKER_COUNT 1
#endif

#if FP32_WORKER_COUNT < 1 || FP32_WORKER_COUNT > 2
#error "FP32_WORKER_COUNT must be 1 or 2"
#endif

#define PMC_ICACHE_HIT_BASE  2
#define PMC_ICACHE_MISS_BASE (2 + FP32_WORKER_COUNT)
#define PMC_RETIRED_BASE     (2 + 2 * FP32_WORKER_COUNT)
#define PMC_HW_SLOT_COUNT    (2 + 3 * FP32_WORKER_COUNT)

static inline void hw_barrier(void) {
    asm volatile("csrr x0, 0x7C2" ::: "memory");
}

static inline void fence_rw(void) {
    asm volatile("fence rw, rw" ::: "memory");
}

static inline u32 read_mcycle(void) {
    u32 v;
    asm volatile("csrr %0, mcycle" : "=r"(v));
    return v;
}

/*
 * Cluster performance counters. Each counter is selected by writing the hart
 * into HART_SELECT and the metric bit into ENABLE, then read back from
 * COUNTER. Registers are 64 bit accessed 32 bits at a time; these workloads
 * stay far below 2^32 so only the low word is taken.
 */
static void pmc_arm(u32 slot, u32 metric_bit, u32 hart) {
    MMIO32(FP32_PMC_BASE + FP32_PMC_HART_SELECT_OFFSET +
           slot * FP32_PMC_REG_STRIDE) = hart;
    MMIO32(FP32_PMC_BASE + FP32_PMC_ENABLE_OFFSET +
           slot * FP32_PMC_REG_STRIDE) = 1u << metric_bit;
}

static u32 pmc_read(u32 slot) {
    return MMIO32(FP32_PMC_BASE + FP32_PMC_COUNTER_OFFSET +
                  slot * FP32_PMC_REG_STRIDE);
}

static void pmc_clear(u32 slot) {
    MMIO32(FP32_PMC_BASE + FP32_PMC_COUNTER_OFFSET +
           slot * FP32_PMC_REG_STRIDE) = 0;
}

static void pmc_prepare(void) {
    pmc_arm(FP32_PMC_CNT_TCDM_ACCESSED,
            FP32_PMC_METRIC_TCDM_ACCESSED, 0);
    pmc_arm(FP32_PMC_CNT_TCDM_CONGESTED,
            FP32_PMC_METRIC_TCDM_CONGESTED, 0);

    for (u32 hart = 0; hart < FP32_WORKER_COUNT; ++hart) {
        pmc_arm(PMC_ICACHE_HIT_BASE + hart,
                FP32_PMC_METRIC_ICACHE_HIT, hart);
        pmc_arm(PMC_ICACHE_MISS_BASE + hart,
                FP32_PMC_METRIC_ICACHE_MISS, hart);
        pmc_arm(PMC_RETIRED_BASE + hart,
                FP32_PMC_METRIC_RETIRED_INSTR, hart);
    }

    for (u32 slot = 0; slot < PMC_HW_SLOT_COUNT; ++slot)
        pmc_clear(slot);
}

static void pmc_capture_hart(u32 hart) {
    volatile u32 *scratch = (volatile u32 *)FP32_TCDM_PMC_SCRATCH;

    scratch[3 * hart + 0] = pmc_read(PMC_RETIRED_BASE + hart);
    scratch[3 * hart + 1] = pmc_read(PMC_ICACHE_HIT_BASE + hart);
    scratch[3 * hart + 2] = pmc_read(PMC_ICACHE_MISS_BASE + hart);
}

static void pmc_publish(u32 kernel) {
    const volatile u32 *scratch =
        (const volatile u32 *)FP32_TCDM_PMC_SCRATCH;
    u32 retired0 = scratch[0];
    u32 hit0 = scratch[1];
    u32 miss0 = scratch[2];
    u32 retired1 = FP32_WORKER_COUNT > 1 ? scratch[3] : 0;
    u32 hit1 = FP32_WORKER_COUNT > 1 ? scratch[4] : 0;
    u32 miss1 = FP32_WORKER_COUNT > 1 ? scratch[5] : 0;

    MMIO32(JOB_ADDR + FP32_PMC_VALUES_OFFSET +
           4 * FP32_PMC_VALUE_RETIRED_TOTAL) = retired0 + retired1;
    MMIO32(JOB_ADDR + FP32_PMC_VALUES_OFFSET +
           4 * FP32_PMC_VALUE_TCDM_CONGESTED) =
        pmc_read(FP32_PMC_CNT_TCDM_CONGESTED);
    MMIO32(JOB_ADDR + FP32_PMC_VALUES_OFFSET +
           4 * FP32_PMC_VALUE_ICACHE_HIT_TOTAL) = hit0 + hit1;
    MMIO32(JOB_ADDR + FP32_PMC_VALUES_OFFSET +
           4 * FP32_PMC_VALUE_ICACHE_MISS_TOTAL) = miss0 + miss1;
    MMIO32(JOB_ADDR + FP32_PMC_VALUES_OFFSET +
           4 * FP32_PMC_VALUE_KERNEL) = kernel;
    MMIO32(JOB_ADDR + FP32_PMC_VALUES_OFFSET +
           4 * FP32_PMC_VALUE_RETIRED_HART0) = retired0;
    MMIO32(JOB_ADDR + FP32_PMC_VALUES_OFFSET +
           4 * FP32_PMC_VALUE_RETIRED_HART1) = retired1;
    MMIO32(JOB_ADDR + FP32_PMC_VALUES_OFFSET +
           4 * FP32_PMC_VALUE_ICACHE_HIT_HART0) = hit0;
    MMIO32(JOB_ADDR + FP32_PMC_VALUES_OFFSET +
           4 * FP32_PMC_VALUE_ICACHE_HIT_HART1) = hit1;
    MMIO32(JOB_ADDR + FP32_PMC_VALUES_OFFSET +
           4 * FP32_PMC_VALUE_ICACHE_MISS_HART0) = miss0;
    MMIO32(JOB_ADDR + FP32_PMC_VALUES_OFFSET +
           4 * FP32_PMC_VALUE_ICACHE_MISS_HART1) = miss1;
    MMIO32(JOB_ADDR + FP32_PMC_VALUES_OFFSET +
           4 * FP32_PMC_VALUE_TCDM_ACCESSED) =
        pmc_read(FP32_PMC_CNT_TCDM_ACCESSED);
    MMIO32(JOB_ADDR + FP32_PMC_VALUES_OFFSET +
           4 * FP32_PMC_VALUE_WORKER_COUNT) = FP32_WORKER_COUNT;
    MMIO32(JOB_ADDR + FP32_PMC_VALUES_OFFSET +
           4 * FP32_PMC_VALUE_RESERVED) = 0;
    MMIO32(JOB_ADDR + FP32_PMC_COUNT_OFFSET) = FP32_PMC_VALUE_COUNT;
    fence_rw();
    MMIO32(JOB_ADDR + FP32_PMC_MAGIC_OFFSET) = FP32_PMC_MAGIC;
}

/* Byte copy from the shared RAM into TCDM. Word-wise because every operand is
 * a 4-byte float and both regions are word aligned by construction.
 *
 * Batched deliberately. The obvious one-word loop
 *
 *     for (i = 0; i < words; ++i) dst[i] = src[i];
 *
 * costs 580 ns per word measured on 2026-08-06, which is ~9 cycles at 15 MHz:
 * a load-use stall. Snitch is in-order and the window read has to come back
 * across the narrow port before the store can issue, so the loop spends almost
 * all its time waiting with one transaction in flight.
 *
 * Issuing STAGE_UNROLL loads before consuming any of them lets the LSU keep
 * several outstanding -- the core only stalls at the first *use*, by which time
 * the rest are already travelling. Both pointers stay volatile, so the compiler
 * must emit the loads and stores in the order written; the batching is the
 * source-level transformation, not something the optimiser is trusted to find.
 *
 * STAGE_UNROLL is a knob on purpose. If the gain saturates below 8 that bounds
 * how many outstanding loads this LSU sustains, which is worth knowing before
 * anyone prices a DMA against the same path. */
#ifndef STAGE_UNROLL
#define STAGE_UNROLL 8
#endif

__attribute__((noinline))
static void stage_words(volatile u32 *dst, const volatile u32 *src, u32 words) {
    u32 i = 0;
    u32 t[STAGE_UNROLL];

    for (; i + STAGE_UNROLL <= words; i += STAGE_UNROLL) {
#pragma unroll
        for (u32 j = 0; j < STAGE_UNROLL; ++j)
            t[j] = src[i + j];
#pragma unroll
        for (u32 j = 0; j < STAGE_UNROLL; ++j)
            dst[i + j] = t[j];
    }
    for (; i < words; ++i)
        dst[i] = src[i];
}

/* C is an accumulator that every kernel in fp32_gemm.c reads before it writes,
 * so it must be initialised -- but when the host promises it is zero there is
 * no reason to carry those zeros across the window. These stores go straight to
 * TCDM, so unlike stage_words there is no load to stall on and no reason to
 * batch. See FP32_JOB_FLAG_C_ZERO in fp32_job_abi.h. */
__attribute__((noinline))
static void zero_words(volatile u32 *dst, u32 words) {
    u32 i = 0;

    /* Unrolled for the same reason stage_words is, though not the same cause.
     * There is no load to stall on here; the volatile store simply cannot be
     * hoisted or vectorised, so a plain loop spends store/add/cmp/branch on
     * every word. Measured at 293 ns per word -- 4.4 cycles at 15 MHz -- which
     * ate most of what skipping the C upload was supposed to save. */
    for (; i + STAGE_UNROLL <= words; i += STAGE_UNROLL) {
#pragma unroll
        for (u32 j = 0; j < STAGE_UNROLL; ++j)
            dst[i + j] = 0;
    }
    for (; i < words; ++i)
        dst[i] = 0;
}

__attribute__((noinline))
static void stage_expanded_fp32(volatile u32 *dst,
                                const volatile u32 *src, u32 words) {
    u32 i = 0;
    u32 t[STAGE_UNROLL];

    for (; i + STAGE_UNROLL <= words; i += STAGE_UNROLL) {
#pragma unroll
        for (u32 j = 0; j < STAGE_UNROLL; ++j)
            t[j] = src[i + j];
#pragma unroll
        for (u32 j = 0; j < STAGE_UNROLL; ++j) {
            dst[2 * (i + j)] = t[j];
            dst[2 * (i + j) + 1] = 0;
        }
    }
    for (; i < words; ++i) {
        dst[2 * i] = src[i];
        dst[2 * i + 1] = 0;
    }
}

static u32 validate(u32 *m_out, u32 *n_out, u32 *k_out, u32 *reps_out,
                    u32 *kernel_out) {
    if (JOB32(FP32_JOB_MAGIC_OFFSET) != FP32_JOB_MAGIC)
        return FP32_STATUS_BAD_MAGIC;
    if (JOB32(FP32_JOB_VERSION_OFFSET) != FP32_JOB_ABI_VERSION)
        return FP32_STATUS_BAD_VERSION;
    if (JOB32(FP32_JOB_OPERATION_OFFSET) != FP32_JOB_OP_GEMM)
        return FP32_STATUS_BAD_OPERATION;

    u32 m = JOB32(FP32_JOB_M_OFFSET);
    u32 n = JOB32(FP32_JOB_N_OFFSET);
    u32 k = JOB32(FP32_JOB_K_OFFSET);
    u32 reps = JOB32(FP32_JOB_REPETITIONS_OFFSET);

    if (m == 0 || n == 0 || k == 0 || k > FP32_JOB_MAX_K)
        return FP32_STATUS_BAD_DIMENSIONS;
    if (m * k > FP32_JOB_MAX_A_ELEMENTS || k * n > FP32_JOB_MAX_B_ELEMENTS ||
        m * n > FP32_JOB_MAX_C_ELEMENTS)
        return FP32_STATUS_BAD_DIMENSIONS;
    if (reps == 0 || reps > FP32_JOB_MAX_REPETITIONS)
        return FP32_STATUS_BAD_REPETITIONS;

    if (JOB32(FP32_JOB_A_OFFSET) != FP32_JOB_A_DATA_OFFSET ||
        JOB32(FP32_JOB_B_OFFSET) != FP32_JOB_B_DATA_OFFSET ||
        JOB32(FP32_JOB_C_OFFSET) != FP32_JOB_C_DATA_OFFSET)
        return FP32_STATUS_BAD_LAYOUT;

    u32 kernel = JOB32(FP32_JOB_FLAGS_OFFSET) & FP32_JOB_FLAG_KERNEL_MASK;

    *m_out = m; *n_out = n; *k_out = k; *reps_out = reps;
    *kernel_out = kernel;
    return FP32_STATUS_OK;
}

void fp32_worker_main(unsigned hartid) {
    for (;;) {
        while (MMIO32(DOORBELL_ADDR) == 0)
            ;

        if (hartid == 0) {
            u32 m = 0, n = 0, k = 0, reps = 0, kernel = 0;
            u32 status = validate(&m, &n, &k, &reps, &kernel);

            JOB32(FP32_JOB_STATUS_OFFSET) = status;
            if (status == FP32_STATUS_OK) {
                const volatile u32 *a_src =
                    (const volatile u32 *)(JOB_ADDR + FP32_JOB_A_DATA_OFFSET);
                const volatile u32 *b_src =
                    (const volatile u32 *)(JOB_ADDR + FP32_JOB_B_DATA_OFFSET);
                const volatile u32 *c_src =
                    (const volatile u32 *)(JOB_ADDR + FP32_JOB_C_DATA_OFFSET);

                /* The SSR kernels read only the expanded operands -- see the
                 * dispatch below, where a and b resolve to FP32_TCDM_A/B_EXPANDED
                 * for both of them. Staging the packed copies as well re-reads A
                 * and B from the window for nothing, and the window is the
                 * expensive resource: 512 extra accesses measured at 340.9 us
                 * per job on 2026-08-06, twice the entire SSR compute time.
                 * The probe kernel does consume the packed form, so this is
                 * conditional rather than a deletion. */
                u32 ssr_expanded = (kernel == FP32_JOB_KERNEL_SSR_FREP ||
                                    kernel == FP32_JOB_KERNEL_SSR_DM2);
                if (ssr_expanded) {
                    stage_expanded_fp32(
                        (volatile u32 *)FP32_TCDM_A_EXPANDED, a_src, m * k);
                    stage_expanded_fp32(
                        (volatile u32 *)FP32_TCDM_B_EXPANDED, b_src, k * n);
                } else {
                    stage_words((volatile u32 *)FP32_TCDM_A, a_src, m * k);
                    stage_words((volatile u32 *)FP32_TCDM_B, b_src, k * n);
                }
                /* 256 words for a 16x16x16 job, written by the host and read
                 * back out here, to communicate a value both sides know. */
                if (JOB32(FP32_JOB_FLAGS_OFFSET) & FP32_JOB_FLAG_C_ZERO)
                    zero_words((volatile u32 *)FP32_TCDM_C, m * n);
                else
                    stage_words((volatile u32 *)FP32_TCDM_C, c_src, m * n);
                pmc_prepare();
                JOB32(FP32_JOB_STATE_OFFSET) = FP32_JOB_STATE_RUNNING;
            } else {
                JOB32(FP32_JOB_STATE_OFFSET) = FP32_JOB_STATE_ERROR;
            }
            fence_rw();
        }

        /* Hart 0 has validated and staged the job before either worker reads it. */
        hw_barrier();

        if (JOB32(FP32_JOB_STATUS_OFFSET) == FP32_STATUS_OK) {
            u32 m = JOB32(FP32_JOB_M_OFFSET);
            u32 n = JOB32(FP32_JOB_N_OFFSET);
            u32 k = JOB32(FP32_JOB_K_OFFSET);
            u32 reps = JOB32(FP32_JOB_REPETITIONS_OFFSET);
            u32 kernel =
                JOB32(FP32_JOB_FLAGS_OFFSET) & FP32_JOB_FLAG_KERNEL_MASK;
            u32 row_begin = (m * hartid) / FP32_WORKER_COUNT;
            u32 row_end = (m * (hartid + 1)) / FP32_WORKER_COUNT;
            u32 local_m = row_end - row_begin;
            u32 start = 0;

            if (hartid == 0)
                start = read_mcycle();
            hw_barrier();

            if (kernel == FP32_JOB_KERNEL_SSR_PROBE) {
                if (hartid == 0)
                    fp32_ssr_stream_probe(
                        (const float *)FP32_TCDM_A,
                        (const float *)FP32_TCDM_B,
                        (float *)FP32_TCDM_C);
            } else if (local_m != 0) {
                /*
                 * A hart with no rows must not call a kernel. With M = 1, hart
                 * 0 gets local_m = 0; the SSR kernels would still arm their
                 * streams with an outer bound of local_m - 1 = 0xffffffff and
                 * consume nothing, leaving them live. The resident worker keeps
                 * that state, so the hart's NEXT job read stale stream data:
                 * wrong rows, then a hang (found by labs/lab0, 2026-12-01; the
                 * benchmarks only ever used M = 16). Reopening the device hid
                 * it, because release stops the cluster.
                 *
                 * Both SSR variants consume the 8-byte expanded operands. */
                u32 ssr = (kernel == FP32_JOB_KERNEL_SSR_FREP ||
                           kernel == FP32_JOB_KERNEL_SSR_DM2);

                float *a = (float *)(ssr
                    ? FP32_TCDM_A_EXPANDED + 8 * row_begin * k
                    : FP32_TCDM_A + 4 * row_begin * k);
                float *b = (float *)(ssr
                    ? FP32_TCDM_B_EXPANDED : FP32_TCDM_B);
                float *c = (float *)(FP32_TCDM_C + 4 * row_begin * n);

                if (kernel == FP32_JOB_KERNEL_SSR_DM2 &&
                    fp32_gemm_dual_a_applies(local_m, n, k))
                    fp32_gemm_ssr_frep_dm2(local_m, n, k, a, b, c, reps);
                else if (ssr)
                    fp32_gemm_ssr_frep(local_m, n, k, a, b, c, reps);
                else
                    fp32_gemm_baseline(local_m, n, k, a, b, c, reps);
            }

            /* Each hart snapshots its own counters before waiting for its peer. */
            pmc_capture_hart(hartid);
            hw_barrier();

            if (hartid == 0) {
                u32 end = read_mcycle();
                JOB32(FP32_JOB_CYCLES_LO_OFFSET) = end - start;
                JOB32(FP32_JOB_CYCLES_HI_OFFSET) = 0;
                pmc_publish(kernel);
                stage_words(
                    (volatile u32 *)(JOB_ADDR + FP32_JOB_C_DATA_OFFSET),
                    (const volatile u32 *)FP32_TCDM_C, m * n);
                fence_rw();
                JOB32(FP32_JOB_STATE_OFFSET) = FP32_JOB_STATE_DONE;
                fence_rw();
                MMIO32(COMPLETION_ADDR) = FP32_JOB_COMPLETION;
            }
        } else if (hartid == 0) {
            MMIO32(COMPLETION_ADDR) = FP32_JOB_COMPLETION;
        }

        while (MMIO32(DOORBELL_ADDR) != 0)
            ;
        hw_barrier();
    }
}
