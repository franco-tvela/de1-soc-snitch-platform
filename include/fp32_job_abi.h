#ifndef FP32_JOB_ABI_H
#define FP32_JOB_ABI_H

/*
 * FP32 GEMM job ABI.
 *
 * Byte-for-byte identical in layout to include/int8_job_abi.h from
 * de1-soc-snitch-int8-scaling, deliberately: the descriptor offsets, the data
 * region offsets and the completion protocol are unchanged, so the ioctl
 * numbers and structures stay stable and clients built against them keep
 * working. Only the interpretation of the operand bytes differs.
 *
 * The driver does need three changes, despite the layout matching. It writes
 * the magic, version and operation into the descriptor, and those are
 * FP32-specific; it must publish the kernel selection in FLAGS, which the INT8
 * driver hardcoded to zero; and h6_write_packed_bytes takes a byte count, so
 * the element counts must be scaled by four before upload. Missing that last
 * one uploads a quarter of each operand and leaves the remainder as whatever
 * the previous job wrote, which produces wrong answers rather than an error.
 *
 * The element counts do change. INT8 stored one byte per A/B element and four
 * per C element; FP32 stores four everywhere, so the same 1024-byte A region
 * now holds 256 floats rather than 1024 bytes. C is unaffected because it was
 * already 32 bit.
 *
 *   region        bytes    INT8 elements    FP32 elements
 *   -------------------------------------------------------
 *   A  0x100      1024          1024              256
 *   B  0x500      1024          1024              256
 *   C  0x900      1792           448              448
 *
 * The binding constraint for square GEMM is A: M*K <= 256, so M = N = K = 16
 * is the largest square problem the 4 KiB host-visible window can carry. That
 * matches the size the INT8 benchmark used, which keeps the two comparable.
 *
 * It is a window limit, not a TCDM limit: the cluster scratchpad is 16 KiB and
 * could hold a far larger working set. Raising the window is the change that
 * would let this experiment reach the regime where Snitch's memory system is
 * supposed to pay.
 */

#define FP32_JOB_MAGIC              0x46334a42  /* "F3JB" */
#define FP32_JOB_ABI_VERSION        1

#define FP32_JOB_STATE_READY        1
#define FP32_JOB_STATE_RUNNING      2
#define FP32_JOB_STATE_DONE         3
#define FP32_JOB_STATE_ERROR        0x80000000

#define FP32_JOB_OP_GEMM            1
/* The FP32 firmware implements GEMM only. The inherited driver still
 * exposes the INT8 dot-product ioctl; this value makes that path fail
 * validation on the device instead of being silently misinterpreted. */
#define FP32_JOB_OP_DOT             0xffffffffu

#define FP32_JOB_MAX_K              256
#define FP32_JOB_MAX_A_ELEMENTS     256
#define FP32_JOB_MAX_B_ELEMENTS     256
#define FP32_JOB_MAX_C_ELEMENTS     448
#define FP32_JOB_MAX_REPETITIONS    4096
#define FP32_JOB_COMPLETION         0x4633

#define FP32_JOB_MAGIC_OFFSET       0x00
#define FP32_JOB_VERSION_OFFSET     0x04
#define FP32_JOB_STATE_OFFSET       0x08
#define FP32_JOB_STATUS_OFFSET      0x0c
#define FP32_JOB_OPERATION_OFFSET   0x10
#define FP32_JOB_FLAGS_OFFSET       0x14
#define FP32_JOB_M_OFFSET           0x18
#define FP32_JOB_N_OFFSET           0x1c
#define FP32_JOB_K_OFFSET           0x20
#define FP32_JOB_REPETITIONS_OFFSET 0x24
#define FP32_JOB_A_OFFSET           0x28
#define FP32_JOB_B_OFFSET           0x2c
#define FP32_JOB_C_OFFSET           0x30
#define FP32_JOB_CYCLES_LO_OFFSET   0x34
#define FP32_JOB_CYCLES_HI_OFFSET   0x38
#define FP32_JOB_RESERVED_OFFSET    0x3c
#define FP32_JOB_DESCRIPTOR_BYTES   0x40

#define FP32_JOB_A_DATA_OFFSET      0x100
#define FP32_JOB_B_DATA_OFFSET      0x500
#define FP32_JOB_C_DATA_OFFSET      0x900

