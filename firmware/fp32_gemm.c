/*
 * The two GEMM kernels under comparison.
 *
 * Both compute C += A * B with A row-major (lda = K) and B row-major (ldb = N),
 * repeated `repetitions` times so the fixed setup cost amortises the way the
 * INT8 benchmark's repetition sweep did.
 *
 * Sources:
 *   baseline   upstream gemm_fp64_baseline, sw/blas/gemm/src/gemm.h:24,
 *              retyped to float
 *   ssr_frep   upstream gemm_fp64_opt, gemm.h:70, retyped to float
 *
 * The FP64 optimised kernel is the right template, not gemm_fp32_opt. Upstream's
 * fp32 variant uses v2f32 and vfmul.s, which need the xfvec extension; this
 * cluster is built with xfvec false, so those instructions would not decode.
 * gemm_fp64_opt is scalar -- eight independent accumulators and fmadd.d -- so
 * retyping it to fmadd.s gives a scalar FP32 kernel that this hardware runs.
 *
 * Strides do NOT drop from 8 bytes to 4. The 64-bit SSR address generator masks
 * every stride to the word width, so a 4-byte FP32 stride masks to zero. The
 * worker expands each FP32 operand into the low half of an 8-byte TCDM slot
 * instead, which means upstream's 8-byte stride arithmetic carries over
 * unchanged even though the FPU is consuming scalar FP32.
 */

#include "fp32_gemm.h"
#include "fp32_ssr.h"

/*
 * Ordinary triple loop. No SSR, no FREP; the compiler emits explicit loads,
 * pointer arithmetic and a branch, which is exactly the ~7-instructions-per-MAC
 * the experiment is measuring against.
 */
void fp32_gemm_baseline(unsigned m, unsigned n, unsigned k,
                        const float *a, const float *b, float *c,
                        unsigned repetitions) {
    for (unsigned r = 0; r < repetitions; ++r) {
        for (unsigned i = 0; i < m; ++i) {
            for (unsigned j = 0; j < n; ++j) {
                float acc = c[i * n + j];
                for (unsigned p = 0; p < k; ++p)
                    acc += a[i * k + p] * b[p * n + j];
                c[i * n + j] = acc;
            }
        }
    }
}

/*
 * Observe the simplest possible SSR behavior before debugging the GEMM loop.
 * DM0 and DM1 each stream eight consecutive FP32 words. The raw bits consumed
 * through ft0 and ft1 are returned interleaved in out[]:
 *
 *   out = {A[0], B[0], A[1], B[1], ... A[7], B[7]}
 *
 * This uses neither FREP nor multidimensional strides, so a failure isolates
 * the problem to basic data-mover setup or FP-register mapping.
 */
void fp32_ssr_stream_probe(const float *a, const float *b, float *out) {
    unsigned *raw = (unsigned *)out;

    /*
     * This cluster has a 64-bit SSR data path, so address strides are masked to
     * 8-byte alignment. Stream every other FP32 element to verify advancement;
     * the scalar GEMM's former 4-byte stride was masked to zero.
     */
    fp32_ssr_loop_1d_dm0(8, 2 * sizeof(float));
    fp32_ssr_loop_1d_dm1(8, 2 * sizeof(float));
    fp32_ssr_repeat_dm0(1);
    fp32_ssr_repeat_dm1(1);
    fp32_ssr_read_dm0_1d(a);
    fp32_ssr_read_dm1_1d(b);

    raw[16] = FP32_SSR_READ_CFG(FP32_SSR_REG_BOUNDS, FP32_SSR_DM0);
    raw[17] = FP32_SSR_READ_CFG(FP32_SSR_REG_STRIDES, FP32_SSR_DM0);
    raw[18] = FP32_SSR_READ_CFG(FP32_SSR_REG_REPEAT, FP32_SSR_DM0);
    raw[19] = FP32_SSR_READ_CFG(FP32_SSR_REG_RPTR + FP32_SSR_1D,
                                FP32_SSR_DM0);
    raw[20] = FP32_SSR_READ_CFG(FP32_SSR_REG_BOUNDS, FP32_SSR_DM1);
    raw[21] = FP32_SSR_READ_CFG(FP32_SSR_REG_STRIDES, FP32_SSR_DM1);
    raw[22] = FP32_SSR_READ_CFG(FP32_SSR_REG_REPEAT, FP32_SSR_DM1);
    raw[23] = FP32_SSR_READ_CFG(FP32_SSR_REG_RPTR + FP32_SSR_1D,
                                FP32_SSR_DM1);
    fp32_ssr_enable();

    asm volatile("fmv.w.x fa0, zero" ::: "fa0");
    for (unsigned i = 0; i < 8; ++i) {
        unsigned a_bits, b_bits;
        asm volatile(
            "fadd.s fa1, ft0, fa0\n"
            "fadd.s fa2, ft1, fa0\n"
            "fmv.x.w %[a_bits], fa1\n"
            "fmv.x.w %[b_bits], fa2\n"
            : [ a_bits ] "=r"(a_bits), [ b_bits ] "=r"(b_bits)
            :
            : "fa0", "fa1", "fa2", "ft0", "ft1", "ft2", "memory");
        raw[2 * i] = a_bits;
        raw[2 * i + 1] = b_bits;
    }

    fp32_ssr_disable();
    fp32_fpu_fence();
}

