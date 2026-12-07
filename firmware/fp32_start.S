/*
 * FP32 resident-worker entry.
 *
 * The INT8 firmware was 527 lines of assembly and needed no stack. These
 * kernels are C, lifted from upstream's sw/blas/gemm, so a stack has to exist
 * before any C runs. This stub does the two things C cannot do for itself --
 * establish sp and dispatch by hart -- and then leaves.
 *
 * Each hart gets its own stack, carved downward from the top of TCDM. The
 * lowest stack address is 0x1000_3000, above the ordinary operands, expanded
 * SSR operands and PMC scratch space ending below 0x1000_2018:
 *
 *   hart 0   0x1000_4000 .. 0x1000_3800
 *   hart 1   0x1000_3800 .. 0x1000_3000
 *
 * F0 and F1 are single-core, so only hart 0 is ever entered on those builds.
 * The stride is kept general for the two-core F2 configuration.
 *
 * No .data or .bss initialisation is performed and none is linked: the kernels
 * are written to use only automatic storage and the job descriptor, so there is
 * nothing to copy or zero. fp32_link.ld enforces this by erroring if either
 * section acquires content.
 */

#include "fp32_job_abi.h"

.section .text.boot, "ax", @progbits
.globl _start
_start:
    csrr    tp, mhartid

    /* sp = FP32_TCDM_STACK_TOP - hartid * FP32_TCDM_STACK_BYTES */
    li      t0, FP32_TCDM_STACK_TOP
    li      t1, FP32_TCDM_STACK_BYTES
    mul     t2, tp, t1
    sub     sp, t0, t2

    /* Snitch traps on a misaligned stack in the C ABI; both constants are
     * 2 KiB multiples, so this is an assertion rather than a fixup. */
    andi    t3, sp, 15
    bnez    t3, fp32_halt

    mv      a0, tp
    call    fp32_worker_main

fp32_halt:
    j       fp32_halt
