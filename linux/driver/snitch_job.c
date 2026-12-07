#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#include "int8_job_api.h"
#include "fp32_job_abi.h"

#define H6_MMIO_BASE_DEFAULT 0xff200000ul
#define H6_MMIO_SIZE 0x3000ul
#define H6_BLOCK_ID 0x48300005u

#define H6_REG_ID 0x00
#define H6_REG_CONTROL 0x04
#define H6_REG_STATUS 0x08
#define H6_REG_RESULT 0x10
#define H6_REG_IRQ_ENABLE 0x14
#define H6_REG_IRQ_PENDING 0x18
#define H6_REG_BOOT_BASE 0x1c
#define H6_REG_BOOT_SIZE 0x20
#define H6_REG_DATA_BASE 0x24
#define H6_REG_DATA_SIZE 0x28
#define H6_REG_JOB_DOORBELL 0x2c
#define H6_REG_DEBUG_LAST_AR 0x30
#define H6_REG_DEBUG_LAST_R_LO 0x34
#define H6_REG_DEBUG_LAST_R_HI 0x38
#define H6_REG_DEBUG_READ_COUNT 0x3c

#define H6_BOOT_OFFSET 0x1000
#define H6_BOOT_BYTES 4096
#define H6_DATA_OFFSET 0x2000
#define H6_DATA_BYTES 4096
#define H6_STATUS_RESULT_VALID BIT(4)
#define H6_IRQ_PENDING BIT(0)
#define H6_IRQ_LINE BIT(2)
#define H7_JOB_ACTIVE BIT(0)
#define H7_HOST_ACCESS BIT(2)

struct int8_run_report {
	u32 status;
	u32 completion;
	u32 event_count;
	u32 worker_start_count;
	u32 device_ns;
	u32 preflight_ns;
	u32 prepare_ns;
	u32 irq_ns;
	u32 wakeup_ns;
	u32 complete_ns;
	u32 collect_ns;
	u32 driver_ns;
	u32 device_cycles_lo;
	u32 device_cycles_hi;
};

static int irq = 72;
static int gic_spi = -1;
static int gic_hwirq = -1;
static unsigned long mmio_base = H6_MMIO_BASE_DEFAULT;
static int requested_irq;
static bool requested_irq_is_mapping;
static void __iomem *regs;
static atomic_t event_count = ATOMIC_INIT(0);
static atomic_t open_count = ATOMIC_INIT(0);
static atomic64_t irq_timestamp_ns = ATOMIC64_INIT(0);
static DECLARE_WAIT_QUEUE_HEAD(job_waitq);
static DEFINE_MUTEX(job_lock);
static bool program_loaded;
static bool resident_mode;
static bool worker_started;
static unsigned int worker_start_count;
static char *firmware_name = "snitch/fp32_resident.bin";

/*
 * Kernel variant written into the descriptor FLAGS word.
 *
 *   0  baseline    ordinary loads
 *   1  ssr_frep    SSR streams plus a frep.o inner loop
 *
 * Runtime settable, so both arms of the comparison run against the same
 * bitstream, the same firmware image and the same loaded driver:
 *
 *   echo 1 > /sys/module/snitch_job/parameters/kernel_variant  # SSR + FREP
 *   echo 2 > /sys/module/snitch_job/parameters/kernel_variant  # stream probe
 *   echo 3 > /sys/module/snitch_job/parameters/kernel_variant  # SSR + FREP dual-A
 *
 * Nothing else differs between the arms, which is the point. The firmware
 * rewrites FLAGS if it has to fall back, so read it back to learn which
 * kernel actually ran.
 */
static int kernel_variant;

module_param(kernel_variant, int, 0644);
MODULE_PARM_DESC(kernel_variant,
		 "FP32 kernel: 0 baseline, 1 SSR+FREP, 2 SSR stream probe, 3 SSR+FREP dual-A");
module_param(irq, int, 0444);
MODULE_PARM_DESC(irq, "Linux virtual IRQ number for legacy kernels");
module_param(gic_spi, int, 0444);
MODULE_PARM_DESC(gic_spi,
		 "GIC SPI number; this Qsys design maps safe_cluster to f2h_irq0 slot 3 (SPI 43)");
module_param(gic_hwirq, int, 0444);
MODULE_PARM_DESC(gic_hwirq,
		 "GIC hardware IRQ; this Qsys design's SPI 43 is GIC HWIRQ 75");