/*
 * Scalar FP32 SSR + FREP on a 64-bit streamer, one accumulator.
 *
 * Retained as the fallback for N not divisible by FP32_GEMM_UNROLL, and as the
 * reference for what the unrolled kernel below is worth: every fmadd.s here
 * depends on the previous one, so the FREP body runs at the FPU's dependent
 * latency rather than its throughput.
 */
static void fp32_gemm_ssr_frep_serial(unsigned m, unsigned n, unsigned k,
                                      const float *a, const float *b, float *c,
                                      unsigned repetitions) {
    /*
     * Bounds, strides and repeat counts do not depend on r, so they are written
     * once. Only the pointer writes re-arm the stream, and those must stay in
     * the loop. See the comment on the same hoist in fp32_gemm_ssr_frep.
     */
    fp32_ssr_loop_3d(k, n, m, 8, 0, 8 * k);
    fp32_ssr_loop_3d_dm1(k, n, m, 8 * n, 8, 0);
    fp32_ssr_repeat_dm0(1);
    fp32_ssr_repeat_dm1(1);

    for (unsigned r = 0; r < repetitions; ++r) {
        fp32_ssr_read_dm0_3d(a);
        fp32_ssr_read_dm1_3d(b);
        fp32_ssr_enable();

        const unsigned n_frep = k - 1;
        for (unsigned i = 0; i < m; ++i) {
            for (unsigned j = 0; j < n; ++j) {
                float acc = c[i * n + j];
                asm volatile(
                    "frep.o %[n_frep], 1, 0, 0\n"
                    "fmadd.s %[acc], ft0, ft1, %[acc]\n"
                    : [ acc ] "+f"(acc)
                    : [ n_frep ] "r"(n_frep)
                    : "ft0", "ft1", "ft2", "memory");
                c[i * n + j] = acc;
            }
        }

        fp32_ssr_disable();
        fp32_fpu_fence();
    }
}

/*
 * Scalar FP32 SSR + FREP on a 64-bit streamer, eight independent accumulators.
 *
 * This is the structure of upstream gemm_fp64_opt, which the earlier scalar
 * port lost. The distinction matters because it is the difference between
 * measuring the FPU's latency and measuring its throughput.
 *
 * With one accumulator every fmadd.s in the FREP body reads the result of the
 * previous one. The cluster is built with lat_comp_fp32: 1 and
 * fpu_pipe_config: BEFORE, so that dependency cannot be hidden and each MAC
 * costs the full round trip. Eight accumulators give the sequencer eight
 * independent chains to interleave, which is why upstream picks an unroll
 * "at least as high as the FMA delay".
 *
 * The streaming pattern follows from the unroll:
 *
 *   DM0 (A)  3D, bounds (K, N/unroll, M), strides (8, 0, 8*ldA), repeat=unroll
 *            One A element is presented `unroll` times in a row, once per
 *            accumulator; stride 0 on the middle loop reuses the same A row
 *            for every column block; the outer stride walks to the next row.
 *
 *   DM1 (B)  4D, bounds (unroll, K, N/unroll, M), strides (8, 8*ldB, 8*unroll, 0)
 *            Eight consecutive columns, then down one row of B, then on to the
 *            next column block; stride 0 on the outer loop replays all of B for
 *            each row of A.
 *
 * repeat on DM1 must still be written explicitly -- see the comment in
 * fp32_ssr.h. A stale repeat count left by a previous job makes DM1 feed the
 * same B element to all eight accumulators, which produces a C row whose
 * columns are all identical.
 *
 * The 8-byte factors are the expanded-slot stride, not sizeof(double); see the
 * file header.
 */
