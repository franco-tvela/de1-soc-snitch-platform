#ifndef FP32_SSR_H
#define FP32_SSR_H

/*
 * Stream Semantic Register configuration.
 *
 * Lifted from upstream sw/snRuntime/src/ssr.h. snRuntime as a whole is not
 * reusable here -- it assumes upstream's bare-metal boot, allocator and memory
 * map, while this cluster is an accelerator behind a Linux driver -- but the
 * SSR layer is self-contained: every function below is a handful of scfgwi
 * writes with no runtime state.
 *
 * Register numbering, bounds/stride semantics and the "subtract the accumulated
 * stride" arithmetic are copied verbatim, because getting them subtly wrong
 * produces a kernel that runs and quietly reads the wrong addresses.
 *
 * Requires the Snitch toolchain: scfgwi is not in stock RISC-V GCC. Build with
 *   -mcpu=snitch -menable-experimental-extensions
 */

#include <stddef.h>
#include <stdint.h>

enum fp32_ssr_dm {
    FP32_SSR_DM0 = 0,
    FP32_SSR_DM1 = 1,
    FP32_SSR_DM2 = 2,
};

enum fp32_ssr_dim {
    FP32_SSR_1D = 0,
    FP32_SSR_2D = 1,
    FP32_SSR_3D = 2,
    FP32_SSR_4D = 3,
};

enum {
    FP32_SSR_REG_STATUS = 0,
    FP32_SSR_REG_REPEAT = 1,
    FP32_SSR_REG_BOUNDS = 2,   /* + loop index */
    FP32_SSR_REG_STRIDES = 6,  /* + loop index */
    FP32_SSR_REG_RPTR = 24,    /* + dimension */
    FP32_SSR_REG_WPTR = 28,    /* + dimension */
};

/*
 * scfgwi takes the register and data-mover selectors as immediates, so both
 * must be compile-time constants. That is why these are macros rather than
 * functions taking a variable register index.
 */
#define FP32_SSR_WRITE_CFG(reg, dm, value)                             \
    asm volatile("scfgwi %[val], %[d] | %[r]<<5\n"                     \
                 ::[val] "r"((uint32_t)(value)),                       \
                   [d] "i"(dm), [r] "i"(reg))

#define FP32_SSR_READ_CFG(reg, dm)                                      \
    ({                                                                  \
        uint32_t value;                                                 \
        asm volatile("scfgri %[val], %[d] | %[r]<<5\n"                  \
                     : [ val ] "=r"(value)                              \
                     : [ d ] "i"(dm), [ r ] "i"(reg));                 \
        value;                                                          \
    })

static inline void fp32_ssr_enable(void) {
    asm volatile("csrsi 0x7C0, 1\n" ::: "memory");
}

static inline void fp32_ssr_disable(void) {
    asm volatile("csrci 0x7C0, 1\n" ::: "memory");
}

/* Synchronise the integer and float pipelines before touching SSR state. */
static inline void fp32_fpu_fence(void) {
    unsigned tmp;
    asm volatile(
        "fmv.x.w %0, fa0\n"
        "mv      %0, %0\n"
        : "+r"(tmp)::"memory");
}

static inline void fp32_ssr_loop_1d_dm0(unsigned count, unsigned stride) {
    --count;
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_BOUNDS, FP32_SSR_DM0, count);
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_STRIDES, FP32_SSR_DM0, stride);
}

static inline void fp32_ssr_loop_1d_dm1(unsigned count, unsigned stride) {
    --count;
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_BOUNDS, FP32_SSR_DM1, count);
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_STRIDES, FP32_SSR_DM1, stride);
}

/*
 * 3D read stream on DM0, and 4D on DM1, matching the two access patterns the
 * GEMM kernel needs. Bounds are stored decremented and strides carry the
 * accumulated rewind of the enclosing loop, exactly as upstream computes them.
 */
static inline void fp32_ssr_loop_3d(unsigned b0, unsigned b1, unsigned b2,
                                    unsigned s0, unsigned s1, unsigned s2) {
    --b0; --b1; --b2;
    size_t a = 0;
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_BOUNDS + 0, FP32_SSR_DM0, b0);
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_BOUNDS + 1, FP32_SSR_DM0, b1);
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_BOUNDS + 2, FP32_SSR_DM0, b2);
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_STRIDES + 0, FP32_SSR_DM0, s0 - a);
    a += s0 * b0;
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_STRIDES + 1, FP32_SSR_DM0, s1 - a);
    a += s1 * b1;
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_STRIDES + 2, FP32_SSR_DM0, s2 - a);
    a += s2 * b2;
}

static inline void fp32_ssr_loop_3d_dm1(unsigned b0, unsigned b1, unsigned b2,
                                        unsigned s0, unsigned s1,
                                        unsigned s2) {
    --b0; --b1; --b2;
    size_t a = 0;
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_BOUNDS + 0, FP32_SSR_DM1, b0);
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_BOUNDS + 1, FP32_SSR_DM1, b1);
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_BOUNDS + 2, FP32_SSR_DM1, b2);
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_STRIDES + 0, FP32_SSR_DM1, s0 - a);
    a += s0 * b0;
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_STRIDES + 1, FP32_SSR_DM1, s1 - a);
    a += s1 * b1;
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_STRIDES + 2, FP32_SSR_DM1, s2 - a);
    a += s2 * b2;
}