module_param(mmio_base, ulong, 0444);
MODULE_PARM_DESC(mmio_base, "HPS lightweight bridge physical base");
module_param(resident_mode, bool, 0444);
MODULE_PARM_DESC(resident_mode, "Keep the Snitch worker resident and submit through H7 doorbell");
module_param(firmware_name, charp, 0444);
MODULE_PARM_DESC(firmware_name, "Firmware file requested from /lib/firmware");

static inline void h6_write(u32 offset, u32 value)
{
	writel(value, regs + offset);
}

static inline u32 h6_read(u32 offset)
{
	return readl(regs + offset);
}

/*
 * Bulk window accessors.
 *
 * On ARMv7 writel() expands to "__iowmb(); writel_relaxed()" and readl() to
 * "readl_relaxed(); __iormb()", so every one of the ~1050 window accesses a
 * 16x16x16 job performs was paying a full dsb. That is the dominant term in
 * prepare_ns and collect_ns: 733 ns per write and 790 ns per read measured on
 * 2026-08-06, roughly 700 Cortex-A9 clocks each, far more than an LWH2F
 * crossing costs. The barrier drains the store buffer every word, so nothing
 * ever pipelines.
 *
 * Operand and result traffic does not need per-word ordering. It needs to be
 * complete before the doorbell, and to be issued after the completion status
 * is observed. Both already hold without these barriers:
 *
 *   writes  h6_write_descriptor() is followed immediately by
 *           h6_write(H6_REG_IRQ_PENDING), whose leading __iowmb() drains
 *           every relaxed store before it issues, and then by an explicit
 *           wmb() before the doorbell is rung.
 *   reads   the FP32_JOB_STATE/STATUS check uses barriered h6_read(), and
 *           __iormb() lands *after* that load, so the relaxed C readback
 *           cannot be hoisted above the completion check.
 *
 * Control registers -- CONTROL, DOORBELL, IRQ_ENABLE, IRQ_PENDING, STATUS --
 * keep the barriered accessors. They are a handful of accesses per job and
 * their ordering is what makes the above argument work.
 */
static bool relaxed_io = true;

module_param(relaxed_io, bool, 0644);
MODULE_PARM_DESC(relaxed_io,
		 "Use unbarriered accessors for bulk operand/result traffic (set 0 to restore the per-word dsb for A/B measurement)");

/*
 * See FP32_JOB_FLAG_C_ZERO in fp32_job_abi.h. This driver has never uploaded a
 * caller-supplied C -- it writes m*n zeros -- so the flag is always truthful
 * here. The toggle exists to restore the old traffic for A/B measurement, and
 * because firmware older than 2026-08-06 ignores the flag and would then read
 * an unwritten window.
 */
static bool skip_c_upload = true;

module_param(skip_c_upload, bool, 0644);
MODULE_PARM_DESC(skip_c_upload,
		 "Tell the worker to zero C in TCDM instead of writing m*n zeros through the window (set 0 for older firmware or A/B measurement)");

static inline void h6_write_bulk(u32 offset, u32 value)
{
	if (relaxed_io)
		writel_relaxed(value, regs + offset);
	else
		writel(value, regs + offset);
}

static inline u32 h6_read_bulk(u32 offset)
{
	return relaxed_io ? readl_relaxed(regs + offset) :
			    readl(regs + offset);
}

static int h6_wait_result_clear(void)
{
	unsigned int i;

	for (i = 0; i < 1000000; ++i) {
		if (!(h6_read(H6_REG_STATUS) & H6_STATUS_RESULT_VALID))
			return 0;
		udelay(1);
	}
	return -ETIMEDOUT;
}

static int h7_wait_job_idle(void)
{
	unsigned int i;
	u32 state;

	for (i = 0; i < 1000000; ++i) {
		state = h6_read(H6_REG_JOB_DOORBELL);
		if (!(state & H7_JOB_ACTIVE) && (state & H7_HOST_ACCESS))
			return 0;
		udelay(1);
	}
	return -ETIMEDOUT;
}