#define FP32_GEMM_UNROLL 8

void fp32_gemm_ssr_frep(unsigned m, unsigned n, unsigned k,
                        const float *a, const float *b, float *c,
                        unsigned repetitions) {
    const unsigned unroll = FP32_GEMM_UNROLL;

    /*
     * The SSR bounds below cover N/unroll whole column blocks. A leftover
     * partial block would simply not be streamed, so hand those shapes to the
     * serial kernel rather than computing them wrongly. Every measured case is
     * a multiple of 8.
     */
    if (n % unroll != 0) {
        fp32_gemm_ssr_frep_serial(m, n, k, a, b, c, repetitions);
        return;
    }

    const unsigned nb = n / unroll;

    /*
     * The streamer configuration is invariant across repetitions: the shape,
     * the strides and the repeat counts are the same on every pass. Only the
     * RPTR write re-arms a stream and restarts it at element zero, so that is
     * the only thing that has to stay inside the loop.
     *
     * This matters because the config is not one write. Each 3D loop setup is
     * six scfgwi and the 4D one is eight; with the repeat counts that is 16 of
     * the 18 configuration writes per repetition, all of them re-sending values
     * the streamer already holds.
     *
     * Safe because bounds/strides/repeat are sticky config registers, not
     * consumed state. The repeat registers are still written explicitly rather
     * than inherited from a previous job -- see fp32_ssr.h -- they are just
     * written once per call now instead of once per repetition.
     */
    fp32_ssr_loop_3d(k, nb, m, 8, 0, 8 * k);
    fp32_ssr_repeat_dm0(unroll);
    fp32_ssr_loop_4d(unroll, k, nb, m, 8, 8 * n, 8 * unroll, 0);
    fp32_ssr_repeat_dm1(1);

    for (unsigned r = 0; r < repetitions; ++r) {
        fp32_ssr_read_dm0_3d(a);
        fp32_ssr_read_dm1_4d(b);
        fp32_ssr_enable();

        const unsigned n_frep = k - 1;
        for (unsigned i = 0; i < m; ++i) {
            for (unsigned n0 = 0; n0 < nb; ++n0) {
                float *cp = &c[i * n + n0 * unroll];
                float c0 = cp[0], c1 = cp[1], c2 = cp[2], c3 = cp[3];
                float c4 = cp[4], c5 = cp[5], c6 = cp[6], c7 = cp[7];

                asm volatile(
                    "frep.o %[n_frep], 8, 0, 0\n"
                    "fmadd.s %[c0], ft0, ft1, %[c0]\n"
                    "fmadd.s %[c1], ft0, ft1, %[c1]\n"
                    "fmadd.s %[c2], ft0, ft1, %[c2]\n"
                    "fmadd.s %[c3], ft0, ft1, %[c3]\n"
                    "fmadd.s %[c4], ft0, ft1, %[c4]\n"
                    "fmadd.s %[c5], ft0, ft1, %[c5]\n"
                    "fmadd.s %[c6], ft0, ft1, %[c6]\n"
                    "fmadd.s %[c7], ft0, ft1, %[c7]\n"
                    : [ c0 ] "+f"(c0), [ c1 ] "+f"(c1), [ c2 ] "+f"(c2),
                      [ c3 ] "+f"(c3), [ c4 ] "+f"(c4), [ c5 ] "+f"(c5),
                      [ c6 ] "+f"(c6), [ c7 ] "+f"(c7)
                    : [ n_frep ] "r"(n_frep)
                    : "ft0", "ft1", "ft2", "memory");

                cp[0] = c0; cp[1] = c1; cp[2] = c2; cp[3] = c3;
                cp[4] = c4; cp[5] = c5; cp[6] = c6; cp[7] = c7;
            }
        }

        fp32_ssr_disable();
        fp32_fpu_fence();
    }
}