/*
 * FLAGS selects the kernel variant, so one firmware image can run both and the
 * comparison is not confounded by two separately built binaries.
 *
 *   0  baseline    ordinary loads, no SSR, no FREP
 *   1  ssr_frep    operands streamed through ft0/ft1, frep.o inner loop
 *   2  ssr_probe   return eight raw values observed through each 1D stream
 *   3  ssr_dm2     dual-A: two rows of C per body, A on ft0 and ft2, one B
 *                  word feeding two MACs. Same arithmetic as variant 1, same
 *                  bitstream; it differs only in TCDM traffic.
 *
 * The baseline variant runs correctly on F1 hardware as well as F0, which is
 * what makes the isolation clean: F1 can execute both variants, so the
 * measurement does not require swapping bitstreams between the two arms.
 */
#define FP32_JOB_FLAG_KERNEL_MASK   0x3
#define FP32_JOB_KERNEL_BASELINE    0
#define FP32_JOB_KERNEL_SSR_FREP    1
#define FP32_JOB_KERNEL_SSR_PROBE   2
#define FP32_JOB_KERNEL_SSR_DM2     3

/*
 * C starts at zero, so do not transport it.
 *
 * Every kernel in fp32_gemm.c computes C += A*B and reads C as an accumulator,
 * so C has to be initialised -- but it does not have to be initialised by the
 * host. No client supplies a non-zero C: snitch_job.c has never uploaded a
 * caller-provided C, it writes m*n literal zeros into the window on every job,
 * and the firmware then stages those zeros across the window into TCDM.
 *
 * For a 16x16x16 job that is 256 words written by the host and 256 words read
 * back out by the core, to communicate a value both sides already know. At the
 * costs measured on 2026-08-06 -- 269 ns per host window write, 388 ns per
 * staged word -- it is about 168 us per job of moving zeros.
 *
 * With this flag set the host writes nothing and the worker zeroes C directly
 * in TCDM, which never touches the window. The flag rather than a silent
 * convention change, because it stays honest about what the host promised and
 * leaves the C-as-input path available if a client ever needs it.
 */
#define FP32_JOB_FLAG_C_ZERO        0x4

/*
 * Cluster performance counters, unchanged from the INT8 ABI. They live in the
 * cluster peripheral at cluster_base_addr + TCDM size = 0x1000_4000.
 *
 * ICACHE_HIT and ICACHE_MISS read zero on every build before I14 because the
 * cacheable region excluded the boot RAM. The configs here carry the corrected
 * dram block, so a non-zero hit count is the direct confirmation that the fix
 * landed on this hardware too.
 */
#define FP32_PMC_BASE               0x10004000
#define FP32_PMC_ENABLE_OFFSET      0x000
#define FP32_PMC_HART_SELECT_OFFSET 0x080
#define FP32_PMC_COUNTER_OFFSET     0x100
#define FP32_PMC_REG_STRIDE         8

#define FP32_PMC_METRIC_TCDM_ACCESSED   1
#define FP32_PMC_METRIC_TCDM_CONGESTED  2
#define FP32_PMC_METRIC_RETIRED_INSTR   6
#define FP32_PMC_METRIC_RETIRED_LOAD    7
#define FP32_PMC_METRIC_ICACHE_MISS     26
#define FP32_PMC_METRIC_ICACHE_HIT      27

/* The first two hardware counter slots are cluster-wide. Per-hart slots are
 * packed after them by the firmware according to FP32_WORKER_COUNT. */
#define FP32_PMC_CNT_TCDM_ACCESSED     0
#define FP32_PMC_CNT_TCDM_CONGESTED    1

/*
 * Published report layout. Values 0..4 retain the original ABI so existing
 * clients still see totals and the kernel that actually ran.
 */
#define FP32_PMC_VALUE_RETIRED_TOTAL    0
#define FP32_PMC_VALUE_TCDM_CONGESTED   1
#define FP32_PMC_VALUE_ICACHE_HIT_TOTAL 2
#define FP32_PMC_VALUE_ICACHE_MISS_TOTAL 3
#define FP32_PMC_VALUE_KERNEL           4
#define FP32_PMC_VALUE_RETIRED_HART0    5
#define FP32_PMC_VALUE_RETIRED_HART1    6
#define FP32_PMC_VALUE_ICACHE_HIT_HART0 7
#define FP32_PMC_VALUE_ICACHE_HIT_HART1 8
#define FP32_PMC_VALUE_ICACHE_MISS_HART0 9
#define FP32_PMC_VALUE_ICACHE_MISS_HART1 10
#define FP32_PMC_VALUE_TCDM_ACCESSED    11
#define FP32_PMC_VALUE_WORKER_COUNT     12
#define FP32_PMC_VALUE_RESERVED         13
#define FP32_PMC_VALUE_COUNT            14