static irqreturn_t h6_irq_handler(int irq_num, void *dev_id)
{
	u32 status = h6_read(H6_REG_IRQ_PENDING);

	if (!(status & (H6_IRQ_PENDING | H6_IRQ_LINE)))
		return IRQ_NONE;
	atomic64_set(&irq_timestamp_ns, ktime_get_ns());
	h6_write(H6_REG_IRQ_PENDING, H6_IRQ_PENDING);
	atomic_inc(&event_count);
	wake_up_interruptible(&job_waitq);
	return IRQ_HANDLED;
}

static int h6_open(struct inode *inode, struct file *file)
{
	if (atomic_cmpxchg(&open_count, 0, 1) != 0)
		return -EBUSY;
	atomic_set(&event_count, 0);
	worker_start_count = 0;
	return nonseekable_open(inode, file);
}

static int h6_release(struct inode *inode, struct file *file)
{
	h6_write(H6_REG_CONTROL, 0);
	h6_write(H6_REG_IRQ_ENABLE, 0);
	worker_started = false;
	atomic_set(&open_count, 0);
	return 0;
}

static int h6_upload_program(const u8 *image, size_t count)
{
	unsigned int i;
	int ret;
	u32 word;

	if (!count || count > H6_BOOT_BYTES || (count & 3))
		return -EINVAL;
	ret = mutex_lock_interruptible(&job_lock);
	if (ret)
		return ret;
	h6_write(H6_REG_CONTROL, 0);
	worker_started = false;
	ret = h6_wait_result_clear();
	if (!ret) {
		/* The image only has to land before CONTROL=1 starts the
		 * worker, and that write is barriered. */
		for (i = 0; i < count; i += sizeof(word)) {
			memcpy(&word, image + i, sizeof(word));
			h6_write_bulk(H6_BOOT_OFFSET + i, word);
		}
		wmb();
		program_loaded = true;
	}
	mutex_unlock(&job_lock);
	return ret;
}

static void h6_write_packed_bytes(u32 offset, const signed char *values,
				  unsigned int count)
{
	unsigned int i;
	unsigned int byte;
	u32 word;

	for (i = 0; i < count; i += sizeof(word)) {
		word = 0;
		for (byte = 0; byte < sizeof(word) && i + byte < count; ++byte)
			word |= (u32)(u8)values[i + byte] << (byte * 8);
		h6_write_bulk(H6_DATA_OFFSET + offset + i, word);
	}
}

static void h6_write_descriptor(u32 operation, u32 m, u32 n, u32 k,
				u32 repetitions, const signed char *a,
				unsigned int a_count, const signed char *b,
				unsigned int b_count, unsigned int c_count)
{
	unsigned int i;
	u32 base = H6_DATA_OFFSET;

	h6_write_bulk(base + FP32_JOB_MAGIC_OFFSET, FP32_JOB_MAGIC);
	h6_write_bulk(base + FP32_JOB_VERSION_OFFSET, FP32_JOB_ABI_VERSION);
	h6_write_bulk(base + FP32_JOB_STATE_OFFSET, FP32_JOB_STATE_READY);
	h6_write_bulk(base + FP32_JOB_STATUS_OFFSET, FP32_STATUS_OK);
	h6_write_bulk(base + FP32_JOB_OPERATION_OFFSET, operation);
	h6_write_bulk(base + FP32_JOB_FLAGS_OFFSET,
		      (u32)(kernel_variant & FP32_JOB_FLAG_KERNEL_MASK) |
		      (skip_c_upload ? FP32_JOB_FLAG_C_ZERO : 0));
	h6_write_bulk(base + FP32_JOB_M_OFFSET, m);
	h6_write_bulk(base + FP32_JOB_N_OFFSET, n);
	h6_write_bulk(base + FP32_JOB_K_OFFSET, k);
	h6_write_bulk(base + FP32_JOB_REPETITIONS_OFFSET, repetitions);
	h6_write_bulk(base + FP32_JOB_A_OFFSET, FP32_JOB_A_DATA_OFFSET);
	h6_write_bulk(base + FP32_JOB_B_OFFSET, FP32_JOB_B_DATA_OFFSET);
	h6_write_bulk(base + FP32_JOB_C_OFFSET, FP32_JOB_C_DATA_OFFSET);
	h6_write_bulk(base + FP32_JOB_CYCLES_LO_OFFSET, 0);
	h6_write_bulk(base + FP32_JOB_CYCLES_HI_OFFSET, 0);
	h6_write_bulk(base + FP32_JOB_RESERVED_OFFSET, 0);
	h6_write_packed_bytes(FP32_JOB_A_DATA_OFFSET, a, a_count);
	h6_write_packed_bytes(FP32_JOB_B_DATA_OFFSET, b, b_count);
	if (!skip_c_upload)
		for (i = 0; i < c_count; ++i)
			h6_write_bulk(base + FP32_JOB_C_DATA_OFFSET +
				      i * sizeof(u32), 0);
}