/*
 * Dual-A: two rows of C per FREP body, using the third data mover.
 *
 * Why this exists. The eight-accumulator kernel above measures 1.240 cycles per
 * MAC per worker against a floor of 1.0, and 85% of that overhead is
 * TCDM_CONGESTED. This cluster has four TCDM banks serving two cores, and both
 * workers stream the whole of B. Bank index is (byte_addr >> 3) & 3, and with
 * ldB = N a multiple of 4 that reduces to (column & 3): the two workers walk
 * the same column sequence in lockstep and collide on essentially every B
 * fetch. The fix has to be fewer fetches, not different ones.
 *
 * With two streams the floor is fixed. Per FREP body of U MACs the kernel above
 * fetches one A element (held by repeat = U) and U distinct B elements:
 *
 *     (1 + U) / U reads per MAC   =   1.125 at U = 8
 *
 * and U cannot exceed 16, the FREP sequencer depth
 * (snitch_sequencer.sv: max_inst = inp_qdata_op_i[20 +: $clog2(Depth)],
 * Depth = 16 in this build), so raising U alone bottoms out at 1.0625.
 *
 * The third streamer breaks that. Carry row i on ft0 and row i+1 on ft2, and
 * interleave the body so each B element is consumed twice in a row:
 *
 *     fmadd c0, ft0, ft1, c0     A[i  ][p] * B[p][j+0]
 *     fmadd c8, ft2, ft1, c8     A[i+1][p] * B[p][j+0]   <- same B word
 *     fmadd c1, ft0, ft1, c1     A[i  ][p] * B[p][j+1]
 *     fmadd c9, ft2, ft1, c9     A[i+1][p] * B[p][j+1]
 *     ...
 *
 * ft0 and ft2 are each read 8 times per body and hold one value throughout
 * (repeat = 8). ft1 is read 16 times and advances every second read
 * (repeat = 2), so eight B words serve sixteen MACs:
 *
 *     (1 + 1 + 8) / 16 = 0.625 reads per MAC     1.8x less TCDM traffic
 *
 * The body is exactly 16 instructions, which is exactly the sequencer depth of
 * the deployed bitstream. There is no room for a wider tile on this hardware.
 *
 * Note the tension with the area work: the f2vlt trim removes DM2 as dead
 * hardware. It is dead only for the kernels that existed when that was
 * measured. This kernel and that trim are mutually exclusive.
 *
 * Streams, innermost loop first:
 *
 *   DM0 (A, even row)  3D  bounds (K, N/8, M/2)  strides (8, 0, 8*2*ldA)
 *                          repeat 8, base a
 *   DM2 (A, odd row)   3D  identical, base a + 8*ldA
 *   DM1 (B)            4D  bounds (8, K, N/8, M/2)
 *                          strides (8, 8*ldB, 8*8, 0)   repeat 2, base b
 *
 * Stride 0 on the N/8 loop of DM0 and DM2 replays the same A row for every
 * column block; stride 0 on the M/2 loop of DM1 replays all of B for every row
 * pair. Both are the accumulated-rewind idiom already used above.
 *
 * The 8-byte factors are the expanded-slot stride, not sizeof(double); see the
 * file header.
 */