#define FP32_PMC_MAGIC              0x46334d43
#define FP32_PMC_MAGIC_OFFSET       0x40
#define FP32_PMC_COUNT_OFFSET       0x44
#define FP32_PMC_VALUES_OFFSET      0x48

/*
 * TCDM staging layout. The descriptor and operands live at 0x4000 in
 * axi_shared_data_ram, outside the cluster, so every kernel access would
 * otherwise cross the narrow AXI port to a single-port RAM. Operands are
 * staged into the cluster scratchpad first.
 *
 * TCDM spans 0x1000_0000 to 0x1000_3FFF. Worst case is A 1024 B, B 1024 B and
 * C 1792 B, so 3840 bytes.
 */
#define FP32_TCDM_A                 0x10000000
#define FP32_TCDM_B                 0x10000400
#define FP32_TCDM_C                 0x10000800
#define FP32_TCDM_END               0x10000f00

/*
 * A 64-bit SSR lane masks pointers and strides to 8-byte alignment. Scalar
 * FP32 operands are therefore expanded into 64-bit slots for the SSR kernel;
 * each logical value occupies the low word and the high word is zero.
 */
#define FP32_TCDM_A_EXPANDED        0x10001000
#define FP32_TCDM_B_EXPANDED        0x10001800
#define FP32_TCDM_EXPANDED_END      0x10002000
#define FP32_TCDM_PMC_SCRATCH       0x10002000

/* Stack for the C kernels. The assembly firmware needed none; C does. Placed
 * above the staged operands and below the end of TCDM, growing down. */
#define FP32_TCDM_STACK_TOP         0x10004000
#define FP32_TCDM_STACK_BYTES       0x800

#define FP32_STATUS_OK              0
#define FP32_STATUS_BAD_MAGIC       1
#define FP32_STATUS_BAD_VERSION     2
#define FP32_STATUS_BAD_OPERATION   3
#define FP32_STATUS_BAD_DIMENSIONS  4
#define FP32_STATUS_BAD_LAYOUT      5
#define FP32_STATUS_BAD_REPETITIONS 6
#define FP32_STATUS_BAD_KERNEL      7

#ifndef __ASSEMBLER__
typedef unsigned int fp32_abi_u32;

struct fp32_job_descriptor {
    fp32_abi_u32 magic;
    fp32_abi_u32 version;
    fp32_abi_u32 state;
    fp32_abi_u32 status;
    fp32_abi_u32 operation;
    fp32_abi_u32 flags;
    fp32_abi_u32 m;
    fp32_abi_u32 n;
    fp32_abi_u32 k;
    fp32_abi_u32 repetitions;
    fp32_abi_u32 a_offset;
    fp32_abi_u32 b_offset;
    fp32_abi_u32 c_offset;
    fp32_abi_u32 device_cycles_lo;
    fp32_abi_u32 device_cycles_hi;
    fp32_abi_u32 reserved;
};

_Static_assert(sizeof(struct fp32_job_descriptor) ==
               FP32_JOB_DESCRIPTOR_BYTES,
               "FP32 descriptor size does not match the ABI");
_Static_assert(__builtin_offsetof(struct fp32_job_descriptor, flags) ==
               FP32_JOB_FLAGS_OFFSET,
               "FP32 flags offset does not match the ABI");
_Static_assert(__builtin_offsetof(struct fp32_job_descriptor, k) ==
               FP32_JOB_K_OFFSET,
               "FP32 K offset does not match the ABI");
_Static_assert(__builtin_offsetof(struct fp32_job_descriptor, c_offset) ==
               FP32_JOB_C_OFFSET,
               "FP32 C offset does not match the ABI");
_Static_assert(FP32_JOB_C_DATA_OFFSET +
               FP32_JOB_MAX_C_ELEMENTS * 4 == 0x1000,
               "FP32 data regions must exactly fill the 4 KiB window");
#endif

#endif