static int h6_run_job(u32 operation, u32 m, u32 n, u32 k,
		      u32 repetitions, const signed char *a,
		      unsigned int a_count, const signed char *b,
		      unsigned int b_count, s32 *c, unsigned int c_count,
		      struct int8_run_report *report)
{
	unsigned int i;
	unsigned int seen;
	long waited;
	int ret;
	u64 driver_start_ns;
	u64 preflight_start_ns;
	u64 preflight_elapsed_ns;
	u64 prepare_start_ns;
	u64 prepare_elapsed_ns;
	u64 device_start_ns;
	u64 device_elapsed_ns;
	u64 irq_ns;
	u64 wake_ns;
	u64 wakeup_elapsed_ns;
	u64 complete_elapsed_ns;
	u64 collect_start_ns;
	u64 collect_elapsed_ns;
	u64 driver_elapsed_ns;

	if (!program_loaded)
		return -ENODATA;

	driver_start_ns = ktime_get_ns();
	preflight_start_ns = driver_start_ns;
	if (!resident_mode || !worker_started) {
		h6_write(H6_REG_CONTROL, 0);
		ret = h6_wait_result_clear();
		if (ret)
			return ret;
	} else {
		ret = h7_wait_job_idle();
		if (ret)
			return ret;
	}
	preflight_elapsed_ns = ktime_get_ns() - preflight_start_ns;
	prepare_start_ns = ktime_get_ns();
	h6_write_descriptor(operation, m, n, k, repetitions, a, a_count,
			    b, b_count, c_count);
	h6_write(H6_REG_IRQ_PENDING, H6_IRQ_PENDING);
	h6_write(H6_REG_IRQ_ENABLE, 1);
	seen = atomic_read(&event_count);
	atomic64_set(&irq_timestamp_ns, 0);
	wmb();
	prepare_elapsed_ns = ktime_get_ns() - prepare_start_ns;
	device_start_ns = ktime_get_ns();
	if (resident_mode) {
		if (!worker_started) {
			h6_write(H6_REG_CONTROL, 1);
			worker_started = true;
			++worker_start_count;
		}
		h6_write(H6_REG_JOB_DOORBELL, 1);
	} else {
		h6_write(H6_REG_CONTROL, 1);
		worker_started = true;
		++worker_start_count;
		h6_write(H6_REG_JOB_DOORBELL, 1);
	}