void fp32_gemm_ssr_frep_dm2(unsigned m, unsigned n, unsigned k,
                            const float *a, const float *b, float *c,
                            unsigned repetitions) {
    const unsigned unroll = FP32_GEMM_UNROLL;

    /*
     * Needs an even row count as well as N divisible by the unroll. A worker
     * handed an odd number of rows, or a shape the streams cannot cover, falls
     * back to the eight-accumulator kernel rather than computing part of C.
     *
     * The k >= 16 gate is measured, not guessed. The FREP body is 16
     * instructions and runs exactly k trips, so k is what decides whether the
     * third streamer's setup -- roughly 8 extra scfgwi per repetition -- is
     * ever repaid. Holding m = n = 8 and sweeping k alone on 2026-08-02:
     *
     *     k =  8   +3.8%    slower
     *     k = 16   -1.3%    faster
     *     k = 32   -2.1%    faster
     *
     * and the control that rules out problem size: 16x16x8 has four times the
     * output elements of 8x8x32 but k = 8, and it measured exactly 0.0%. Size
     * scales the magnitude once the gate is passed (-1.3% at m*n = 64 up to
     * -4.1% at m*n = 256); it does not decide the sign.
     *
     * With this gate the kernel is never slower than variant 1 on any shape
     * measured, rather than losing on 12 of 16.
     */
    if (!fp32_gemm_dual_a_applies(m, n, k)) {
        fp32_gemm_ssr_frep(m, n, k, a, b, c, repetitions);
        return;
    }

    const unsigned nb = n / unroll;
    const unsigned mb = m / 2;

    /* Same hoist as fp32_gemm_ssr_frep, and it saves more here: three streamers
     * means 23 of the 26 configuration writes per repetition are invariant. */
    fp32_ssr_loop_3d(k, nb, mb, 8, 0, 8 * 2 * k);
    fp32_ssr_repeat_dm0(unroll);
    fp32_ssr_loop_3d_dm2(k, nb, mb, 8, 0, 8 * 2 * k);
    fp32_ssr_repeat_dm2(unroll);
    fp32_ssr_loop_4d(unroll, k, nb, mb, 8, 8 * n, 8 * unroll, 0);
    fp32_ssr_repeat_dm1(2);

    for (unsigned r = 0; r < repetitions; ++r) {
        fp32_ssr_read_dm0_3d(a);
        fp32_ssr_read_dm2_3d((const char *)a + 8 * k);
        fp32_ssr_read_dm1_4d(b);

        fp32_ssr_enable();

        const unsigned n_frep = k - 1;
        for (unsigned i2 = 0; i2 < mb; ++i2) {
            for (unsigned n0 = 0; n0 < nb; ++n0) {
                float *cp = &c[(2 * i2) * n + n0 * unroll];
                float *dp = &c[(2 * i2 + 1) * n + n0 * unroll];
                float c0 = cp[0], c1 = cp[1], c2 = cp[2], c3 = cp[3];
                float c4 = cp[4], c5 = cp[5], c6 = cp[6], c7 = cp[7];
                float d0 = dp[0], d1 = dp[1], d2 = dp[2], d3 = dp[3];
                float d4 = dp[4], d5 = dp[5], d6 = dp[6], d7 = dp[7];

                asm volatile(
                    "frep.o %[n_frep], 16, 0, 0\n"
                    "fmadd.s %[c0], ft0, ft1, %[c0]\n"
                    "fmadd.s %[d0], ft2, ft1, %[d0]\n"
                    "fmadd.s %[c1], ft0, ft1, %[c1]\n"
                    "fmadd.s %[d1], ft2, ft1, %[d1]\n"
                    "fmadd.s %[c2], ft0, ft1, %[c2]\n"
                    "fmadd.s %[d2], ft2, ft1, %[d2]\n"
                    "fmadd.s %[c3], ft0, ft1, %[c3]\n"
                    "fmadd.s %[d3], ft2, ft1, %[d3]\n"
                    "fmadd.s %[c4], ft0, ft1, %[c4]\n"
                    "fmadd.s %[d4], ft2, ft1, %[d4]\n"
                    "fmadd.s %[c5], ft0, ft1, %[c5]\n"
                    "fmadd.s %[d5], ft2, ft1, %[d5]\n"
                    "fmadd.s %[c6], ft0, ft1, %[c6]\n"
                    "fmadd.s %[d6], ft2, ft1, %[d6]\n"
                    "fmadd.s %[c7], ft0, ft1, %[c7]\n"
                    "fmadd.s %[d7], ft2, ft1, %[d7]\n"
                    : [ c0 ] "+f"(c0), [ c1 ] "+f"(c1), [ c2 ] "+f"(c2),
                      [ c3 ] "+f"(c3), [ c4 ] "+f"(c4), [ c5 ] "+f"(c5),
                      [ c6 ] "+f"(c6), [ c7 ] "+f"(c7),
                      [ d0 ] "+f"(d0), [ d1 ] "+f"(d1), [ d2 ] "+f"(d2),
                      [ d3 ] "+f"(d3), [ d4 ] "+f"(d4), [ d5 ] "+f"(d5),
                      [ d6 ] "+f"(d6), [ d7 ] "+f"(d7)
                    : [ n_frep ] "r"(n_frep)
                    : "ft0", "ft1", "ft2", "memory");

                cp[0] = c0; cp[1] = c1; cp[2] = c2; cp[3] = c3;
                cp[4] = c4; cp[5] = c5; cp[6] = c6; cp[7] = c7;
                dp[0] = d0; dp[1] = d1; dp[2] = d2; dp[3] = d3;
                dp[4] = d4; dp[5] = d5; dp[6] = d6; dp[7] = d7;
            }
        }

        fp32_ssr_disable();
        fp32_fpu_fence();
    }
}
