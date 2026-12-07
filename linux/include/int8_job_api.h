#ifndef INT8_JOB_API_H
#define INT8_JOB_API_H

#define I1_DOT_MAX_K 1024
#define I1_DOT_MAX_REPETITIONS 4096
#define I2_MATMUL_MAX_A_ELEMENTS 1024
#define I2_MATMUL_MAX_B_ELEMENTS 1024
#define I2_MATMUL_MAX_C_ELEMENTS 448

struct i1_dot_job {
    unsigned int k;
    unsigned int repetitions;
    unsigned int status;
    unsigned int completion;
    unsigned int event_count;
    unsigned int worker_start_count;
    unsigned int device_ns;
    unsigned int preflight_ns;
    unsigned int prepare_ns;
    unsigned int irq_ns;
    unsigned int wakeup_ns;
    unsigned int complete_ns;
    unsigned int collect_ns;
    unsigned int driver_ns;
    signed char a[I1_DOT_MAX_K];
    signed char b[I1_DOT_MAX_K];
    signed int result;
    unsigned int device_cycles_lo;
    unsigned int device_cycles_hi;
};

/* _IOWR('I', 1, struct i1_dot_job), fixed for the libc-free client. */
#define I1_DOT_IOCTL_SUBMIT 0xc8444901u

struct i2_matmul_job {
    unsigned int m;
    unsigned int n;
    unsigned int k;
    unsigned int repetitions;
    unsigned int status;
    unsigned int completion;
    unsigned int event_count;
    unsigned int worker_start_count;
    unsigned int device_ns;
    unsigned int preflight_ns;
    unsigned int prepare_ns;
    unsigned int irq_ns;
    unsigned int wakeup_ns;
    unsigned int complete_ns;
    unsigned int collect_ns;
    unsigned int driver_ns;
    signed char a[I2_MATMUL_MAX_A_ELEMENTS];
    signed char b[I2_MATMUL_MAX_B_ELEMENTS];
    signed int c[I2_MATMUL_MAX_C_ELEMENTS];
    unsigned int device_cycles_lo;
    unsigned int device_cycles_hi;
};

/* _IOWR('I', 2, struct i2_matmul_job), fixed for the libc-free client. */
#define I2_MATMUL_IOCTL_SUBMIT 0xcf484902u

/*
 * Cluster performance counters.
 *
 * This is a separate request rather than extra fields on the job structures
 * above. A Linux ioctl number encodes the payload size, so widening either
 * job structure would change I1_DOT_IOCTL_SUBMIT and I2_MATMUL_IOCTL_SUBMIT
 * and break every client built against them. The I1 through I7 measurements
 * were produced through those numbers and must stay reproducible.
 *
 * The firmware publishes the block after the job completes and writes its
 * magic word last, so a report carrying the expected magic carries complete
 * values. Read it after a submit ioctl on the same descriptor.
 */
#define I8_PMC_MAX_VALUES 14

struct i8_pmc_report {
    unsigned int magic;
    unsigned int count;
    unsigned int values[I8_PMC_MAX_VALUES];
};

/* _IOR('I', 3, struct i8_pmc_report), fixed for the libc-free client. */
#define I8_PMC_IOCTL_READ 0x80404903u

#ifndef __KERNEL__
_Static_assert(sizeof(struct i1_dot_job) == 0x844,
               "I1 dot-product structure does not match the ioctl ABI");
_Static_assert(__builtin_offsetof(struct i1_dot_job, a) == 0x38,
               "I1 A-vector offset does not match the ioctl ABI");
_Static_assert(__builtin_offsetof(struct i1_dot_job, b) == 0x438,
               "I1 B-vector offset does not match the ioctl ABI");
_Static_assert(__builtin_offsetof(struct i1_dot_job, result) == 0x838,
               "I1 result offset does not match the ioctl ABI");
_Static_assert(__builtin_offsetof(struct i1_dot_job, device_cycles_lo) ==
               0x83c,
               "I1 device-cycle offset does not match the ioctl ABI");
_Static_assert(sizeof(struct i2_matmul_job) == 0xf48,
               "I2 matrix structure does not match the ioctl ABI");
_Static_assert(__builtin_offsetof(struct i2_matmul_job, a) == 0x40,
               "I2 A-matrix offset does not match the ioctl ABI");
_Static_assert(__builtin_offsetof(struct i2_matmul_job, b) == 0x440,
               "I2 B-matrix offset does not match the ioctl ABI");
_Static_assert(__builtin_offsetof(struct i2_matmul_job, c) == 0x840,
               "I2 C-matrix offset does not match the ioctl ABI");
_Static_assert(__builtin_offsetof(struct i2_matmul_job, device_cycles_lo) ==
               0xf40,
               "I2 device-cycle offset does not match the ioctl ABI");
_Static_assert(sizeof(struct i8_pmc_report) == 0x40,
               "I8 PMC report size does not match the ioctl ABI");
_Static_assert(__builtin_offsetof(struct i8_pmc_report, values) == 0x08,
               "I8 PMC value offset does not match the ioctl ABI");
#endif

#endif