	waited = wait_event_interruptible_timeout(job_waitq,
		atomic_read(&event_count) != seen, msecs_to_jiffies(5000));
	wake_ns = ktime_get_ns();
	if (waited <= 0) {
		ret = waited < 0 ? waited : -ETIMEDOUT;
		pr_err("snitch_job: live timeout control=%08x hw_status=%08x "
		       "doorbell=%08x last_ar=%08x last_r=%08x_%08x "
		       "reads=%08x\n",
		       h6_read(H6_REG_CONTROL), h6_read(H6_REG_STATUS),
		       h6_read(H6_REG_JOB_DOORBELL),
		       h6_read(H6_REG_DEBUG_LAST_AR),
		       h6_read(H6_REG_DEBUG_LAST_R_HI),
		       h6_read(H6_REG_DEBUG_LAST_R_LO),
		       h6_read(H6_REG_DEBUG_READ_COUNT));
		goto stop;
	}
	report->completion = h6_read(H6_REG_RESULT);
	report->event_count = atomic_read(&event_count);

stop:
	if (!resident_mode || ret) {
		h6_write(H6_REG_CONTROL, 0);
		worker_started = false;
		if (h6_wait_result_clear() && !ret)
			ret = -ETIMEDOUT;
	} else if (h7_wait_job_idle()) {
		ret = -ETIMEDOUT;
	}
	if (ret) {
		pr_err("snitch_job: job failed %d state=%08x status=%08x "
		       "control=%08x hw_status=%08x result=%08x "
		       "last_ar=%08x last_r=%08x_%08x reads=%08x\n",
		       ret,
		       h6_read(H6_DATA_OFFSET + FP32_JOB_STATE_OFFSET),
		       h6_read(H6_DATA_OFFSET + FP32_JOB_STATUS_OFFSET),
		       h6_read(H6_REG_CONTROL), h6_read(H6_REG_STATUS),
		       h6_read(H6_REG_RESULT), h6_read(H6_REG_DEBUG_LAST_AR),
		       h6_read(H6_REG_DEBUG_LAST_R_HI),
		       h6_read(H6_REG_DEBUG_LAST_R_LO),
		       h6_read(H6_REG_DEBUG_READ_COUNT));
		return ret;
	}
	device_elapsed_ns = ktime_get_ns() - device_start_ns;
	irq_ns = atomic64_read(&irq_timestamp_ns);
	wakeup_elapsed_ns = irq_ns > device_start_ns && wake_ns > irq_ns ?
			    wake_ns - irq_ns : 0;
	complete_elapsed_ns = ktime_get_ns() - wake_ns;
	collect_start_ns = ktime_get_ns();
	report->status = h6_read(H6_DATA_OFFSET + FP32_JOB_STATUS_OFFSET);
	if (h6_read(H6_DATA_OFFSET + FP32_JOB_STATE_OFFSET) !=
		    FP32_JOB_STATE_DONE ||
	    report->status != FP32_STATUS_OK ||
	    report->completion != FP32_JOB_COMPLETION)
		return -EIO;
	/* Ordered after the barriered STATE/STATUS reads above, so these
	 * cannot be hoisted ahead of the completion check. */
	for (i = 0; i < c_count; ++i)
		c[i] = (s32)h6_read_bulk(H6_DATA_OFFSET +
					 FP32_JOB_C_DATA_OFFSET +
					 i * sizeof(u32));
	report->device_cycles_lo =
		h6_read_bulk(H6_DATA_OFFSET + FP32_JOB_CYCLES_LO_OFFSET);
	report->device_cycles_hi =
		h6_read_bulk(H6_DATA_OFFSET + FP32_JOB_CYCLES_HI_OFFSET);
	rmb();
	collect_elapsed_ns = ktime_get_ns() - collect_start_ns;
	driver_elapsed_ns = ktime_get_ns() - driver_start_ns;
	report->worker_start_count = worker_start_count;
	report->device_ns = min_t(u64, device_elapsed_ns, U32_MAX);
	report->preflight_ns = min_t(u64, preflight_elapsed_ns, U32_MAX);
	report->prepare_ns = min_t(u64, prepare_elapsed_ns, U32_MAX);
	report->irq_ns = irq_ns > device_start_ns ?
			 min_t(u64, irq_ns - device_start_ns, U32_MAX) : 0;
	report->wakeup_ns = min_t(u64, wakeup_elapsed_ns, U32_MAX);
	report->complete_ns = min_t(u64, complete_elapsed_ns, U32_MAX);
	report->collect_ns = min_t(u64, collect_elapsed_ns, U32_MAX);
	report->driver_ns = min_t(u64, driver_elapsed_ns, U32_MAX);
	return 0;
}

static void h6_copy_dot_report(struct i1_dot_job *job,
			       const struct int8_run_report *report)
{
	job->status = report->status;
	job->completion = report->completion;
	job->event_count = report->event_count;
	job->worker_start_count = report->worker_start_count;
	job->device_ns = report->device_ns;
	job->preflight_ns = report->preflight_ns;
	job->prepare_ns = report->prepare_ns;
	job->irq_ns = report->irq_ns;
	job->wakeup_ns = report->wakeup_ns;
	job->complete_ns = report->complete_ns;
	job->collect_ns = report->collect_ns;
	job->driver_ns = report->driver_ns;
	job->device_cycles_lo = report->device_cycles_lo;
	job->device_cycles_hi = report->device_cycles_hi;
}

static void h6_copy_matmul_report(struct i2_matmul_job *job,
				  const struct int8_run_report *report)
{
	job->status = report->status;
	job->completion = report->completion;
	job->event_count = report->event_count;
	job->worker_start_count = report->worker_start_count;
	job->device_ns = report->device_ns;
	job->preflight_ns = report->preflight_ns;
	job->prepare_ns = report->prepare_ns;
	job->irq_ns = report->irq_ns;
	job->wakeup_ns = report->wakeup_ns;
	job->complete_ns = report->complete_ns;
	job->collect_ns = report->collect_ns;
	job->driver_ns = report->driver_ns;
	job->device_cycles_lo = report->device_cycles_lo;
	job->device_cycles_hi = report->device_cycles_hi;
}

