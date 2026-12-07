#ifndef FP32_GEMM_H
#define FP32_GEMM_H

/*
 * The two GEMM kernels under comparison.
 *
 * Both compute the same thing: C[m][n] = sum over k of A[m][k] * B[k][n],
 * accumulating into C, with A row-major (lda = K) and B row-major (ldb = N).
 *
 * The baseline is upstream's gemm_fp64_baseline (sw/blas/gemm/src/gemm.h:24)
 * retyped to float. Upstream ships no fp32 baseline, only fp64, and this
 * cluster is rv32imaf with .RVD(1'b0), so the double version would trap.
 *
 * The SSR/FREP variant preserves upstream's mechanism but uses scalar FP32
 * operations. This cluster's SSR data path is 64 bits wide, so the worker
 * stages each scalar operand into the low half of an 8-byte TCDM slot.
 *
 * The inner loop is the whole point of the experiment:
 *
 *   baseline    flw, flw, fmadd.s, addi, addi, addi, bnez   ~7 instr / MAC
 *   ssr+frep    fmadd.s                                     ~1 instr / MAC
 *
 * RETIRED_INSTR from the cluster performance counters measures this directly,
 * independent of any cycle-count effect.
 */

#include <stddef.h>

void fp32_gemm_baseline(unsigned m, unsigned n, unsigned k,
                        const float *a, const float *b, float *c,
                        unsigned repetitions);

void fp32_gemm_ssr_frep(unsigned m, unsigned n, unsigned k,
                        const float *a, const float *b, float *c,
                        unsigned repetitions);

/*
 * Dual-A variant: two rows of C per FREP body, A rows carried on ft0 and ft2 so
 * each streamed B word feeds two MACs. Cuts TCDM reads per MAC from 1.125 to
 * 0.625, targeting the bank congestion that accounts for 85% of the gap between
 * the measured 1.240 cycles per MAC and the FPU's floor of 1.0.
 *
 * Falls back to fp32_gemm_ssr_frep when m is odd or n is not a multiple of the
 * unroll.
 */
void fp32_gemm_ssr_frep_dm2(unsigned m, unsigned n, unsigned k,
                            const float *a, const float *b, float *c,
                            unsigned repetitions);

/*
 * Whether the dual-A kernel is worth running for this shape.
 *
 * m even and n % 8 == 0 are what the streams can express. The k bound is
 * measured: the FREP body is 16 instructions running exactly k trips, so k
 * decides whether the third streamer's setup is repaid.
 *
 * The bound stays at k >= 16, but not for the original reason. Hoisting the
 * invariant streamer configuration out of the repetition loop cut the third
 * mover's per-pass cost from ~8 scfgwi to one, which did move the crossover:
 * with that change 16x16x8 went from break-even to -1.26% and 8x8x8 to +0.10%,
 * which argued for k >= 8.
 *
 * Lowering the bound was tried and rejected. Changing the constant from 4 to 8
 * grew the image by 8 bytes and cost variant 3 a uniform +458 cycles at 64
 * repetitions -- variant 1 was cycle-identical across the same two builds -- so
 * the k = 8 result moves between +0.10% and +0.97% depending only on code
 * layout. The k >= 16 gains (3.0% to 4.6%) reproduced across both builds; the
 * k = 8 ones did not. A bound that is worth under 1% and flips sign with an
 * unrelated 8-byte change is not measured, it is noise.
 *
 * The worker calls this before dispatching so a gated-out shape takes exactly
 * the variant 1 path, with no extra call and no extra test. Without that, tiny
 * jobs paid a ~72 cycle constant, which is nothing on a real job and +30% on a
 * 218-cycle one.
 */
static inline int fp32_gemm_dual_a_applies(unsigned m, unsigned n, unsigned k) {
    return (m % 2 == 0) && (n % 8 == 0) && (k >= 16);
}

void fp32_ssr_stream_probe(const float *a, const float *b, float *out);

#endif
