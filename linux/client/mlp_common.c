/*
 * Portable tiled MLP forward pass. See include/mlp.h for the tiling
 * derivation and why the batch is the N dimension.
 *
 * Nothing here is Snitch-specific. The whole file compiles unchanged for the
 * host ARM, for the reference backend, and later for CV32E40P -- that is the
 * point, and it is what makes the cross-core numbers a comparison of one
 * workload rather than of two programs that happen to share a name.
 *
 * No allocator, no libc: the clients this links into are -nostdlib.
 */

#include "mlp.h"

/* The tile shape in mlp.h is derived from the ABI limits, not chosen. If any
 * of these fire, the derivation in mlp.h has drifted from fp32_job_abi.h. */
typedef char mlp_tile_fits_a[(MLP_TILE_M * MLP_TILE_K <= 256) ? 1 : -1];
typedef char mlp_tile_fits_b[(MLP_TILE_K * MLP_TILE_N <= 256) ? 1 : -1];
typedef char mlp_tile_fits_c[(MLP_TILE_M * MLP_TILE_N <= 448) ? 1 : -1];
typedef char mlp_tile_streams[(MLP_TILE_N % 8 == 0) ? 1 : -1];
typedef char mlp_tile_dual_a[(MLP_TILE_M % 2 == 0 && MLP_TILE_K >= 16) ? 1 : -1];
typedef char mlp_l1_divides[(MLP_IN_DIM % MLP_TILE_K == 0 &&
                             MLP_HIDDEN % MLP_TILE_M == 0) ? 1 : -1];
typedef char mlp_l2_divides[(MLP_HIDDEN % MLP_TILE_K == 0) ? 1 : -1];
/* The output layer is a single M tile, and M must stay even for dual-A. */
typedef char mlp_l2_m_ok[(MLP_OUT_DIM <= MLP_TILE_M && MLP_OUT_DIM % 2 == 0) ? 1 : -1];

/*
 * A-tile staging.
 *
 * B and C tiles are already contiguous: X is [K][BATCH] and the hidden buffer
 * is [HIDDEN][BATCH], both row-major with the batch innermost, so a K-slice or
 * an M-slice is one unbroken run of floats. A is not -- W1 is [64][784] and a
 * 16x16 tile takes sixteen rows of sixteen floats with a stride of 784 between
 * them -- so it has to be packed before it can be handed to a GEMM that
 * expects [m][k] contiguous.
 *
 * That pack is a real cost of using this ABI and it is reported separately in
 * mlp_pack_ns rather than hidden inside the kernel time. A wider window would
 * not remove it; only a strided-descriptor ABI would.
 */
static float a_tile[MLP_TILE_M * MLP_TILE_K];

unsigned long (*mlp_clock_ns)(void) = 0;
unsigned long mlp_pack_ns = 0;

static void pack_a(const float *src, unsigned src_stride,
                   unsigned rows, unsigned cols) {
    unsigned i, j;
    unsigned long t0 = mlp_clock_ns ? mlp_clock_ns() : 0;

    for (i = 0; i < rows; ++i)
        for (j = 0; j < cols; ++j)
            a_tile[i * cols + j] = src[i * src_stride + j];

    if (mlp_clock_ns) mlp_pack_ns += mlp_clock_ns() - t0;
}

void mlp_gemm_reference(unsigned m, unsigned n, unsigned k,
                        const float *a, const float *b, float *c) {
    unsigned i, j, p;
    for (i = 0; i < m; ++i)
        for (j = 0; j < n; ++j) {
            float acc = c[i * n + j];
            for (p = 0; p < k; ++p)
                acc += a[i * k + p] * b[p * n + j];
            c[i * n + j] = acc;
        }
}

/* Seed an accumulator tile with the bias broadcast across the batch. The GEMM
 * accumulates, so this replaces a separate bias pass: C starts at b and ends
 * at b + W.X. */
static void fill_bias(float *c, const float *bias, unsigned rows, unsigned n) {
    unsigned i, j;
    for (i = 0; i < rows; ++i)
        for (j = 0; j < n; ++j)
            c[i * n + j] = bias[i];
}

static void relu(float *v, unsigned count) {
    unsigned i;
    for (i = 0; i < count; ++i)
        if (v[i] < 0.0f) v[i] = 0.0f;
}

void mlp_forward(mlp_gemm_fn gemm,
                 const float *x,
                 float *hidden,
                 float *logits) {
    unsigned mt, kt;

    /* Layer 1: hidden[HIDDEN][BATCH] = relu(W1 . x + b1) */
    fill_bias(hidden, mlp_b1, MLP_HIDDEN, MLP_BATCH);

    for (mt = 0; mt < MLP_L1_M_TILES; ++mt) {
        const unsigned m0 = mt * MLP_TILE_M;
        for (kt = 0; kt < MLP_L1_K_TILES; ++kt) {
            const unsigned k0 = kt * MLP_TILE_K;
            pack_a(&mlp_w1[m0 * MLP_IN_DIM + k0], MLP_IN_DIM,
                   MLP_TILE_M, MLP_TILE_K);
            gemm(MLP_TILE_M, MLP_BATCH, MLP_TILE_K,
                 a_tile,
                 &x[k0 * MLP_BATCH],
                 &hidden[m0 * MLP_BATCH]);
        }
    }

    relu(hidden, MLP_HIDDEN * MLP_BATCH);

    /* Layer 2: logits[OUT_DIM][BATCH] = W2 . hidden + b2 */
    fill_bias(logits, mlp_b2, MLP_OUT_DIM, MLP_BATCH);

    for (kt = 0; kt < MLP_L2_K_TILES; ++kt) {
        const unsigned k0 = kt * MLP_TILE_K;
        pack_a(&mlp_w2[k0], MLP_HIDDEN, MLP_OUT_DIM, MLP_TILE_K);
        gemm(MLP_OUT_DIM, MLP_BATCH, MLP_TILE_K,
             a_tile,
             &hidden[k0 * MLP_BATCH],
             logits);
    }
}

void mlp_argmax(const float *logits, unsigned char *out) {
    unsigned j, i;
    for (j = 0; j < MLP_BATCH; ++j) {
        unsigned best = 0;
        float bestv = logits[j];
        for (i = 1; i < MLP_OUT_DIM; ++i) {
            const float v = logits[i * MLP_BATCH + j];
            if (v > bestv) { bestv = v; best = i; }
        }
        out[j] = (unsigned char)best;
    }
}