static long h6_submit_dot(unsigned long arg)
{
	struct int8_run_report report;
	struct i1_dot_job *job;
	int ret;

	job = kmalloc(sizeof(*job), GFP_KERNEL);
	if (!job)
		return -ENOMEM;
	if (copy_from_user(job, (void __user *)arg, sizeof(*job))) {
		kfree(job);
		return -EFAULT;
	}
	if (!job->k || job->k > I1_DOT_MAX_K ||
	    !job->repetitions ||
	    job->repetitions > I1_DOT_MAX_REPETITIONS) {
		kfree(job);
		return -EINVAL;
	}
	ret = mutex_lock_interruptible(&job_lock);
	if (ret) {
		kfree(job);
		return ret;
	}
	ret = h6_run_job(FP32_JOB_OP_DOT, 1, 1, job->k,
			 job->repetitions, job->a, job->k, job->b, job->k,
			 &job->result, 1, &report);
	mutex_unlock(&job_lock);
	if (ret) {
		kfree(job);
		return ret;
	}
	h6_copy_dot_report(job, &report);
	if (copy_to_user((void __user *)arg, job, sizeof(*job)))
		ret = -EFAULT;
	kfree(job);
	return ret;
}

static long h6_submit_matmul(unsigned long arg)
{
	struct int8_run_report report;
	struct i2_matmul_job *job;
	u64 a_count;
	u64 b_count;
	u64 c_count;
	int ret;

	job = kmalloc(sizeof(*job), GFP_KERNEL);
	if (!job)
		return -ENOMEM;
	if (copy_from_user(job, (void __user *)arg, sizeof(*job))) {
		kfree(job);
		return -EFAULT;
	}
	if (!job->m || !job->n || !job->k ||
	    !job->repetitions ||
	    job->repetitions > I1_DOT_MAX_REPETITIONS) {
		kfree(job);
		return -EINVAL;
	}
	/*
	 * Element counts for validation, byte counts for the upload.
	 *
	 * h6_write_packed_bytes takes a byte count. Under the INT8 ABI an
	 * element was one byte and the two were interchangeable; an FP32
	 * element is four, so passing element counts here would upload a
	 * quarter of each operand and leave the rest as whatever the previous
	 * job left behind. The results would be wrong rather than absent.
	 *
	 * The i2_matmul_job buffers are unchanged at 1024/1024/1792 bytes, so
	 * the FP32 element limits of 256/256/448 also bound them exactly.
	 */
	a_count = (u64)job->m * job->k;
	b_count = (u64)job->k * job->n;
	c_count = (u64)job->m * job->n;
	if (a_count > FP32_JOB_MAX_A_ELEMENTS ||
	    b_count > FP32_JOB_MAX_B_ELEMENTS ||
	    c_count > FP32_JOB_MAX_C_ELEMENTS) {
		kfree(job);
		return -EINVAL;
	}
	a_count *= sizeof(u32);
	b_count *= sizeof(u32);
	ret = mutex_lock_interruptible(&job_lock);
	if (ret) {
		kfree(job);
		return ret;
	}
	ret = h6_run_job(FP32_JOB_OP_GEMM, job->m, job->n, job->k,
			 job->repetitions, job->a, a_count, job->b, b_count,
			 job->c, c_count, &report);
	mutex_unlock(&job_lock);
	if (ret) {
		kfree(job);
		return ret;
	}
	h6_copy_matmul_report(job, &report);
	if (copy_to_user((void __user *)arg, job, sizeof(*job)))
		ret = -EFAULT;
	kfree(job);
	return ret;
}

/*
 * Return the performance-counter block the firmware left beside the job
 * descriptor. Read-only and additive: it touches no register the job path
 * uses, so it cannot disturb a measurement.
 */
