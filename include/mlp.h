/*
 * Tiled MNIST MLP inference over the FP32 GEMM job ABI.
 *
 * This exists to answer a question the GEMM benchmark structurally cannot.
 * Every SSR, FREP and dual-A result in this project was measured at
 * repetitions up to 64: the same shape, submitted once, executed sixty-four
 * times. That amortises the per-job fixed cost, and it is not what a real
 * workload does. A real workload runs each distinct shape once.
 *
 * Measurements at 16x16x16 already show what that costs,
 * and it is worth stating here so this file is not read as expecting the wrong
 * thing:
 *
 *     device cycles, v1 vs baseline    6.08x at reps=1,  6.26x at reps=64
 *     end to end,    v1 vs baseline    1.28x at reps=1,  5.49x at reps=64
 *
 * The kernel speed-up does NOT shrink under de-amortisation. It is real and it
 * survives. What collapses is the speed-up an application can observe, because
 * per job the cluster spends 175 us computing and 1,778 us on fixed cost that
 * no kernel improvement touches.
 *
 * So this workload is not here to check whether SSR and FREP work. They do.
 * It is here to measure what fraction of their benefit an application can
 * actually reach, on a real network rather than a synthetic shape, and to
 * break that 1,778 us into pieces specific enough to act on.
 *
 *
 * WHY THE BATCH IS THE N DIMENSION
 *
 * Single-sample inference is a matrix-vector product. y = W.x has N = 1, and
 * fp32_gemm_ssr_frep opens with
 *
 *     if (n % unroll != 0) { ...serial...; return; }        unroll = 8
 *
 * so every job would fall to the serial kernel and the workload would measure
 * none of SSR, FREP or dual-A. Batching sixteen samples and holding the input
 * as x[IN_DIM][BATCH] makes the batch the N dimension, N = 16, and puts every
 * job on the streaming path. Batching here is a correctness requirement for
 * the comparison, not a throughput trick.
 *
 *
 * THE TILE SHAPE IS FORCED
 *
 * Four constraints, from fp32_job_abi.h and fp32_gemm.h:
 *
 *     M*K <= 256        A region of the 4 KiB window
 *     K*N <= 256        B region
 *     M*N <= 448        C region
 *     N % 8 == 0        or the serial fallback above
 *     M % 2 == 0 && K >= 16     or fp32_gemm_dual_a_applies() gates dual-A out
 *
 * With N = 16 fixed by the batch, K*N <= 256 gives K <= 16, and M*K <= 256
 * then gives M <= 16. K >= 16 forces K = 16 exactly. So the tile is
 * (M, N, K) = (16, 16, 16), and it is the only shape that satisfies every
 * constraint simultaneously. M*N = 256 <= 448 holds with room.
 *
 * 784 = 49*16 and 64 = 4*16 divide exactly, so there are no partial tiles.
 * The output layer has M = 10, which is under 16 and even, so it stays on the
 * dual-A path with a single M tile.
 *
 *     layer 1   C[64][16] += W1[64][784] . X[784][16]
 *               (64/16) x (784/16) = 4 x 49 = 196 jobs
 *     layer 2   C[10][16] += W2[10][64]  . H[64][16]
 *               1 x (64/16)        =     4 jobs
 *                                        -------
 *                                        200 jobs per batch of 16
 *
 * 12.5 offload round-trips per classified digit. Whether that is dominated by
 * the round-trip, by staging into TCDM, or by the kernel is exactly what the
 * instrumentation below is for, and nobody currently knows the answer.
 *
 *
 * ACCUMULATION AND BIT-EXACTNESS
 *
 * The device kernel accumulates C += A.B across `repetitions` within a single
 * job, but the driver zeroes the device-side C region before every job
 * (snitch_job.c, the c_count loop in h6_prepare_job) and never uploads the
 * caller's C. So a job returns A.B, not C + A.B, and k-tiling cannot work by
 * handing the running partial sum back as C.
 *
 * The Snitch backend therefore accumulates on the host: submit the tile, read
 * the product, add it into C. That keeps mlp_gemm_fn's contract identical for
 * both backends, needs no driver change, and costs M*N = 256 float adds per
 * job -- negligible beside a round-trip, and counted anyway, in `accum_ns`.
 * Like the A-tile pack it is a cost of this ABI rather than of the device, and
 * it is reported as such instead of being folded into the kernel time.
 *
 * (Uploading C instead would be a small driver change, but it would add 448
 * register writes to the upload path of every job and so move the prepare_ns
 * of the already-published I-series measurements. Not worth it before the
 * breakdown says the upload path matters.)
 *
 * Bit-exactness against a host reference is NOT expected here and must not be
 * asserted. The eight-accumulator kernel sums in a different order than a
 * naive triple loop, and floating-point addition is not associative. The GEMM
 * benchmark could demand bit-exactness because it used small integers held as
 * floats, every partial sum exactly representable; real trained weights are
 * not. Verification is therefore:
 *
 *     argmax agreement      must be 100% -- this is the application claim
 *     max relative error    reported, not thresholded
 *
 * Reporting the error rather than hiding it behind a tolerance is deliberate:
 * a streaming or addressing bug would show up as a large error long before it
 * flipped a classification.
 *
 * For scale: on the host, a backend that only reproduces the ABI's zero-C
 * behaviour -- summing each k-tile in isolation and adding the tile total into
 * C, rather than running one accumulator across all 49 tiles -- already
 * differs from the triple loop by 5.8e-5 relative, with argmax unchanged on
 * all 64 samples. That is the floor. A device result near it is reordering; a
 * device result orders of magnitude above it is a bug.
 */
#ifndef MLP_H
#define MLP_H

#include "mlp_weights.h"