/*
 * The same 3D read stream on DM2.
 *
 * DM2 exists in this cluster because `ssrs` is absent from the hjson and the
 * schema default is three streamers. Every kernel up to now left it idle and it
 * was, correctly, identified as dead hardware for the area trim. It is not dead
 * for the dual-A kernel: it is what lets one B fetch serve two rows of C, which
 * is the only way to get below (1+U)/U TCDM reads per MAC with U capped at the
 * FREP sequencer depth.
 */
static inline void fp32_ssr_loop_3d_dm2(unsigned b0, unsigned b1, unsigned b2,
                                        unsigned s0, unsigned s1,
                                        unsigned s2) {
    --b0; --b1; --b2;
    size_t a = 0;
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_BOUNDS + 0, FP32_SSR_DM2, b0);
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_BOUNDS + 1, FP32_SSR_DM2, b1);
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_BOUNDS + 2, FP32_SSR_DM2, b2);
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_STRIDES + 0, FP32_SSR_DM2, s0 - a);
    a += s0 * b0;
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_STRIDES + 1, FP32_SSR_DM2, s1 - a);
    a += s1 * b1;
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_STRIDES + 2, FP32_SSR_DM2, s2 - a);
    a += s2 * b2;
}

static inline void fp32_ssr_loop_4d(unsigned b0, unsigned b1, unsigned b2,
                                    unsigned b3, unsigned s0, unsigned s1,
                                    unsigned s2, unsigned s3) {
    --b0; --b1; --b2; --b3;
    size_t a = 0;
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_BOUNDS + 0, FP32_SSR_DM1, b0);
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_BOUNDS + 1, FP32_SSR_DM1, b1);
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_BOUNDS + 2, FP32_SSR_DM1, b2);
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_BOUNDS + 3, FP32_SSR_DM1, b3);
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_STRIDES + 0, FP32_SSR_DM1, s0 - a);
    a += s0 * b0;
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_STRIDES + 1, FP32_SSR_DM1, s1 - a);
    a += s1 * b1;
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_STRIDES + 2, FP32_SSR_DM1, s2 - a);
    a += s2 * b2;
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_STRIDES + 3, FP32_SSR_DM1, s3 - a);
    a += s3 * b3;
}

static inline void fp32_ssr_repeat_dm0(unsigned count) {
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_REPEAT, FP32_SSR_DM0, count - 1);
}

/*
 * DM1 must be told explicitly not to repeat.
 *
 * snRuntime never writes this register for the second data mover, and upstream
 * gets away with it because its kernel configures the streamers once against a
 * freshly reset cluster. Reconfiguring per job leaves whatever the previous
 * configuration wrote in place, and a stale repeat count makes DM1 present the
 * same B element to all eight accumulators: every column of a C row comes out
 * identical, which is exactly what the first hardware run produced.
 */
static inline void fp32_ssr_repeat_dm1(unsigned count) {
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_REPEAT, FP32_SSR_DM1, count - 1);
}

/* Same reasoning as DM1: write it explicitly, never inherit it. */
static inline void fp32_ssr_repeat_dm2(unsigned count) {
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_REPEAT, FP32_SSR_DM2, count - 1);
}

static inline void fp32_ssr_read_dm0_1d(const void *ptr) {
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_RPTR + FP32_SSR_1D, FP32_SSR_DM0,
                       (uintptr_t)ptr);
}

static inline void fp32_ssr_read_dm1_1d(const void *ptr) {
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_RPTR + FP32_SSR_1D, FP32_SSR_DM1,
                       (uintptr_t)ptr);
}

/* uintptr_t first: on riscv32 that is already 32 bits, but going straight to
 * uint32_t makes host tooling warn about a narrowing pointer cast. */
/* DM0 is configured with three loops, so its pointer is written through the 3D
 * register. Writing RPTR+3 as upstream does starts a four-dimensional stream
 * whose fourth bound and stride this code never sets. */
static inline void fp32_ssr_read_dm0_3d(const void *ptr) {
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_RPTR + FP32_SSR_3D, FP32_SSR_DM0,
                       (uintptr_t)ptr);
}

static inline void fp32_ssr_read_dm1_3d(const void *ptr) {
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_RPTR + FP32_SSR_3D, FP32_SSR_DM1,
                       (uintptr_t)ptr);
}

static inline void fp32_ssr_read_dm2_3d(const void *ptr) {
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_RPTR + FP32_SSR_3D, FP32_SSR_DM2,
                       (uintptr_t)ptr);
}

static inline void fp32_ssr_read_dm1_4d(const void *ptr) {
    FP32_SSR_WRITE_CFG(FP32_SSR_REG_RPTR + FP32_SSR_4D, FP32_SSR_DM1,
                       (uintptr_t)ptr);
}

#endif