static long h6_read_pmc(unsigned long arg)
{
	struct i8_pmc_report report;
	unsigned int i;
	int ret;

	memset(&report, 0, sizeof(report));

	ret = mutex_lock_interruptible(&job_lock);
	if (ret)
		return ret;
	report.magic = h6_read(H6_DATA_OFFSET + FP32_PMC_MAGIC_OFFSET);
	report.count = h6_read(H6_DATA_OFFSET + FP32_PMC_COUNT_OFFSET);
	for (i = 0; i < I8_PMC_MAX_VALUES; ++i)
		report.values[i] =
			h6_read(H6_DATA_OFFSET + FP32_PMC_VALUES_OFFSET +
				i * sizeof(u32));
	mutex_unlock(&job_lock);

	/*
	 * Firmware built without I8_PMC leaves this region untouched, so a
	 * missing magic word means "not instrumented", not a failure.
	 */
	if (report.magic != FP32_PMC_MAGIC)
		return -ENODATA;
	if (report.count > I8_PMC_MAX_VALUES)
		return -EIO;
	if (copy_to_user((void __user *)arg, &report, sizeof(report)))
		return -EFAULT;
	return 0;
}

static long h6_ioctl(struct file *file, unsigned int command, unsigned long arg)
{
	if (command == I1_DOT_IOCTL_SUBMIT)
		return h6_submit_dot(arg);
	if (command == I2_MATMUL_IOCTL_SUBMIT)
		return h6_submit_matmul(arg);
	if (command == I8_PMC_IOCTL_READ)
		return h6_read_pmc(arg);
	return -ENOTTY;
}

static const struct file_operations h6_fops = {
	.owner = THIS_MODULE,
	.open = h6_open,
	.release = h6_release,
	.unlocked_ioctl = h6_ioctl,
	.llseek = no_llseek,
};

static struct miscdevice h6_miscdev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "snitch_job",
	.fops = &h6_fops,
	.mode = 0666,
};

static int h6_resolve_irq(void)
{
	struct device_node *gic_np;
	struct irq_domain *domain;
	struct of_phandle_args irq_data;
	unsigned int virq;

	if (gic_spi < 0 && gic_hwirq < 0) {
		requested_irq = irq;
		requested_irq_is_mapping = false;
		return 0;
	}
	gic_np = of_find_compatible_node(NULL, NULL, "arm,cortex-a9-gic");
	if (!gic_np)
		gic_np = of_find_compatible_node(NULL, NULL, "arm,gic-400");
	if (!gic_np)
		return -ENODEV;
	if (gic_spi >= 0) {
		irq_data.np = gic_np;
		irq_data.args_count = 3;
		irq_data.args[0] = 0;
		irq_data.args[1] = gic_spi;
		irq_data.args[2] = IRQ_TYPE_LEVEL_HIGH;
		virq = irq_create_of_mapping(&irq_data);
		of_node_put(gic_np);
		if (!virq)
			return -EINVAL;
		requested_irq = virq;
		requested_irq_is_mapping = true;
		return 0;
	}
	domain = irq_find_host(gic_np);
	of_node_put(gic_np);
	if (!domain)
		return -ENODEV;
	virq = irq_create_mapping(domain, (irq_hw_number_t)gic_hwirq);
	if (!virq)
		return -EINVAL;
	requested_irq = virq;
	requested_irq_is_mapping = true;
	return 0;
}