/* The tile shape derived above. Asserted at compile time in mlp_common.c. */
#define MLP_TILE_M      16
#define MLP_TILE_N      MLP_BATCH
#define MLP_TILE_K      16

#define MLP_L1_M_TILES  (MLP_HIDDEN / MLP_TILE_M)   /* 4  */
#define MLP_L1_K_TILES  (MLP_IN_DIM / MLP_TILE_K)   /* 49 */
#define MLP_L2_K_TILES  (MLP_HIDDEN / MLP_TILE_K)   /* 4  */

#define MLP_L1_JOBS     (MLP_L1_M_TILES * MLP_L1_K_TILES)
#define MLP_L2_JOBS     (1 * MLP_L2_K_TILES)
#define MLP_JOBS_PER_BATCH (MLP_L1_JOBS + MLP_L2_JOBS)

#define MLP_NUM_BATCHES (MLP_SAMPLES / MLP_BATCH)

/*
 * The GEMM backend. One call computes C[m][n] += A[m][k] . B[k][n], all
 * row-major, which is the semantics fp32_gemm_ssr_frep already implements and
 * the semantics the host reference must reproduce.
 *
 * Two implementations exist against this signature and the forward pass does
 * not know which it is calling:
 *
 *     mlp_gemm_reference   plain C, runs anywhere -- host ARM, and later
 *                          CV32E40P without modification
 *     mlp_gemm_snitch      one offload round-trip through /dev/snitch_job
 *
 * Keeping the forward pass expressed purely in terms of this signature is what
 * makes the cross-core comparison a comparison of the same workload rather
 * than of two separately written programs.
 */
typedef void (*mlp_gemm_fn)(unsigned m, unsigned n, unsigned k,
                            const float *a, const float *b, float *c);

/* Per-phase accounting, summed over every job in a forward pass.
 *
 * The split matters because an end-to-end number compares the offload ABI, not
 * the cores. `device_cycles` is what the cluster itself reports through the
 * descriptor and is the only figure comparable against another RISC-V core;
 * everything else is what it costs to *use* the accelerator. Both get
 * reported, and the gap between them is the actual finding.
 *
 * The field names mirror struct i2_matmul_job so the mapping to the driver is
 * one-to-one and nothing is silently re-derived:
 *
 *     preflight   waiting for the worker to go idle
 *     prepare     marshalling operands into the 4 KiB window   <- upload
 *     device      doorbell to completion                       <- execute
 *       irq         doorbell to the interrupt firing
 *       wakeup      interrupt to this thread being scheduled
 *       complete    wake to the worker releasing the window
 *     collect     reading C back out                           <- readback
 *     driver      total time inside the ioctl
 *
 * device_ns is split three ways because that is where the unexplained cost
 * lives. Earlier benchmark data showed device_ns exceeding the actual compute time by a constant 991 us on
 * the SSR kernels and 650 us on the baseline, at every repetition count. The
 * gap is fixed per job, so at repetitions = 64 it hides inside a 10.8 ms
 * compute and at repetitions = 1 it is 5.7x the compute. Whether it is the
 * firmware staging operands into TCDM (it would show up in irq_ns) or Linux
 * wake latency (wakeup_ns) decides whether it is fixable at all, and no
 * committed CSV carries those two columns. This one does.
 *
 * `pack_ns` and `accum_ns` are measured by this client, not the driver:
 * gathering a strided A tile into a contiguous buffer before the ioctl is
 * issued, and adding the returned product into C afterwards. Both belong to
 * the ABI rather than to the device, and neither would go away if the window
 * were widened.
 *
 * wall_ns - driver_ns is syscall and client overhead.
 */
struct mlp_profile {
    unsigned long jobs;
    unsigned long device_cycles;
    unsigned long pack_ns;
    unsigned long accum_ns;
    unsigned long preflight_ns;
    unsigned long prepare_ns;
    unsigned long device_ns;
    unsigned long irq_ns;
    unsigned long wakeup_ns;
    unsigned long complete_ns;
    unsigned long collect_ns;
    unsigned long driver_ns;
    unsigned long wall_ns;
};

/*
 * One forward pass over a batch of MLP_BATCH samples.
 *
 *   x       [MLP_IN_DIM][MLP_BATCH]  column-major-by-sample, pixel/255
 *   logits  [MLP_OUT_DIM][MLP_BATCH] written, not accumulated
 *
 * Scratch for the hidden activations is caller-owned so that this stays free
 * of any allocator, which the nolibc clients do not have.
 */
void mlp_forward(mlp_gemm_fn gemm,
                 const float *x,
                 float *hidden,          /* [MLP_HIDDEN][MLP_BATCH] */
                 float *logits);

/* Portable reference GEMM. Deliberately the most obvious triple loop: it is
 * the cross-core baseline, so it must not contain any tuning that would be
 * unavailable on the core it is being compared against. */
void mlp_gemm_reference(unsigned m, unsigned n, unsigned k,
                        const float *a, const float *b, float *c);

/*
 * Optional timing hook for the A-tile pack.
 *
 * The pack happens inside mlp_forward, so a backend cannot time it from
 * outside. Rather than duplicate the tiling loops in the client, mlp_common.c
 * calls mlp_clock_ns around each pack when it is non-NULL and adds the delta
 * into mlp_pack_ns. Left NULL -- as the host reference and the CV32E40P port
 * leave it -- the cost is one null test per job and no clock is required.
 */
extern unsigned long (*mlp_clock_ns)(void);
extern unsigned long mlp_pack_ns;

/* argmax over each column of logits[MLP_OUT_DIM][MLP_BATCH]. */
void mlp_argmax(const float *logits, unsigned char *out);

#endif /* MLP_H */