static int __init h6_init(void)
{
	const struct firmware *firmware;
	u64 upload_start_ns;
	u64 upload_elapsed_ns;
	int ret;

	/*
	 * The ioctl structures are inherited unchanged from the INT8 driver so
	 * the numbers stay stable and existing clients keep working; only the
	 * interpretation of the operand bytes differs. The invariant to assert
	 * is therefore a byte relation, not an element one: the a[] and b[]
	 * buffers are sized in bytes, and an FP32 element occupies four of
	 * them. Asserting equality against the element limits, as the INT8
	 * driver did, is wrong here and was caught by this check.
	 *
	 * c[] needs no scaling: it was already an array of 32-bit words.
	 */
	BUILD_BUG_ON(sizeof(struct i1_dot_job) != 0x844);
	BUILD_BUG_ON(I1_DOT_MAX_REPETITIONS !=
		     FP32_JOB_MAX_REPETITIONS);
	BUILD_BUG_ON(I1_DOT_IOCTL_SUBMIT !=
		     _IOWR('I', 1, struct i1_dot_job));
	BUILD_BUG_ON(sizeof(struct i2_matmul_job) != 0xf48);
	BUILD_BUG_ON(I2_MATMUL_MAX_A_ELEMENTS !=
		     FP32_JOB_MAX_A_ELEMENTS * sizeof(u32));
	BUILD_BUG_ON(I2_MATMUL_MAX_B_ELEMENTS !=
		     FP32_JOB_MAX_B_ELEMENTS * sizeof(u32));
	BUILD_BUG_ON(I2_MATMUL_MAX_C_ELEMENTS !=
		     FP32_JOB_MAX_C_ELEMENTS);
	BUILD_BUG_ON(I2_MATMUL_IOCTL_SUBMIT !=
		     _IOWR('I', 2, struct i2_matmul_job));
	regs = ioremap(mmio_base, H6_MMIO_SIZE);
	if (!regs)
		return -ENOMEM;
	if (h6_read(H6_REG_ID) != H6_BLOCK_ID ||
	    h6_read(H6_REG_BOOT_BASE) != H6_BOOT_OFFSET ||
	    h6_read(H6_REG_BOOT_SIZE) != H6_BOOT_BYTES ||
	    h6_read(H6_REG_DATA_BASE) != H6_DATA_OFFSET ||
	    h6_read(H6_REG_DATA_SIZE) != H6_DATA_BYTES) {
		ret = -ENODEV;
		goto err_unmap;
	}
	if (resident_mode && !(h6_read(H6_REG_JOB_DOORBELL) & H7_HOST_ACCESS)) {
		ret = -ENODEV;
		goto err_unmap;
	}
	h6_write(H6_REG_CONTROL, 0);
	h6_write(H6_REG_IRQ_ENABLE, 0);
	h6_write(H6_REG_IRQ_PENDING, H6_IRQ_PENDING);
	ret = h6_resolve_irq();
	if (ret)
		goto err_unmap;
	ret = irq_set_irq_type(requested_irq, IRQ_TYPE_LEVEL_HIGH);
	if (ret)
		pr_warn("snitch_job: irq_set_irq_type returned %d\n", ret);
	ret = request_irq(requested_irq, h6_irq_handler, IRQF_TRIGGER_HIGH,
			  "snitch_job", &h6_miscdev);
	if (ret)
		goto err_irq_mapping;
	ret = misc_register(&h6_miscdev);
	if (ret)
		goto err_free_irq;
	ret = request_firmware(&firmware, firmware_name, h6_miscdev.this_device);
	if (ret) {
		pr_err("snitch_job: cannot load firmware %s: %d\n",
		       firmware_name, ret);
		goto err_misc;
	}
	upload_start_ns = ktime_get_ns();
	ret = h6_upload_program(firmware->data, firmware->size);
	upload_elapsed_ns = ktime_get_ns() - upload_start_ns;
	if (ret)
		pr_err("snitch_job: invalid firmware %s: %d\n",
		       firmware_name, ret);
	else
		pr_info("snitch_job: loaded firmware %s (%zu bytes) in %llu ns\n",
			firmware_name, firmware->size,
			(unsigned long long)upload_elapsed_ns);
	release_firmware(firmware);
	if (ret)
		goto err_misc;
	pr_info("snitch_job: ready at /dev/snitch_job, irq=%d mmio=0x%lx resident=%d\n",
		requested_irq, mmio_base, resident_mode);
	return 0;

err_misc:
	misc_deregister(&h6_miscdev);
err_free_irq:
	free_irq(requested_irq, &h6_miscdev);
err_irq_mapping:
	if (requested_irq_is_mapping)
		irq_dispose_mapping(requested_irq);
err_unmap:
	iounmap(regs);
	regs = NULL;
	return ret;
}

static void __exit h6_exit(void)
{
	misc_deregister(&h6_miscdev);
	h6_write(H6_REG_CONTROL, 0);
	h6_write(H6_REG_IRQ_ENABLE, 0);
	h6_write(H6_REG_IRQ_PENDING, H6_IRQ_PENDING);
	free_irq(requested_irq, &h6_miscdev);
	if (requested_irq_is_mapping)
		irq_dispose_mapping(requested_irq);
	iounmap(regs);
	pr_info("snitch_job: unloaded\n");
}

module_init(h6_init);
module_exit(h6_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("hero-tools educational bring-up");
MODULE_DESCRIPTION("DE1-SoC upstream Snitch INT8 dot and matrix driver");
