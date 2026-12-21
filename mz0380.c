// SPDX-License-Identifier: GPL-2.0-only
/*
 * mz0380 – Linux driver for the Elgato Game Capture 4K60 Pro MK.1
 * (YUAN MZ0380, PCI 12ab:0371, subsystems 1cfa:000b/000c).
 *
 * The card consists of four SoCs behind a PCIe switch. Each one delivers a vertical stripe
 * (width/4) of the picture as I420. The function with subsystem 000b is the main function
 * (signal detection, MCU, audio). From left to right the stripes are in descending bus
 * number order; the main function (lowest bus number) delivers the right edge.
 *
 * The protocol was worked out by observing the register accesses of the Windows driver in a VM
 * and by tests on the hardware.
 *
 * Safety rules (found on real hardware):
 *  - The SoCs survive neither D3hot nor a bus reset: afterwards they do not answer until a full
 *    power cycle, and an access can lock up the machine. Hence NO_D3 / no resets / no suspend.
 *  - When bus mastering is enabled, every SoC writes once to bus address 0x60000000.
 *    Without IOMMU translation this would hit real memory → the driver only loads with a DMA IOMMU.
 *  - Only commands that the Windows driver uses in normal operation are sent.
 *    Firmware download commands (0x0b, 0x0e, 0x7b, 0x7c) are excluded.
 */
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/interrupt.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/iommu.h>
#include <linux/ioport.h>
#include <linux/io.h>
#include <linux/workqueue.h>
#include <linux/ktime.h>
#include <linux/timekeeping.h>
#include <linux/time.h>
#include <linux/version.h>
#include <linux/hrtimer.h>
#include <media/v4l2-device.h>
#include <media/v4l2-ioctl.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-event.h>
#include <media/v4l2-dv-timings.h>
#include <media/videobuf2-vmalloc.h>
#include <sound/core.h>
#include <sound/pcm.h>

#define DRV_NAME	"mz0380"
/* set by the Makefile from PACKAGE_VERSION in dkms.conf */
#ifndef MZ0380_VERSION
#define MZ0380_VERSION	"unknown"
#endif
#define NFN		4

#define VBUF_SIZE	0x655000	/* per frame buffer, enough for 960×2160 I420 */
#define VBUF_N		8
#define ABUF_SIZE	0x2000		/* 2048 frames × 2 channels × 16 bit */
#define ABUF_N		32		/* 8 groups × 4, only group 0 is used */

/* BAR0: mailbox / window into the SoC */
#define R_DOORBELL	0x00		/* 0x800 = command, 0x400 = acknowledge */
#define R_CMD		0x04
#define R_PAR(n)	(0x08 + 4 * (n))	/* 0x08 … 0x2c */
#define R_STATUS	0x2c
#define R_CAUSE		0x30		/* bit 0 frame, bit 11 command done, bit 16+n audio buffer n */
#define R_DATE		0x38
#define R_TIME		0x3c
#define R_VIDX		0x40
#define R_AIDX		0x4c
#define R_OWN		0x50
/* BAR5: PCIe endpoint controller */
#define R5_ACK		0xdc
#define R5_WIN_LO	0x30
#define R5_WIN_HI	0x38

static bool allow_no_iommu;
module_param(allow_no_iommu, bool, 0444);
MODULE_PARM_DESC(allow_no_iommu, "Load without IOMMU DMA translation even if 0x60000000 is not reserved (DANGEROUS: the card writes to bus address 0x60000000)");

/*
 * RGB quantization range. The card converts RGB input as if it were always full range. Limited-range
 * RGB (16-235) therefore comes out washed out: black Y 29 instead of 16, white Y 218 instead of 235.
 * range_fix expands the values again while the stripes are copied: Y' = (Y + 0.5 - 16) * 255/219
 * (the card truncates, hence the half step), C' = 128 + (C - 128) * 255/219 (grey stays at 128).
 *
 * Bits 0x04/0x08 of the signal flags do not say which range arrives; measured with a
 * black/grey/white pattern:
 *   0x14 Linux amdgpu, PC formats (1440p, HDMI-VIC 4K30), full RGB    -> correct
 *   0x10 Linux amdgpu, CEA formats (1080p, 4K50/60), limited RGB     -> washed out
 *   0x18 Windows AMD driver, YCbCr 4:4:4 or full RGB                  -> correct
 *   0x18 Windows AMD driver, limited RGB                               -> washed out
 *   0x10 Windows AMD driver with HDCP off, YCbCr 4:4:4                -> correct
 *   0x10 Windows AMD driver with HDCP off, limited RGB                 -> washed out
 * Mode 1 (flags only) corrects when both bits are clear.
 * Mode 2 corrects every frame (for sources set to limited RGB that report 0x08 or 0x04).
 * Mode 3 (default, tested 2026-12-20) = mode 1 + content check, because flags 0x10 also come
 * with full-scale sources (YCbCr without HDCP, full RGB on a CE timing). Before copying, the
 * stripes are sampled: limited RGB that the card converted as full range can only give Y 29..218
 * (RGB 16..235; footroom 1..15 gives Y 17..28, headroom up to 254 gives Y <= 234). Y <= 16 (true
 * black) or Y >= 235 therefore proves that the frame is already full scale. Once at least
 * RANGE_PROOF_PX sampled pixels show it in RANGE_PROOF_FRAMES consecutive frames (after skipping
 * the first RANGE_SKIP_FRAMES of a stream, which can be the card's own start-up pictures), the
 * correction stays off until the next stream start. Content without black or white (a dark-grey
 * scene, a fade) cannot prove anything and stays corrected.
 */
static int range_fix = 3;
module_param(range_fix, int, 0644);
MODULE_PARM_DESC(range_fix,
		 "Expand limited-range RGB (washed-out image): 0 = off, 1 = by flags, 2 = always, 3 = by flags + content check (default)");

#define RANGE_PROOF_PX		256	/* sampled pixels outside Y 17..234 needed to prove full scale */
#define RANGE_SKIP_FRAMES	60	/* frames ignored after a stream start (card start-up pictures) */
#define RANGE_PROOF_FRAMES	10	/* consecutive frames that must show the proof */

/* count sampled luma values that limited RGB converted as full range cannot produce */
static u32 mz_count_fullscale(const u8 *y, u32 cols, u32 rows, u32 stride)
{
	u32 r, x, n = 0;

	for (r = 0; r < rows; r += 4)
		for (x = 0; x < cols; x += 4) {
			u8 v = y[r * stride + x];

			n += v <= 16 || v >= 235;
		}
	return n;
}

/*
 * EXPERIMENTAL (dev branch): read MCU register 0x22 (32 bytes) once per accepted signal and log
 * it. Elgato's Windows driver reads it only when signal flag 0x40 is set (never seen on the MK.1);
 * it may hold an InfoFrame. Same command (0x1e) as the regular signal query, other register.
 * Tested 2026-12-17: all 32 bytes 0 at 1440p120 and 1080p60.
 */
static bool probe_mcu22;
module_param(probe_mcu22, bool, 0644);
MODULE_PARM_DESC(probe_mcu22, "EXPERIMENTAL: log MCU register 0x22 once per signal (default off)");

/*
 * Colour range conversion in the card itself (tested 2026-12-19). Command 0x1f writes
 * MCU register 0x16 (I2C 0x64) = range, brightness, contrast, saturation, hue - the same bytes
 * Elgato's Windows driver sends for the "HDMI Color Range" setting of the 4K Capture Utility
 * (Bypass 0, Shrink 1, Expand 2). The MCU recomputes the colour matrix of the FPGAs when the
 * register changes (Expand: luma x 1.159). Applied at init and whenever the value changes.
 * Expand maps limited RGB to about 15..232 (software range_fix: exactly 16..235) at no CPU cost.
 * Use it instead of range_fix, not together with it (set range_fix=0).
 */
static int hw_range;
module_param(hw_range, int, 0644);
MODULE_PARM_DESC(hw_range,
		 "Colour range conversion in the card: 0 = bypass (default), 1 = shrink, 2 = expand (limited RGB source)");

/*
 * 4:2:2 capture (tested 2026-12-19/20). The card firmware switches a stripe to 4:2:2
 * ("YUAN_YUV422") when byte 2 of the 0x29 parameter at 0x08 is 6 instead of 5/7.
 * It allows at most 69 120 000 pixels/s per stripe (above that it halves the frame rate),
 * so 4:2:2 is only used up to 2160p30, 1440p60 and 1080p120; faster modes stay I420.
 * The card delivers the stripe planar (Y, Cb, Cr; tested 2026-12-19); the driver packs it
 * into YUYV (1) or UYVY (2).
 * Load-time only (the format must not change while buffers exist).
 */
static int yuv422;
module_param(yuv422, int, 0444);
MODULE_PARM_DESC(yuv422, "4:2:2 capture up to 2160p30/1440p60/1080p120 (faster modes stay I420): 0 = off (default), 1 = YUYV, 2 = UYVY");

#define YUV422_MAX_PIXRATE	69120000ULL	/* per stripe, from the card firmware */

#define SIG_RANGE_MASK	0x0c	/* signal flags: both clear = source sends limited RGB */
#define SIG_FULL_RANGE	0x04	/* signal flags: full range according to the AVI InfoFrame */

static u8 mz_lut_y[256], mz_lut_c[256];

static void mz_init_luts(void)
{
	int v, y, c;

	for (v = 0; v < 256; v++) {
		y = DIV_ROUND_CLOSEST((2 * v + 1 - 32) * 255, 2 * 219);
		c = 128 + DIV_ROUND_CLOSEST((v - 128) * 255, 219);
		mz_lut_y[v] = clamp(y, 0, 255);
		mz_lut_c[v] = clamp(c, 0, 255);
	}
}

/*
 * Once after power-on, each SoC writes one word to bus address 0x60000000 as soon as bus
 * mastering is enabled. With IOMMU translation that write is blocked. Without it (no IOMMU,
 * iommu=pt) it lands in physical memory, which is safe only if that page is reserved,
 * e.g. with the kernel parameter memmap=4K$0x60000000.
 */
#define MZ_TRAP_ADDR	0x60000000ULL
#define MZ_TRAP_SIZE	0x1000
static bool mz_trap_checked;	/* trap page cleared once per module load (under mz_cards_lock) */
static bool mz_trap_mapped;

struct mz_signal {
	u16 htot, vtot, hact, vact;
	u8 fps, sync_flags;
	bool ok;
};

static bool mz_use_422(const struct mz_signal *s)
{
	return yuv422 >= 1 && yuv422 <= 2 && s->ok &&
	       (u64)(s->hact / 4) * s->vact * s->fps <= YUV422_MAX_PIXRATE;
}

struct mz_card;

struct mz_fn {
	struct pci_dev *pdev;
	struct mz_card *card;
	void __iomem *bar0, *bar5;
	bool main, window_ok, gone;	/* window_ok: mailbox set up, only then read BAR0 in the IRQ handler */
	int pos;			/* 0 = leftmost stripe */
	struct mutex cmd_lock;
	struct completion cmd_done;
	void *vbuf[VBUF_N];
	dma_addr_t vdma[VBUF_N];
	void *abuf;
	dma_addr_t adma;
	int vidx;			/* last filled frame buffer, -1 = none since stream start */
	bool fresh;
	u64 frames;
	u64 recovered;			/* frames whose IRQ bit was lost, found via R_VIDX */
	u64 overruns;			/* stripe replaced before its set was complete */
};

struct mz_buf {
	struct vb2_v4l2_buffer vb;
	struct list_head list;
};

struct mz_card {
	struct list_head node;
	struct pci_dev *switch_up;	/* key: upstream port of the card's PCIe switch */
	struct mz_fn *fn[NFN];
	int nfn;
	struct mz_fn *main;
	bool ready, dead;
	struct work_struct init_work;
	struct delayed_work poll_work;
	struct work_struct pic_work;	/* picture controls, same ordered queue as poll_work */
	struct work_struct frame_work;
	struct workqueue_struct *wq;	/* init and signal polling (sleeps) */
	struct workqueue_struct *fwq;	/* frame assembly only, never blocked by polling */
	struct mutex lock;		/* stream state, signal */
	spinlock_t slock;		/* buffer list, stripe indices */
	struct mz_signal sig, stream_sig, cand;
	bool mcu22_done;		/* probe_mcu22: already logged for this signal */
	/*
	 * MCU register 0x16 (I2C 0x64): range, brightness, contrast, saturation, hue.
	 * pic_req is set by the V4L2 controls, pic_work writes it to the card when it differs.
	 */
	u8 pic_req[5], pic_cur[5];
	int range_mode;			/* range_fix of this card (V4L2 control) */
	int rf_param, hr_param;		/* module parameter values last seen */
	unsigned int cand_n, tick;
	int users;			/* video + audio */
	bool streaming;
	int idx_snap[NFN];
	bool frame_pending;
	/* V4L2 */
	struct v4l2_device v4l2;
	struct video_device vdev;
	struct v4l2_ctrl_handler hdl;
	struct v4l2_ctrl *c_rf, *c_hr, *c_sig, *c_w, *c_h, *c_fps, *c_hdcp, *c_srange, *c_rstate;
	struct vb2_queue q;
	struct mutex vlock;
	struct list_head bufs;
	u32 seq;
	bool v_on;
	struct v4l2_pix_format fmt;
	/* ALSA */
	struct snd_card *snd;
	struct snd_pcm_substream *sub;
	unsigned int apos;
	bool a_on;
	spinlock_t alock;		/* apos, shared by audio IRQ and silence timer */
	unsigned long a_last;		/* jiffies of the last audio IRQ */
	struct hrtimer silence;		/* no stream/signal: deliver silence every 42.67 ms */
	u64 drops;			/* complete set, but no buffer queued by the application */
	u64 drops_busy;			/* complete set, but the previous one was still being copied */
	u64 sets;			/* frames delivered to the application */
	u64 asm_ns, asm_ns_max;		/* time spent assembling frames (sum, maximum) */
	bool range_fixed;		/* last frame was range-corrected */
	bool range_full_seen;		/* range_fix=3: content proved full scale in this stream */
	unsigned int range_frames;	/* range_fix=3: frames since stream start */
	unsigned int range_hits;	/* range_fix=3: consecutive frames with proof */
};

static LIST_HEAD(mz_cards);
static DEFINE_MUTEX(mz_cards_lock);

/* ------------------------------------------------------------------ Registers */
static inline u32 r0(struct mz_fn *f, u32 o)
{
	return f->gone ? 0xffffffff : ioread32(f->bar0 + o);
}

static inline void w0(struct mz_fn *f, u32 o, u32 v)
{
	if (!f->gone)
		iowrite32(v, f->bar0 + o);
}

static inline void w5(struct mz_fn *f, u32 o, u32 v)
{
	if (!f->gone)
		iowrite32(v, f->bar5 + o);
}

/* ------------------------------------------------------------------ Commands */
static bool mz_cmd_allowed(u32 c)
{
	switch (c) {
	case 0x01: case 0x0a: case 0x02: case 0x08: case 0x03: case 0x04: case 0x05:
	case 0x17: case 0x1a: case 0x1c: case 0x1d: case 0x1e: case 0x1f: case 0x20:
	case 0x29: case 0x2a: case 0x2d: case 0x31: case 0x50: case 0x51: case 0x62:
	case 0x06: case 0x07:
		return true;
	}
	return false;
}

static bool mz_cmd_polled(u32 c)
{
	return c == 0x17 || c == 0x1a || c == 0x1c || c == 0x1d || c == 0x1e || c == 0x1f || c == 0x20;
}

struct mz_par { u8 off; u32 val; };

/*
 * Send a command. Polled commands complete via BAR0[0x2c] bit 0, the others via interrupt (0x800).
 * ans: 9 words 0x08…0x28 (polled commands only). Returns 0 or -errno.
 */
static int mz_cmd(struct mz_fn *f, u32 cmd, const struct mz_par *p, int np, u32 *ans,
		  unsigned int ms, bool must)
{
	unsigned long deadline;
	int i, ret = 0;

	if (WARN_ON(!mz_cmd_allowed(cmd)))
		return -EPERM;
	if (f->gone)
		return -ENODEV;
	mutex_lock(&f->cmd_lock);
	if (mz_cmd_polled(cmd))
		w0(f, R_STATUS, 0);
	w0(f, R_CMD, cmd);
	for (i = 0; i < np; i++) {
		if (WARN_ON(p[i].off < 0x08 || p[i].off > 0x2c))
			continue;
		w0(f, p[i].off, p[i].val);
	}
	reinit_completion(&f->cmd_done);
	w0(f, R_DOORBELL, 0x800);
	if (mz_cmd_polled(cmd)) {
		deadline = jiffies + msecs_to_jiffies(ms);
		for (;;) {
			u32 st = r0(f, R_STATUS);

			if (st == 0xffffffff) {
				f->gone = true;
				ret = -ENODEV;
				break;
			}
			if (st & 1) {
				if (ans)
					for (i = 0; i < 9; i++)
						ans[i] = r0(f, R_PAR(i));
				break;
			}
			if (time_after(jiffies, deadline)) {
				ret = -ETIMEDOUT;
				break;
			}
			usleep_range(1000, 2000);
		}
	} else if (!wait_for_completion_timeout(&f->cmd_done, msecs_to_jiffies(ms))) {
		ret = -ETIMEDOUT;
	}
	mutex_unlock(&f->cmd_lock);
	if (ret && must)
		dev_warn(&f->pdev->dev, "command 0x%02x failed: %d\n", cmd, ret);
	return ret;
}

#define CMD(f, c, ...) ({ const struct mz_par _p[] = { __VA_ARGS__ }; \
	mz_cmd(f, c, _p, ARRAY_SIZE(_p), NULL, 1000, true); })

/* ------------------------------------------------------------------ Interrupt */
static void mz_audio_irq(struct mz_card *c, struct mz_fn *f, u32 idx);

static irqreturn_t mz_irq(int irq, void *dev)
{
	struct mz_fn *f = dev;
	struct mz_card *c = f->card;
	u32 u;

	if (f->gone || !READ_ONCE(f->window_ok))
		return IRQ_NONE;
	u = ioread32(f->bar0 + R_CAUSE);
	if (u == 0)
		return IRQ_NONE;
	if (u == 0xffffffff) {
		f->gone = true;
		dev_err(&f->pdev->dev, "card stopped responding (0xffffffff)\n");
		return IRQ_HANDLED;
	}
	iowrite32(2, f->bar5 + R5_ACK);
	iowrite32(0, f->bar0 + R_CAUSE);
	iowrite32(0x400, f->bar0 + R_DOORBELL);
	if (u & 0x800)
		complete(&f->cmd_done);
	/*
	 * Reading R_CAUSE and clearing it is not atomic: a frame that completes
	 * in between loses its bit 0 (seen on the main function, which also gets
	 * audio and command IRQs: ~5 frames/min at 1440p120, 2026-12-20).
	 * The buffer index still advances, so any IRQ that finds the next index
	 * in R_VIDX counts that frame; its own IRQ, if it still comes, is skipped.
	 */
	if (c && (u & 1 || READ_ONCE(f->vidx) >= 0)) {
		u32 idx = ioread32(f->bar0 + R_VIDX);
		int last = READ_ONCE(f->vidx);
		bool next = last >= 0 && idx == (u32)(last + 1) % VBUF_N;

		if (u & 1 || next)
			iowrite8(0, f->bar0 + R_OWN);
		if (idx < VBUF_N && (next || (u & 1 && (int)idx != last))) {
			unsigned long fl;
			bool all = true;
			int i;

			spin_lock_irqsave(&c->slock, fl);
			if (!(u & 1))
				f->recovered++;
			WRITE_ONCE(f->vidx, idx);
			if (f->fresh)
				f->overruns++;
			f->fresh = true;
			f->frames++;
			for (i = 0; i < NFN; i++)
				all &= c->fn[i] && c->fn[i]->fresh;
			if (all && c->v_on && !c->frame_pending) {
				for (i = 0; i < NFN; i++) {
					c->idx_snap[c->fn[i]->pos] = c->fn[i]->vidx;
					c->fn[i]->fresh = false;
				}
				c->frame_pending = true;
				queue_work(c->fwq, &c->frame_work);
			} else if (all) {
				if (c->v_on)
					c->drops_busy++;
				for (i = 0; i < NFN; i++)
					c->fn[i]->fresh = false;
			}
			spin_unlock_irqrestore(&c->slock, fl);
		}
	}
	if (u & 0xf0000) {
		u32 idx = ioread32(f->bar0 + R_AIDX);

		if (idx < 4 && c && f->main)
			mz_audio_irq(c, f, idx);
	}
	return IRQ_HANDLED;
}

/* ------------------------------------------------------------------ Initialisation */
static void mz_set_time(struct mz_fn *f)
{
	struct timespec64 ts;
	struct tm tm;

	ktime_get_real_ts64(&ts);
	/* Windows writes local time; the kernel only knows UTC (+ sys_tz) */
	time64_to_tm(ts.tv_sec, -sys_tz.tz_minuteswest * 60, &tm);
	w0(f, R_DATE, ((u32)(tm.tm_year + 1900) << 20) | ((tm.tm_mon + 1) << 16) | (tm.tm_mday << 8) | tm.tm_hour);
	w0(f, R_TIME, (tm.tm_min << 24) | (tm.tm_sec << 16) | (ts.tv_nsec / 1000000));
}

static int mz_window_and_version(struct mz_fn *f)
{
	u64 bus = pci_bus_address(f->pdev, 0);
	int i, ret = -ETIMEDOUT;
	u32 hi, lo, st;

	w5(f, R5_ACK, 2);
	w0(f, R_CAUSE, 0);
	w0(f, R_DOORBELL, 0x400);
	w5(f, R5_WIN_LO, (u32)bus + 4);
	w5(f, R5_WIN_HI, (u32)bus + 0x5f);
	WRITE_ONCE(f->window_ok, true);
	for (i = 0; i < 20 && ret; i++)
		ret = mz_cmd(f, 0x01, NULL, 0, NULL, 100, false);
	if (ret) {
		dev_err(&f->pdev->dev, "card does not respond (command 1). After a bus reset or D3 only a full power cycle helps.\n");
		return ret;
	}
	ret = CMD(f, 0x0a, { 0x08, 0 }, { 0x0c, 0 });
	if (ret)
		return ret;
	st = r0(f, R_STATUS);
	hi = r0(f, R_PAR(0));
	lo = r0(f, R_PAR(1));
	dev_info(&f->pdev->dev, "%s function: firmware %u.%u, status 0x%08x\n", f->main ? "main" : "secondary", hi, lo, st);
	if (hi != 30 || lo != 85 || st != 0xaaaaaaaa) {
		dev_err(&f->pdev->dev, "unsupported firmware – giving up (nothing is flashed)\n");
		return -ENODEV;
	}
	return 0;
}

static int mz_register_buffers(struct mz_fn *f)
{
	struct mz_par p[10];
	int k, g, ret;

	for (g = 0; g < 2; g++) {
		p[0] = (struct mz_par){ 0x08, 0 };
		p[1] = (struct mz_par){ 0x0c, VBUF_SIZE };
		for (k = 0; k < 4; k++) {
			dma_addr_t a = f->vdma[g * 4 + k];

			p[2 + 2 * k] = (struct mz_par){ 0x10 + 8 * k, upper_32_bits(a) };
			p[3 + 2 * k] = (struct mz_par){ 0x14 + 8 * k, lower_32_bits(a) };
		}
		ret = mz_cmd(f, g ? 0x08 : 0x02, p, 10, NULL, 1000, true);
		if (ret)
			return ret;
	}
	for (g = 0; g < 8; g++) {
		p[0] = (struct mz_par){ 0x08, g };
		p[1] = (struct mz_par){ 0x0c, ABUF_SIZE };
		for (k = 0; k < 4; k++) {
			dma_addr_t a = f->adma + (g * 4 + k) * ABUF_SIZE;

			p[2 + 2 * k] = (struct mz_par){ 0x10 + 8 * k, upper_32_bits(a) };
			p[3 + 2 * k] = (struct mz_par){ 0x14 + 8 * k, lower_32_bits(a) };
		}
		ret = mz_cmd(f, 0x03, p, 10, NULL, 1000, true);
		if (ret)
			return ret;
	}
	ret = CMD(f, 0x04, { 0x08, 0 }, { 0x0c, 0 });
	return ret ?: CMD(f, 0x05, { 0x08, 0 }, { 0x0c, 0 });
}

/* GPIO/I²C/MCU/authentication exactly as done by the Windows driver 1.1.0.194 */
static int mz_init_peripherals(struct mz_fn *f)
{
	static const u32 gpio[8][2] = { {1, 1}, {2, 0}, {4, 0}, {0x40, 0x40}, {0x100, 0}, {0x200, 0}, {0x400, 0}, {0x800, 0} };
	static const u8 mcu_reg[] = { 0x57, 0x5b, 0x58, 0x61, 0x5d };
	u32 ans[9];
	int i, ret;

	for (i = 0; i < 8; i++) {
		struct mz_par p[] = { { 0x08, gpio[i][0] }, { 0x0c, gpio[i][1] } };

		ret = mz_cmd(f, 0x17, p, 2, ans, 1000, true);
		if (ret)
			return ret;
	}
	for (i = 0; i < 2; i++) {
		struct mz_par p[] = { { 0x08, 0xc0 }, { 0x0c, i ? 0xdb : 0xdc }, { 0x10, 0 } };

		ret = mz_cmd(f, 0x1a, p, 3, ans, 1000, true);
		if (ret)
			return ret;
	}
	if (f->main) {
		for (i = 0; i < ARRAY_SIZE(mcu_reg); i++) {
			struct mz_par w[] = { { 0x08, 0x00050066 }, { 0x0c, 0x341203ab }, { 0x10, mcu_reg[i] },
					      { 0x14, 0 }, { 0x18, 0 }, { 0x1c, 0 }, { 0x20, 0 }, { 0x24, 0 }, { 0x28, 0 } };
			struct mz_par r[] = { { 0x08, 0x00030166 } };

			ret = mz_cmd(f, 0x20, w, ARRAY_SIZE(w), ans, 1000, true);
			if (ret)
				return ret;
			msleep(200);
			ret = mz_cmd(f, 0x20, r, 1, ans, 1000, true);
			if (ret)
				return ret;
			dev_dbg(&f->pdev->dev, "MCU 0x%02x: 0x%08x\n", mcu_reg[i], ans[1]);
		}
		for (i = 0; i < 2; i++) {
			u32 r = clamp(READ_ONCE(hw_range), 0, 2);
			struct mz_par p[] = { { 0x08, 0x00051664 }, { 0x0c, 0x80808000 | r }, { 0x10, 0x80 },
					      { 0x14, 0 }, { 0x18, 0 }, { 0x1c, 0 }, { 0x20, 0 }, { 0x24, 0 }, { 0x28, 0 } };

			ret = mz_cmd(f, 0x1f, p, ARRAY_SIZE(p), ans, 1000, true);
			if (ret)
				return ret;
		}
	}
	{
		struct mz_par a[4][4] = {
			{ { 0x08, 0xa2 }, { 0x0c, 0x11 }, { 0x10, 1 }, { 0x14, 0xb4 } },
			{ { 0x08, 0xa2 }, { 0x0c, 0x12 }, { 0x10, 1 }, { 0x14, 0x5a } },
			{ { 0x08, 0xa2 }, { 0x0c, 0x10 }, { 0x10, 1 }, { 0x14, 0x5a } },
			{ { 0x08, 0xa2 }, { 0x0c, 0x13 }, { 0x10, 8 }, { 0x14, f->main ? 0x041b3cd2 : 0xaf811107 } },
		};
		struct mz_par r[] = { { 0x08, 0xa3 } };

		for (i = 0; i < 4; i++) {
			ret = mz_cmd(f, 0x1d, a[i], 4, ans, 1000, true);
			if (ret)
				return ret;
		}
		ret = mz_cmd(f, 0x1c, r, 1, ans, 1000, true);
	}
	return ret;
}

/* ------------------------------------------------------------------ Signal and stream */
static int mz_read_signal(struct mz_card *c, struct mz_signal *s)
{
	struct mz_par p[] = { { 0x08, 0x00180064 } };
	u32 a[9];
	int ret;

	memset(s, 0, sizeof(*s));
	ret = mz_cmd(c->main, 0x1e, p, 1, a, 500, false);
	if (ret)
		return ret;
	/* a[i] = BAR0[0x08 + 4i]: 0x0c→a[1], 0x10→a[2], 0x14→a[3], 0x1c→a[5], 0x20→a[6] */
	if (a[6] == 0x80000000 || !(a[3] & 0xffff))
		return 0;
	s->vtot = a[1] >> 16;
	s->htot = a[2] & 0xffff;
	s->hact = a[3] & 0xffff;
	s->fps = (a[3] >> 16) & 0xff;
	s->sync_flags = a[3] >> 24;
	s->vact = a[5] & 0xffff;
	s->ok = s->hact >= 640 && s->vact >= 480 && s->fps && !(s->hact % 16) && !(s->vact % 4) &&
		s->hact / 4 * s->vact * 3 / 2 <= VBUF_SIZE;
	return 0;
}

/*
 * Write MCU register 0x16 (range, brightness, contrast, saturation, hue) when the wanted values
 * differ from the last written ones - the same command as at init and as Elgato's "HDMI Color
 * Range" and picture settings.
 */
static void mz_set_picture(struct mz_card *c)
{
	u8 v[5];
	int i, ret;

	for (i = 0; i < 5; i++)
		v[i] = READ_ONCE(c->pic_req[i]);
	if (!memcmp(v, c->pic_cur, sizeof(v)))
		return;
	{
		struct mz_par p[] = { { 0x08, 0x00051664 },
				      { 0x0c, v[0] | v[1] << 8 | v[2] << 16 | (u32)v[3] << 24 },
				      { 0x10, v[4] }, { 0x14, 0 }, { 0x18, 0 }, { 0x1c, 0 }, { 0x20, 0 },
				      { 0x24, 0 }, { 0x28, 0 } };
		u32 a[9];

		ret = mz_cmd(c->main, 0x1f, p, ARRAY_SIZE(p), a, 1000, true);
	}
	dev_dbg(&c->main->pdev->dev,
		"picture: range %s, brightness %u, contrast %u, saturation %u, hue %u: %d\n",
		v[0] == 2 ? "expand" : v[0] == 1 ? "shrink" : "bypass", v[1], v[2], v[3], v[4], ret);
	if (!ret) {
		memcpy(c->pic_cur, v, sizeof(v));
	} else {
		dev_warn(&c->main->pdev->dev, "picture settings not accepted by the card (%d)\n", ret);
		memcpy(c->pic_req, c->pic_cur, sizeof(v));	/* don't retry every 150 ms */
	}
}

/* one run writes the newest values, so dragging a slider never piles up commands */
static void mz_pic_work(struct work_struct *w)
{
	struct mz_card *c = container_of(w, struct mz_card, pic_work);

	if (!c->dead && !c->main->gone)
		mz_set_picture(c);
}

/* status controls (read only), updated by mz_poll; the V4L2 core sends events on changes */
static void mz_update_status(struct mz_card *c)
{
	struct mz_signal s;
	bool streaming, fixed, full;
	char buf[64];

	mutex_lock(&c->lock);
	s = c->sig;
	streaming = c->streaming;
	fixed = c->range_fixed;
	full = c->range_full_seen;
	mutex_unlock(&c->lock);
	if (s.ok)
		snprintf(buf, sizeof(buf), "%ux%u @ %u Hz (total %ux%u), flags 0x%02x",
			 s.hact, s.vact, s.fps, s.htot, s.vtot, s.sync_flags);
	else
		strscpy(buf, "no signal", sizeof(buf));
	v4l2_ctrl_s_ctrl_string(c->c_sig, buf);
	v4l2_ctrl_s_ctrl(c->c_w, s.ok ? s.hact : 0);
	v4l2_ctrl_s_ctrl(c->c_h, s.ok ? s.vact : 0);
	v4l2_ctrl_s_ctrl(c->c_fps, s.ok ? s.fps : 0);
	v4l2_ctrl_s_ctrl(c->c_hdcp, s.ok && (s.sync_flags & 0x08));
	v4l2_ctrl_s_ctrl(c->c_srange, !s.ok ? 0 : (s.sync_flags & SIG_FULL_RANGE) ? 2 : 1);
	v4l2_ctrl_s_ctrl(c->c_rstate, !streaming ? 0 : fixed ? 2 : full ? 3 : 1);
}

static void mz_probe_mcu22(struct mz_card *c)
{
	struct mz_par p[] = { { 0x08, 0x00202264 } };	/* 32 bytes, register 0x22, MCU 0x64 */
	u32 a[9];
	int ret;

	ret = mz_cmd(c->main, 0x1e, p, 1, a, 500, false);
	if (ret) {
		dev_info(&c->main->pdev->dev, "mcu22: command failed: %d\n", ret);
		return;
	}
	dev_info(&c->main->pdev->dev, "mcu22 (flags 0x%02x): %*ph\n", c->sig.sync_flags,
		 (int)sizeof(a), a);
}

/*
 * EXPERIMENTAL (dev branch): read the EDID through the MCU, the same byte sequence as the
 * Windows driver's ReadEDID (debug property "CustomDebugEdidAccessEnable"). Read only:
 * the MCU is put into its EDID mode with 12 34 5c (own EDID) or 12 34 62 (EDID of the
 * monitor at the HDMI output), 256 bytes are read through I2C 0x66, then the mode is left
 * with cc. The update code (12 34 59) is never sent. Runs in the poll worker, so no
 * signal query can interleave. Trigger: echo 1 (own) or 2 (monitor) > .../parameters/edid_read
 */
static int edid_read;
module_param(edid_read, int, 0644);
MODULE_PARM_DESC(edid_read, "EXPERIMENTAL: read EDID via the MCU once: 1 = own, 2 = output monitor (resets to 0)");

/* I2C through command 0x20: write n (<= 8) bytes to the MCU bridge 0x66 */
static int mz_i2c66_write(struct mz_fn *f, const u8 *b, int n)
{
	struct mz_par p[] = { { 0x08, n << 16 | 0x66 }, { 0x0c, 0 }, { 0x10, 0 }, { 0x14, 0 },
			      { 0x18, 0 }, { 0x1c, 0 }, { 0x20, 0 }, { 0x24, 0 }, { 0x28, 0 } };
	u32 w[2] = { 0, 0 };
	u32 ans[9];
	int i;

	if (n > 8)
		return -EINVAL;
	for (i = 0; i < n; i++)
		w[i / 4] |= (u32)b[i] << (8 * (i % 4));
	p[1].val = w[0];
	p[2].val = w[1];
	return mz_cmd(f, 0x20, p, ARRAY_SIZE(p), ans, 1000, false);
}

/* read n (<= 32) bytes from the MCU bridge 0x66 */
static int mz_i2c66_read(struct mz_fn *f, u8 *b, int n)
{
	const struct mz_par p[] = { { 0x08, n << 16 | 0x100 | 0x66 } };
	u32 ans[9];
	int i, ret;

	if (n > 32)
		return -EINVAL;
	ret = mz_cmd(f, 0x20, p, 1, ans, 1000, false);
	for (i = 0; !ret && i < n; i++)
		b[i] = ans[1 + i / 4] >> (8 * (i % 4));
	return ret;
}

/* MCU request as in the Windows driver: ab 03 <3 bytes>, 150 ms, read 3 bytes */
static int mz_mcu_req(struct mz_fn *f, u8 a, u8 b, u8 c, u8 *r)
{
	const u8 w[5] = { 0x55 << 1 | 1, 3, a, b, c };
	int ret = mz_i2c66_write(f, w, 5);

	if (ret)
		return ret;
	msleep(150);
	return mz_i2c66_read(f, r, 3);
}

static void mz_edid_read(struct mz_card *c, int which)
{
	struct mz_fn *f = c->main;
	struct device *dev = &f->pdev->dev;
	u8 code = which == 2 ? 0x62 : 0x5c;	/* never 0x59 (update) */
	u8 r[3], *e;
	int i, ret, sum = 0, sum2 = 0;

	e = kzalloc(256, GFP_KERNEL);
	if (!e)
		return;
	ret = mz_mcu_req(f, 0x12, 0x34, code, r);
	for (i = 0; !ret && i < 50 && !(r[0] == 0x51 && r[1] == 0x10 && r[2] == 0x35); i++) {
		msleep(100);
		ret = mz_i2c66_read(f, r, 3);
	}
	dev_info(dev, "edid_read %s: enter %d, answer %3ph after %d polls\n",
		 which == 2 ? "monitor" : "own", ret, r, i);
	if (!ret && r[0] == 0x51 && r[1] == 0x10 && r[2] == 0x35) {
		for (i = 0; i < 256 && !ret; i += 16) {
			const u8 w[2] = { 0x55, i };

			ret = mz_i2c66_write(f, w, 2);
			ret = ret ?: mz_i2c66_read(f, e + i, 16);
		}
		for (i = 0; i < 128; i++) {
			sum += e[i];
			sum2 += e[128 + i];
		}
		dev_info(dev, "edid_read: data %d, block sums %02x %02x (00 00 = valid)\n", ret,
			 (u8)sum, (u8)sum2);
		for (i = 0; !ret && i < 256; i += 16)
			dev_info(dev, "edid %02x: %16ph\n", i, e + i);
	}
	/* leave the EDID mode in any case: cc f0 <code> as Windows sends it */
	for (i = 0; i < 3; i++) {
		ret = mz_mcu_req(f, 0xcc, 0xf0, code, r);
		if (!ret && r[0] == 0x51 && r[1] == 0x10 && r[2] == 0x31)
			break;
		msleep(100);
	}
	dev_info(dev, "edid_read: exit %d, answer %3ph after %d tries\n", ret, r, i + 1);
	{
		const u8 z[2] = { 0, 0 };

		mz_i2c66_write(f, z, 2);
	}
	kfree(e);
}

static bool mz_sig_equal(const struct mz_signal *a, const struct mz_signal *b)
{
	return a->ok == b->ok && a->hact == b->hact && a->vact == b->vact && a->fps == b->fps &&
	       a->htot == b->htot && a->vtot == b->vtot && a->sync_flags == b->sync_flags;
}

static int mz_stream_start_fn(struct mz_fn *f, const struct mz_signal *s)
{
	u32 fps = s->fps, w4 = s->hact / 4, h = s->vact;
	u32 mode = (u64)s->htot * s->vtot * fps > 340000000ULL ? 7 : 5;	/* 7 only seen with 4K60 */
	int n, ret;

	if (mz_use_422(s))
		mode = 6;	/* planar 4:2:2 */

	w0(f, 0x50, 0); w0(f, 0x54, 0); w0(f, 0x58, 0); w0(f, 0x5c, 0);
	ret = CMD(f, 0x29, { 0x08, 0x06000000 | mode << 16 | fps << 8 }, { 0x0c, h << 16 | w4 },
		  { 0x10, (s->sync_flags >> 1) & 1 }, { 0x14, f->main ? 0x01010101 : 0x02010101 },
		  { 0x18, 0 }, { 0x1c, h << 16 | w4 }, { 0x20, 0x000a0000 },
		  { 0x24, f->main ? 0x04000100 : 0x05000100 }, { 0x28, 0x80800001 });
	ret = ret ?: CMD(f, 0x2a, { 0x08, 0x00100200 }, { 0x0c, 0xbb80 },
			 { 0x10, f->main ? 0x00080100 : 0x00040100 }, { 0x14, f->main ? 0x101 : 0x100 });
	ret = ret ?: CMD(f, 0x2d, { 0x08, 0x3fff }, { 0x0c, 0x20000000 | fps << 16 }, { 0x10, 0x01000018 },
			 { 0x14, 0x400000 }, { 0x18, 0x07000000 }, { 0x1c, 0 }, { 0x20, 0 }, { 0x24, 0 },
			 { 0x28, 0 }, { 0x2c, 0x00050033 });
	ret = ret ?: CMD(f, 0x2d, { 0x08, 0x3fff }, { 0x0c, 0x1e000100 | fps << 16 }, { 0x10, 0x01000018 },
			 { 0x14, 0x3d0900 }, { 0x18, 0x07000000 }, { 0x1c, 0 }, { 0x20, 0 }, { 0x24, 0 },
			 { 0x28, 0 }, { 0x2c, 0x00050033 });
	ret = ret ?: CMD(f, 0x31, { 0x08, 0x1f }, { 0x0c, fps << 8 }, { 0x10, 1 }, { 0x14, 0x10000 }, { 0x18, 0 });
	for (n = 0; n < 0x30 && !ret; n++)
		ret = CMD(f, 0x50, { 0x08, 0x0a000000 | (n >> 1) << 16 | (n & 1) * 0x80 },
			  { 0x0c, 0 }, { 0x10, 0 }, { 0x14, 0 }, { 0x18, 0 }, { 0x1c, 0 }, { 0x20, 0 },
			  { 0x24, 0 }, { 0x28, 0 }, { 0x2c, 0 });
	ret = ret ?: CMD(f, 0x62, { 0x08, 0x10000 }, { 0x0c, 0 });
	ret = ret ?: CMD(f, 0x51, { 0x08, 0 }, { 0x0c, 0 }, { 0x10, 0 }, { 0x14, 1 });
	ret = ret ?: CMD(f, 0x51, { 0x08, 0x100 }, { 0x0c, 0 }, { 0x10, 0 }, { 0x14, 1 });
	if (!ret) {
		const struct mz_par p[] = { { 0x08, 0xffffffff } };

		mz_cmd(f, 0x06, p, 1, NULL, 200, false);	/* completes with a frame IRQ instead of 0x800 */
	}
	return ret;
}

static void mz_stream_stop_locked(struct mz_card *c)
{
	const struct mz_par p[] = { { 0x08, 0xffffffff } };
	int i;

	if (!c->streaming)
		return;
	for (i = 0; i < NFN; i++)
		mz_cmd(c->fn[i], 0x07, p, 1, NULL, 500, false);
	c->streaming = false;
}

/* same order as Windows: main function first */
static int mz_stream_start_locked(struct mz_card *c)
{
	int i, ret;

	if (c->streaming)
		return 0;
	if (!c->sig.ok)
		return -ENOLINK;
	c->stream_sig = c->sig;
	c->range_full_seen = false;
	c->range_frames = 0;
	c->range_hits = 0;
	for (i = 0; i < NFN; i++)
		WRITE_ONCE(c->fn[i]->vidx, -1);
	ret = mz_stream_start_fn(c->main, &c->sig);
	for (i = 0; i < NFN && !ret; i++)
		if (c->fn[i] != c->main)
			ret = mz_stream_start_fn(c->fn[i], &c->sig);
	c->streaming = true;
	if (ret)
		mz_stream_stop_locked(c);
	return ret;
}

/*
 * Video needs a signal (the format must match). Audio may open without a signal:
 * PipeWire opens the device when it creates the source, also right after loading.
 * The stream then starts as soon as a stable signal is present (mz_poll), until then silence.
 */
static int mz_user_get(struct mz_card *c, bool video)
{
	int ret = 0;

	mutex_lock(&c->lock);
	if (c->dead) {
		ret = -ENODEV;
	} else if (video && !c->sig.ok) {
		ret = -ENOLINK;
	} else {
		c->users++;
		if (!c->streaming && c->sig.ok)
			ret = mz_stream_start_locked(c);
		if (ret && !video) {
			dev_warn(&c->main->pdev->dev, "stream start for audio failed: %d (delivering silence)\n", ret);
			ret = 0;
		}
		if (ret)
			c->users--;
	}
	mutex_unlock(&c->lock);
	return ret;
}

static void mz_user_put(struct mz_card *c)
{
	mutex_lock(&c->lock);
	if (c->users > 0 && --c->users == 0)
		mz_stream_stop_locked(c);
	mutex_unlock(&c->lock);
}

static void mz_fmt_fill(struct v4l2_pix_format *f, const struct mz_signal *s)
{

	f->width = s->ok ? s->hact : 1920;
	f->height = s->ok ? s->vact : 1080;
	f->field = V4L2_FIELD_NONE;
	if (mz_use_422(s)) {
		f->pixelformat = yuv422 == 2 ? V4L2_PIX_FMT_UYVY : V4L2_PIX_FMT_YUYV;
		f->bytesperline = f->width * 2;
		f->sizeimage = f->width * f->height * 2;
	} else {
		f->pixelformat = V4L2_PIX_FMT_YUV420;
		f->bytesperline = f->width;
		f->sizeimage = f->width * f->height * 3 / 2;
	}
	f->colorspace = V4L2_COLORSPACE_REC709;
	f->ycbcr_enc = V4L2_YCBCR_ENC_709;
	f->quantization = V4L2_QUANTIZATION_LIM_RANGE;
	f->xfer_func = V4L2_XFER_FUNC_709;
}

static void mz_fmt_from_signal(struct mz_card *c, const struct mz_signal *s)
{
	mz_fmt_fill(&c->fmt, s);
}

static void mz_source_changed(struct mz_card *c)
{
	static const struct v4l2_event ev = {
		.type = V4L2_EVENT_SOURCE_CHANGE,
		.u.src_change.changes = V4L2_EVENT_SRC_CH_RESOLUTION,
	};

	if (video_is_registered(&c->vdev))
		v4l2_event_queue(&c->vdev, &ev);
}

/*
 * Check the signal every 150 ms (as Windows does). If it changes, the stream is stopped at once (0x07).
 * A new signal is only accepted after 20 identical queries (3 s): after init the HDMI input
 * restarts and the source often switches mode once more (hotplug).
 */
static void mz_poll(struct work_struct *w)
{
	struct mz_card *c = container_of(to_delayed_work(w), struct mz_card, poll_work);
	struct mz_signal s;
	bool event = false, fmt_err = false, accepted = false;
	int i;

	if (c->dead || c->main->gone)
		return;
	if (mz_read_signal(c, &s) == 0) {
		if (mz_sig_equal(&s, &c->cand)) {
			c->cand_n++;
		} else {
			c->cand = s;
			c->cand_n = 0;
		}
		mutex_lock(&c->lock);
		if (!mz_sig_equal(&s, &c->sig)) {
			if (c->sig.ok) {
				dev_info(&c->main->pdev->dev, "signal changed – stream stopped\n");
				mz_stream_stop_locked(c);
				memset(&c->sig, 0, sizeof(c->sig));
				event = true;
			}
			if (s.ok && c->cand_n >= 20) {
				dev_info(&c->main->pdev->dev, "signal: %ux%u@%u (total %ux%u, flags 0x%02x)\n",
					 s.hact, s.vact, s.fps, s.htot, s.vtot, s.sync_flags);
				c->sig = s;
				if (c->users > 0)
					mz_stream_start_locked(c);
				accepted = true;
				c->mcu22_done = false;
				event = true;
			}
		}
		mutex_unlock(&c->lock);
		/*
		 * Follow the source size only while no buffers are allocated: buffers sized for
		 * the old format would otherwise receive a bigger frame (fix by Nakildias,
		 * github.com/Nakildias/mz0380). Checked on every poll, so the size also follows
		 * once the buffers are released. vlock is the vb2 queue lock and is taken
		 * before c->lock, as in start_streaming.
		 */
		if (accepted)
			mutex_lock(&c->vlock);
		if (accepted || mutex_trylock(&c->vlock)) {
			mutex_lock(&c->lock);
			if (c->sig.ok && (c->sig.hact != c->fmt.width || c->sig.vact != c->fmt.height ||
					  mz_use_422(&c->sig) != (c->fmt.pixelformat != V4L2_PIX_FMT_YUV420))) {
				if (!vb2_is_busy(&c->q))
					mz_fmt_from_signal(c, &c->sig);
				else if (accepted)
					fmt_err = true;	/* application must restart with the new format */
			}
			mutex_unlock(&c->lock);
			mutex_unlock(&c->vlock);
		}
		if (fmt_err)
			vb2_queue_error(&c->q);
		if (event)
			mz_source_changed(c);
		i = READ_ONCE(edid_read);
		if (i == 1 || i == 2) {
			WRITE_ONCE(edid_read, 0);
			mz_edid_read(c, i);
		} else if (i) {
			WRITE_ONCE(edid_read, 0);
		}
		/* a module parameter written at runtime moves the control (and so takes effect) */
		i = READ_ONCE(range_fix);
		if (i != c->rf_param) {
			c->rf_param = i;
			if (i >= 0 && i <= 3)
				v4l2_ctrl_s_ctrl(c->c_rf, i);
		}
		i = READ_ONCE(hw_range);
		if (i != c->hr_param) {
			c->hr_param = i;
			if (i >= 0 && i <= 2)
				v4l2_ctrl_s_ctrl(c->c_hr, i);
		}
		mz_set_picture(c);
		mz_update_status(c);
		if (!READ_ONCE(probe_mcu22)) {
			c->mcu22_done = false;	/* switching it on again probes again */
		} else if (c->sig.ok && !c->mcu22_done) {
			c->mcu22_done = true;
			mz_probe_mcu22(c);
		}
	}
	if (++c->tick % 7 == 0)
		for (i = 0; i < NFN; i++)
			mz_set_time(c->fn[i]);
	queue_delayed_work(c->wq, &c->poll_work, msecs_to_jiffies(150));
}

/* ------------------------------------------------------------------ Frame assembly */
static void mz_copy(u8 *d, const u8 *s, u32 n, const u8 *lut)
{
	u32 i;

	if (!lut) {
		memcpy(d, s, n);
		return;
	}
	for (i = 0; i + 4 <= n; i += 4) {
		d[i] = lut[s[i]];
		d[i + 1] = lut[s[i + 1]];
		d[i + 2] = lut[s[i + 2]];
		d[i + 3] = lut[s[i + 3]];
	}
	for (; i < n; i++)
		d[i] = lut[s[i]];
}

/*
 * 4:2:2: the card writes each stripe planar (Y w4×h, then Cb and Cr (w4/2)×h, measured
 * 2026-12-19); one row is packed here into YUYV (yfirst) or UYVY. Luts may be NULL.
 */
static void mz_pack422(u8 *d, const u8 *y, const u8 *u, const u8 *v, u32 w, const u8 *ly,
		       const u8 *lc, bool yfirst)
{
	u32 i;

	if (!ly) {
		for (i = 0; i < w / 2; i++, d += 4) {
			d[yfirst ? 0 : 1] = y[2 * i];
			d[yfirst ? 2 : 3] = y[2 * i + 1];
			d[yfirst ? 1 : 0] = u[i];
			d[yfirst ? 3 : 2] = v[i];
		}
		return;
	}
	for (i = 0; i < w / 2; i++, d += 4) {
		d[yfirst ? 0 : 1] = ly[y[2 * i]];
		d[yfirst ? 2 : 3] = ly[y[2 * i + 1]];
		d[yfirst ? 1 : 0] = lc[u[i]];
		d[yfirst ? 3 : 2] = lc[v[i]];
	}
}

static void mz_frame(struct work_struct *w)
{
	struct mz_card *c = container_of(w, struct mz_card, frame_work);
	u32 w4 = c->fmt.width / 4, h = c->fmt.height, W = c->fmt.width;
	bool p422 = c->fmt.pixelformat != V4L2_PIX_FMT_YUV420;
	u32 size = p422 ? W * h * 2 : W * h * 3 / 2;
	struct mz_buf *b = NULL;
	const u8 *ly = NULL, *lc = NULL;
	unsigned long fl;
	int idx[NFN], k, y;
	u64 t0, dt;
	int mode;
	u8 *dst;

	spin_lock_irqsave(&c->slock, fl);
	memcpy(idx, c->idx_snap, sizeof(idx));
	if (!list_empty(&c->bufs)) {
		b = list_first_entry(&c->bufs, struct mz_buf, list);
		list_del(&b->list);
	}
	spin_unlock_irqrestore(&c->slock, fl);

	if (!b) {
		c->drops++;
		goto out;
	}
	/* last line of defence: never write a frame bigger than the buffer */
	if (!c->streaming || c->stream_sig.hact != W || c->stream_sig.vact != h ||
	    mz_use_422(&c->stream_sig) != p422 || vb2_plane_size(&b->vb.vb2_buf, 0) < size) {
		vb2_buffer_done(&b->vb.vb2_buf, VB2_BUF_STATE_ERROR);
		goto out;
	}
	t0 = ktime_get_ns();
	mode = READ_ONCE(c->range_mode);
	c->range_fixed = mode == 2 || ((mode == 1 || mode == 3) &&
					 !(c->stream_sig.sync_flags & SIG_RANGE_MASK));
	if (c->range_fixed && mode == 3) {
		u32 n = 0;

		if (!c->range_full_seen && ++c->range_frames > RANGE_SKIP_FRAMES) {
			for (k = 0; k < NFN; k++) {
				const u8 *src = c->fn[k]->vbuf[idx[c->fn[k]->pos]];

				/* the Y plane comes first in I420 and in the card's planar 4:2:2 */
				n += mz_count_fullscale(src, w4, h, w4);
			}
			c->range_hits = n >= RANGE_PROOF_PX ? c->range_hits + 1 : 0;
			if (c->range_hits >= RANGE_PROOF_FRAMES) {
				c->range_full_seen = true;
				dev_info(&c->main->pdev->dev,
					 "range_fix: content is full scale (%u sampled pixels outside Y 17..234), no correction for this stream\n",
					 n);
			}
		}
		if (c->range_full_seen)
			c->range_fixed = false;
	}
	if (c->range_fixed) {
		ly = mz_lut_y;
		lc = mz_lut_c;
	}
	dst = vb2_plane_vaddr(&b->vb.vb2_buf, 0);
	for (k = 0; k < NFN; k++) {
		struct mz_fn *f = NULL;
		const u8 *src;
		int i;

		for (i = 0; i < NFN; i++)
			if (c->fn[i]->pos == k)
				f = c->fn[i];
		src = f->vbuf[idx[k]];
		if (p422) {
			const u8 *su = src + w4 * h, *sv = su + w4 / 2 * h;

			for (y = 0; y < h; y++)
				mz_pack422(dst + y * W * 2 + k * w4 * 2, src + y * w4, su + y * (w4 / 2),
					   sv + y * (w4 / 2), w4, ly, lc, yuv422 == 1);
			continue;
		}
		for (y = 0; y < h; y++)
			mz_copy(dst + y * W + k * w4, src + y * w4, w4, ly);
		src += w4 * h;
		for (y = 0; y < h / 2; y++)
			mz_copy(dst + W * h + y * (W / 2) + k * (w4 / 2), src + y * (w4 / 2), w4 / 2, lc);
		src += w4 * h / 4;
		for (y = 0; y < h / 2; y++)
			mz_copy(dst + W * h * 5 / 4 + y * (W / 2) + k * (w4 / 2), src + y * (w4 / 2), w4 / 2,
				lc);
	}
	dt = ktime_get_ns() - t0;
	c->asm_ns += dt;
	if (dt > c->asm_ns_max)
		c->asm_ns_max = dt;
	vb2_set_plane_payload(&b->vb.vb2_buf, 0, size);
	b->vb.vb2_buf.timestamp = ktime_get_ns();
	b->vb.sequence = c->seq++;
	c->sets++;
	b->vb.field = V4L2_FIELD_NONE;
	vb2_buffer_done(&b->vb.vb2_buf, VB2_BUF_STATE_DONE);
out:
	spin_lock_irqsave(&c->slock, fl);
	c->frame_pending = false;
	spin_unlock_irqrestore(&c->slock, fl);
}

/* ------------------------------------------------------------------ vb2 */
static int mz_queue_setup(struct vb2_queue *q, unsigned int *nb, unsigned int *np,
			  unsigned int sizes[], struct device *alloc[])
{
	struct mz_card *c = vb2_get_drv_priv(q);

	if (*np)
		return sizes[0] < c->fmt.sizeimage ? -EINVAL : 0;
	*np = 1;
	sizes[0] = c->fmt.sizeimage;
	if (*nb < 3)
		*nb = 3;
	return 0;
}

static int mz_buf_prepare(struct vb2_buffer *vb)
{
	struct mz_card *c = vb2_get_drv_priv(vb->vb2_queue);

	if (vb2_plane_size(vb, 0) < c->fmt.sizeimage)
		return -EINVAL;
	return 0;
}

static void mz_buf_queue(struct vb2_buffer *vb)
{
	struct mz_card *c = vb2_get_drv_priv(vb->vb2_queue);
	struct mz_buf *b = container_of(to_vb2_v4l2_buffer(vb), struct mz_buf, vb);
	unsigned long fl;

	spin_lock_irqsave(&c->slock, fl);
	list_add_tail(&b->list, &c->bufs);
	spin_unlock_irqrestore(&c->slock, fl);
}

static void mz_bufs_return(struct mz_card *c, enum vb2_buffer_state st)
{
	struct mz_buf *b, *n;
	unsigned long fl;

	spin_lock_irqsave(&c->slock, fl);
	list_for_each_entry_safe(b, n, &c->bufs, list) {
		list_del(&b->list);
		vb2_buffer_done(&b->vb.vb2_buf, st);
	}
	spin_unlock_irqrestore(&c->slock, fl);
}

static int mz_start_streaming(struct vb2_queue *q, unsigned int count)
{
	struct mz_card *c = vb2_get_drv_priv(q);
	int ret;

	mutex_lock(&c->lock);
	ret = (c->sig.ok && c->sig.hact == c->fmt.width && c->sig.vact == c->fmt.height) ? 0 : -ENOLINK;
	mutex_unlock(&c->lock);
	if (!ret)
		ret = mz_user_get(c, true);
	if (ret) {
		mz_bufs_return(c, VB2_BUF_STATE_QUEUED);
		return ret;
	}
	c->seq = 0;
	c->v_on = true;
	return 0;
}

static void mz_stop_streaming(struct vb2_queue *q)
{
	struct mz_card *c = vb2_get_drv_priv(q);

	c->v_on = false;
	flush_work(&c->frame_work);
	mz_user_put(c);
	mz_bufs_return(c, VB2_BUF_STATE_ERROR);
}

static const struct vb2_ops mz_qops = {
	.queue_setup = mz_queue_setup,
	.buf_prepare = mz_buf_prepare,
	.buf_queue = mz_buf_queue,
	.start_streaming = mz_start_streaming,
	.stop_streaming = mz_stop_streaming,
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 15, 0)
	.wait_prepare = vb2_ops_wait_prepare,
	.wait_finish = vb2_ops_wait_finish,
#endif
};

/* ------------------------------------------------------------------ V4L2 ioctls */
static int mz_querycap(struct file *file, void *fh, struct v4l2_capability *cap)
{
	struct mz_card *c = video_drvdata(file);

	strscpy(cap->driver, DRV_NAME, sizeof(cap->driver));
	strscpy(cap->card, "Elgato 4K60 Pro MK.1", sizeof(cap->card));
	snprintf(cap->bus_info, sizeof(cap->bus_info), "PCI:%s", pci_name(c->main->pdev));
	return 0;
}

static int mz_enum_fmt(struct file *file, void *fh, struct v4l2_fmtdesc *f)
{
	struct mz_card *c = video_drvdata(file);

	if (f->index)
		return -EINVAL;
	mutex_lock(&c->lock);
	f->pixelformat = c->fmt.pixelformat;	/* only the format of the current signal */
	mutex_unlock(&c->lock);
	return 0;
}

static int mz_g_fmt(struct file *file, void *fh, struct v4l2_format *f)
{
	struct mz_card *c = video_drvdata(file);

	f->fmt.pix = c->fmt;
	return 0;
}

static int mz_s_fmt(struct file *file, void *fh, struct v4l2_format *f)
{
	struct mz_card *c = video_drvdata(file);

	if (vb2_is_busy(&c->q))
		return -EBUSY;
	mutex_lock(&c->lock);
	mz_fmt_from_signal(c, &c->sig);		/* the source dictates the size */
	mutex_unlock(&c->lock);
	f->fmt.pix = c->fmt;
	return 0;
}

static int mz_try_fmt(struct file *file, void *fh, struct v4l2_format *f)
{
	struct mz_card *c = video_drvdata(file);
	struct mz_signal sig;

	mutex_lock(&c->lock);
	sig = c->sig;
	mutex_unlock(&c->lock);
	mz_fmt_fill(&f->fmt.pix, &sig);
	return 0;
}

static int mz_enum_framesizes(struct file *file, void *fh, struct v4l2_frmsizeenum *fs)
{
	struct mz_card *c = video_drvdata(file);

	if (fs->index || fs->pixel_format != c->fmt.pixelformat)
		return -EINVAL;
	fs->type = V4L2_FRMSIZE_TYPE_DISCRETE;
	fs->discrete.width = c->fmt.width;
	fs->discrete.height = c->fmt.height;
	return 0;
}

static int mz_enum_frameintervals(struct file *file, void *fh, struct v4l2_frmivalenum *fi)
{
	struct mz_card *c = video_drvdata(file);

	if (fi->index || fi->pixel_format != c->fmt.pixelformat ||
	    fi->width != c->fmt.width || fi->height != c->fmt.height)
		return -EINVAL;
	fi->type = V4L2_FRMIVAL_TYPE_DISCRETE;
	fi->discrete.numerator = 1;
	fi->discrete.denominator = c->sig.ok ? c->sig.fps : 60;
	return 0;
}

static int mz_g_parm(struct file *file, void *fh, struct v4l2_streamparm *a)
{
	struct mz_card *c = video_drvdata(file);

	if (a->type != V4L2_BUF_TYPE_VIDEO_CAPTURE)
		return -EINVAL;
	a->parm.capture.capability = V4L2_CAP_TIMEPERFRAME;
	a->parm.capture.timeperframe.numerator = 1;
	a->parm.capture.timeperframe.denominator = c->sig.ok ? c->sig.fps : 60;
	a->parm.capture.readbuffers = 3;
	return 0;
}

static int mz_enum_input(struct file *file, void *fh, struct v4l2_input *i)
{
	struct mz_card *c = video_drvdata(file);

	if (i->index)
		return -EINVAL;
	i->type = V4L2_INPUT_TYPE_CAMERA;
	strscpy(i->name, "HDMI", sizeof(i->name));
	i->capabilities = V4L2_IN_CAP_DV_TIMINGS;
	i->status = c->sig.ok ? 0 : V4L2_IN_ST_NO_SIGNAL;
	return 0;
}

static int mz_g_input(struct file *file, void *fh, unsigned int *i)
{
	*i = 0;
	return 0;
}

static int mz_s_input(struct file *file, void *fh, unsigned int i)
{
	return i ? -EINVAL : 0;
}

static const struct v4l2_dv_timings_cap mz_dv_cap = {
	.type = V4L2_DV_BT_656_1120,
	.bt = {
		.min_width = 640, .max_width = 3840, .min_height = 480, .max_height = 2160,
		.min_pixelclock = 25000000, .max_pixelclock = 600000000,
		.standards = V4L2_DV_BT_STD_CEA861 | V4L2_DV_BT_STD_DMT | V4L2_DV_BT_STD_CVT,
		.capabilities = V4L2_DV_BT_CAP_PROGRESSIVE,
	},
};

static void mz_sig_timings(const struct mz_signal *s, struct v4l2_dv_timings *t)
{
	struct v4l2_bt_timings *bt = &t->bt;

	memset(t, 0, sizeof(*t));
	t->type = V4L2_DV_BT_656_1120;
	bt->width = s->hact;
	bt->height = s->vact;
	bt->pixelclock = (u64)s->htot * s->vtot * s->fps;
	bt->hbackporch = s->htot - s->hact;	/* split of the blanking interval is unknown */
	bt->vbackporch = s->vtot - s->vact;
	bt->polarities = (s->sync_flags & 2) ? 0 : V4L2_DV_HSYNC_POS_POL;	/* flags bit 1 = negative hsync */
}

static int mz_query_dv_timings(struct file *file, void *fh, struct v4l2_dv_timings *t)
{
	struct mz_card *c = video_drvdata(file);

	if (!c->sig.ok)
		return -ENOLINK;
	mz_sig_timings(&c->sig, t);
	return 0;
}

static int mz_g_dv_timings(struct file *file, void *fh, struct v4l2_dv_timings *t)
{
	return mz_query_dv_timings(file, fh, t) == 0 ? 0 : (memset(t, 0, sizeof(*t)), 0);
}

static int mz_s_dv_timings(struct file *file, void *fh, struct v4l2_dv_timings *t)
{
	struct mz_card *c = video_drvdata(file);
	struct v4l2_dv_timings cur;

	if (vb2_is_busy(&c->q)) {
		/* setting the current timings again must succeed even while busy */
		if (c->sig.ok) {
			mz_sig_timings(&c->sig, &cur);
			if (v4l2_match_dv_timings(t, &cur, 0, false))
				return 0;
		}
		return -EBUSY;
	}
	if (!c->sig.ok || t->bt.width != c->sig.hact || t->bt.height != c->sig.vact)
		return -EINVAL;		/* the card follows the source */
	mutex_lock(&c->lock);
	mz_fmt_from_signal(c, &c->sig);
	mutex_unlock(&c->lock);
	mz_sig_timings(&c->sig, t);
	return 0;
}

static int mz_enum_dv_timings(struct file *file, void *fh, struct v4l2_enum_dv_timings *t)
{
	struct mz_card *c = video_drvdata(file);

	if (t->pad || t->index || !c->sig.ok)
		return -EINVAL;
	mz_sig_timings(&c->sig, &t->timings);
	return 0;
}

static int mz_dv_timings_cap(struct file *file, void *fh, struct v4l2_dv_timings_cap *cap)
{
	if (cap->pad)
		return -EINVAL;
	*cap = mz_dv_cap;
	return 0;
}

static int mz_subscribe_event(struct v4l2_fh *fh, const struct v4l2_event_subscription *sub)
{
	if (sub->type == V4L2_EVENT_SOURCE_CHANGE)
		return v4l2_src_change_event_subscribe(fh, sub);
	return v4l2_ctrl_subscribe_event(fh, sub);
}

static const struct v4l2_ioctl_ops mz_ioctl_ops = {
	.vidioc_querycap = mz_querycap,
	.vidioc_enum_fmt_vid_cap = mz_enum_fmt,
	.vidioc_g_fmt_vid_cap = mz_g_fmt,
	.vidioc_s_fmt_vid_cap = mz_s_fmt,
	.vidioc_try_fmt_vid_cap = mz_try_fmt,
	.vidioc_enum_framesizes = mz_enum_framesizes,
	.vidioc_enum_frameintervals = mz_enum_frameintervals,
	.vidioc_g_parm = mz_g_parm,
	.vidioc_s_parm = mz_g_parm,
	.vidioc_enum_input = mz_enum_input,
	.vidioc_g_input = mz_g_input,
	.vidioc_s_input = mz_s_input,
	.vidioc_query_dv_timings = mz_query_dv_timings,
	.vidioc_g_dv_timings = mz_g_dv_timings,
	.vidioc_s_dv_timings = mz_s_dv_timings,
	.vidioc_enum_dv_timings = mz_enum_dv_timings,
	.vidioc_dv_timings_cap = mz_dv_timings_cap,
	.vidioc_reqbufs = vb2_ioctl_reqbufs,
	.vidioc_create_bufs = vb2_ioctl_create_bufs,
	.vidioc_prepare_buf = vb2_ioctl_prepare_buf,
	.vidioc_querybuf = vb2_ioctl_querybuf,
	.vidioc_qbuf = vb2_ioctl_qbuf,
	.vidioc_dqbuf = vb2_ioctl_dqbuf,
	.vidioc_expbuf = vb2_ioctl_expbuf,
	.vidioc_streamon = vb2_ioctl_streamon,
	.vidioc_streamoff = vb2_ioctl_streamoff,
	/*
	 * no vidioc_log_status: the V4L2 core would print START/END STATUS to the kernel log on
	 * every call, and OBS calls it on every select timeout (every ~80 ms)
	 */
	.vidioc_subscribe_event = mz_subscribe_event,
	.vidioc_unsubscribe_event = v4l2_event_unsubscribe,
};

static const struct v4l2_file_operations mz_fops = {
	.owner = THIS_MODULE,
	.open = v4l2_fh_open,
	.release = vb2_fop_release,
	.read = vb2_fop_read,
	.poll = vb2_fop_poll,
	.mmap = vb2_fop_mmap,
	.unlocked_ioctl = video_ioctl2,
};

/* ------------------------------------------------------------------ ALSA */
static const struct snd_pcm_hardware mz_pcm_hw = {
	.info = SNDRV_PCM_INFO_MMAP | SNDRV_PCM_INFO_MMAP_VALID | SNDRV_PCM_INFO_INTERLEAVED |
		SNDRV_PCM_INFO_BLOCK_TRANSFER |
		/*
		 * The position only advances in whole periods (one card buffer per IRQ). BATCH tells
		 * user space so; PipeWire then wakes on period IRQs instead of estimating the card
		 * clock with a timer. Without it a follower output (e.g. live listening on onboard
		 * audio) ran dry every few seconds and crackled (seen 2026-12-20, cured by disable-tsched).
		 */
		SNDRV_PCM_INFO_BATCH,
	.formats = SNDRV_PCM_FMTBIT_S16_LE,
	.rates = SNDRV_PCM_RATE_48000,
	.rate_min = 48000,
	.rate_max = 48000,
	.channels_min = 2,
	.channels_max = 2,
	.buffer_bytes_max = ABUF_SIZE * 64,
	.period_bytes_min = ABUF_SIZE,
	.period_bytes_max = ABUF_SIZE,
	.periods_min = 2,
	.periods_max = 64,
};

/*
 * c->sub, c->a_on and the copy into the ALSA buffer are all under c->alock, and
 * TRIGGER_STOP clears a_on under the same lock. Once STOP has returned no copy is
 * running or can start, so hw_free/close can release the buffer safely.
 * Fix by Nakildias (github.com/Nakildias/mz0380).
 */
static void mz_audio_irq(struct mz_card *c, struct mz_fn *f, u32 idx)
{
	struct snd_pcm_substream *s;
	struct snd_pcm_runtime *rt;

	WRITE_ONCE(c->a_last, jiffies);
	spin_lock(&c->alock);
	s = c->sub;
	if (!s || !c->a_on) {
		spin_unlock(&c->alock);
		return;
	}
	rt = s->runtime;
	memcpy(rt->dma_area + c->apos, f->abuf + idx * ABUF_SIZE, ABUF_SIZE);
	c->apos = (c->apos + ABUF_SIZE) % frames_to_bytes(rt, rt->buffer_size);
	spin_unlock(&c->alock);
	snd_pcm_period_elapsed(s);
}

#define SILENCE_NS	(2048ULL * NSEC_PER_SEC / 48000)	/* one period = 42.67 ms */

static enum hrtimer_restart mz_silence_tick(struct hrtimer *t)
{
	struct mz_card *c = container_of(t, struct mz_card, silence);
	struct snd_pcm_substream *s;
	struct snd_pcm_runtime *rt;
	unsigned long fl;

	spin_lock_irqsave(&c->alock, fl);
	s = c->sub;
	if (!s || !c->a_on) {
		spin_unlock_irqrestore(&c->alock, fl);
		return HRTIMER_NORESTART;
	}
	if (!time_after(jiffies, READ_ONCE(c->a_last) + msecs_to_jiffies(100))) {
		spin_unlock_irqrestore(&c->alock, fl);
		hrtimer_forward_now(t, ns_to_ktime(SILENCE_NS));
		return HRTIMER_RESTART;
	}
	rt = s->runtime;
	memset(rt->dma_area + c->apos, 0, ABUF_SIZE);
	c->apos = (c->apos + ABUF_SIZE) % frames_to_bytes(rt, rt->buffer_size);
	spin_unlock_irqrestore(&c->alock, fl);
	snd_pcm_period_elapsed(s);
	hrtimer_forward_now(t, ns_to_ktime(SILENCE_NS));
	return HRTIMER_RESTART;
}

static int mz_pcm_open(struct snd_pcm_substream *s)
{
	struct mz_card *c = snd_pcm_substream_chip(s);
	unsigned long fl;
	int ret;

	s->runtime->hw = mz_pcm_hw;
	ret = snd_pcm_hw_constraint_integer(s->runtime, SNDRV_PCM_HW_PARAM_PERIODS);
	if (ret < 0)
		return ret;
	ret = mz_user_get(c, false);
	if (ret)
		return ret;
	spin_lock_irqsave(&c->alock, fl);
	c->sub = s;
	spin_unlock_irqrestore(&c->alock, fl);
	return 0;
}

static int mz_pcm_close(struct snd_pcm_substream *s)
{
	struct mz_card *c = snd_pcm_substream_chip(s);
	unsigned long fl;

	spin_lock_irqsave(&c->alock, fl);
	c->a_on = false;
	c->sub = NULL;
	spin_unlock_irqrestore(&c->alock, fl);
	hrtimer_cancel(&c->silence);
	mz_user_put(c);
	return 0;
}

static int mz_pcm_prepare(struct snd_pcm_substream *s)
{
	struct mz_card *c = snd_pcm_substream_chip(s);

	c->apos = 0;
	return 0;
}

static int mz_pcm_trigger(struct snd_pcm_substream *s, int cmd)
{
	struct mz_card *c = snd_pcm_substream_chip(s);
	unsigned long fl;

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
		WRITE_ONCE(c->a_last, jiffies);
		spin_lock_irqsave(&c->alock, fl);
		c->a_on = true;
		spin_unlock_irqrestore(&c->alock, fl);
		hrtimer_start(&c->silence, ns_to_ktime(SILENCE_NS), HRTIMER_MODE_REL);
		return 0;
	case SNDRV_PCM_TRIGGER_STOP:
		spin_lock_irqsave(&c->alock, fl);
		c->a_on = false;
		spin_unlock_irqrestore(&c->alock, fl);
		return 0;
	}
	return -EINVAL;
}

static snd_pcm_uframes_t mz_pcm_pointer(struct snd_pcm_substream *s)
{
	struct mz_card *c = snd_pcm_substream_chip(s);

	return bytes_to_frames(s->runtime, READ_ONCE(c->apos));
}

static const struct snd_pcm_ops mz_pcm_ops = {
	.open = mz_pcm_open,
	.close = mz_pcm_close,
	.prepare = mz_pcm_prepare,
	.trigger = mz_pcm_trigger,
	.pointer = mz_pcm_pointer,
};

static int mz_alsa_init(struct mz_card *c)
{
	struct snd_pcm *pcm;
	int ret;

	ret = snd_card_new(&c->main->pdev->dev, -1, NULL, THIS_MODULE, 0, &c->snd);
	if (ret)
		return ret;
	strscpy(c->snd->driver, DRV_NAME, sizeof(c->snd->driver));
	strscpy(c->snd->shortname, "Elgato 4K60 Pro MK.1", sizeof(c->snd->shortname));
	snprintf(c->snd->longname, sizeof(c->snd->longname), "Elgato 4K60 Pro MK.1 HDMI at %s",
		 pci_name(c->main->pdev));
	ret = snd_pcm_new(c->snd, "HDMI", 0, 0, 1, &pcm);
	if (ret)
		goto err;
	pcm->private_data = c;
	strscpy(pcm->name, "HDMI", sizeof(pcm->name));
	snd_pcm_set_ops(pcm, SNDRV_PCM_STREAM_CAPTURE, &mz_pcm_ops);
	snd_pcm_set_managed_buffer_all(pcm, SNDRV_DMA_TYPE_VMALLOC, NULL, 0, 0);
	ret = snd_card_register(c->snd);
	if (!ret)
		return 0;
err:
	snd_card_free(c->snd);
	c->snd = NULL;
	return ret;
}

/* ------------------------------------------------------------------ Controls */
#define MZ_CID_BASE		(V4L2_CID_USER_BASE | 0x1f00)
#define MZ_CID_RANGE_FIX	(MZ_CID_BASE + 0)
#define MZ_CID_HW_RANGE		(MZ_CID_BASE + 1)
#define MZ_CID_SIGNAL		(MZ_CID_BASE + 2)
#define MZ_CID_SIG_WIDTH	(MZ_CID_BASE + 3)
#define MZ_CID_SIG_HEIGHT	(MZ_CID_BASE + 4)
#define MZ_CID_SIG_FPS		(MZ_CID_BASE + 5)
#define MZ_CID_HDCP		(MZ_CID_BASE + 6)
#define MZ_CID_SRC_RANGE	(MZ_CID_BASE + 7)
#define MZ_CID_RANGE_STATE	(MZ_CID_BASE + 8)

static const char * const mz_menu_range_fix[] = {
	"Off", "By signal flags", "Always", "Flags + picture check", NULL };
static const char * const mz_menu_hw_range[] = { "Bypass", "Shrink", "Expand", NULL };
static const char * const mz_menu_hdcp[] = { "No", "Yes", NULL };
static const char * const mz_menu_src_range[] = {
	"No signal", "Limited / not stated", "Full (stated by source)", NULL };
static const char * const mz_menu_range_state[] = {
	"No stream", "Off", "On", "Off (picture is full range)", NULL };

/* only stores the wanted values: pic_work writes the card, serialised with the signal query */
static int mz_s_ctrl(struct v4l2_ctrl *ctrl)
{
	struct mz_card *c = container_of(ctrl->handler, struct mz_card, hdl);

	switch (ctrl->id) {
	case MZ_CID_HW_RANGE:
		WRITE_ONCE(c->pic_req[0], ctrl->val);
		break;
	case V4L2_CID_BRIGHTNESS:
		WRITE_ONCE(c->pic_req[1], ctrl->val);
		break;
	case V4L2_CID_CONTRAST:
		WRITE_ONCE(c->pic_req[2], ctrl->val);
		break;
	case V4L2_CID_SATURATION:
		WRITE_ONCE(c->pic_req[3], ctrl->val);
		break;
	case V4L2_CID_HUE:
		WRITE_ONCE(c->pic_req[4], ctrl->val);
		break;
	case MZ_CID_RANGE_FIX:
		WRITE_ONCE(c->range_mode, ctrl->val);
		return 0;
	default:
		return 0;
	}
	if (!c->dead)
		queue_work(c->wq, &c->pic_work);
	return 0;
}

static const struct v4l2_ctrl_ops mz_ctrl_ops = {
	.s_ctrl = mz_s_ctrl,
};

static struct v4l2_ctrl *mz_ctrl_menu(struct mz_card *c, u32 id, const char *name,
				      const char * const *items, int max, int def, bool ro)
{
	struct v4l2_ctrl_config cfg = {
		.ops = &mz_ctrl_ops, .id = id, .name = name, .type = V4L2_CTRL_TYPE_MENU,
		.max = max, .def = def, .qmenu = items,
		.flags = ro ? V4L2_CTRL_FLAG_READ_ONLY : 0,
	};

	return v4l2_ctrl_new_custom(&c->hdl, &cfg, NULL);
}

static struct v4l2_ctrl *mz_ctrl_ro_int(struct mz_card *c, u32 id, const char *name, int max)
{
	struct v4l2_ctrl_config cfg = {
		.ops = &mz_ctrl_ops, .id = id, .name = name, .type = V4L2_CTRL_TYPE_INTEGER,
		.max = max, .step = 1, .flags = V4L2_CTRL_FLAG_READ_ONLY,
	};

	return v4l2_ctrl_new_custom(&c->hdl, &cfg, NULL);
}

/*
 * Picture settings in the card (brightness, contrast, saturation, hue: 128 = neutral), the colour
 * range options of range_fix and hw_range, and read-only status. Any V4L2 application shows them
 * (OBS: source properties, qv4l2, v4l2-ctl -l); no root needed. The module parameters stay as
 * defaults and, written at runtime, still take effect.
 */
static int mz_ctrls_init(struct mz_card *c)
{
	struct v4l2_ctrl_handler *h = &c->hdl;
	struct v4l2_ctrl_config sig = {
		.ops = &mz_ctrl_ops, .id = MZ_CID_SIGNAL, .name = "Signal",
		.type = V4L2_CTRL_TYPE_STRING, .max = 63, .step = 1,
		.flags = V4L2_CTRL_FLAG_READ_ONLY,
	};
	int rf = READ_ONCE(range_fix), hr = READ_ONCE(hw_range), i;

	c->rf_param = rf;
	c->hr_param = hr;
	rf = clamp(rf, 0, 3);
	hr = clamp(hr, 0, 2);
	c->range_mode = rf;
	c->pic_req[0] = hr;
	c->pic_cur[0] = hr;			/* written by mz_init_peripherals */
	for (i = 1; i < 5; i++)
		c->pic_req[i] = c->pic_cur[i] = 0x80;

	v4l2_ctrl_handler_init(h, 14);
	v4l2_ctrl_new_std(h, &mz_ctrl_ops, V4L2_CID_BRIGHTNESS, 0, 255, 1, 128);
	v4l2_ctrl_new_std(h, &mz_ctrl_ops, V4L2_CID_CONTRAST, 0, 255, 1, 128);
	v4l2_ctrl_new_std(h, &mz_ctrl_ops, V4L2_CID_SATURATION, 0, 255, 1, 128);
	v4l2_ctrl_new_std(h, &mz_ctrl_ops, V4L2_CID_HUE, 0, 255, 1, 128);
	c->c_rf = mz_ctrl_menu(c, MZ_CID_RANGE_FIX, "Colour Range Correction", mz_menu_range_fix,
			       3, rf, false);
	c->c_hr = mz_ctrl_menu(c, MZ_CID_HW_RANGE, "Colour Range in Card", mz_menu_hw_range,
			       2, hr, false);
	c->c_sig = v4l2_ctrl_new_custom(h, &sig, NULL);
	c->c_w = mz_ctrl_ro_int(c, MZ_CID_SIG_WIDTH, "Signal Width", 8192);
	c->c_h = mz_ctrl_ro_int(c, MZ_CID_SIG_HEIGHT, "Signal Height", 4320);
	c->c_fps = mz_ctrl_ro_int(c, MZ_CID_SIG_FPS, "Signal Frame Rate", 240);
	c->c_hdcp = mz_ctrl_menu(c, MZ_CID_HDCP, "HDCP Active", mz_menu_hdcp, 1, 0, true);
	c->c_srange = mz_ctrl_menu(c, MZ_CID_SRC_RANGE, "Source Range Flag", mz_menu_src_range,
				   2, 0, true);
	c->c_rstate = mz_ctrl_menu(c, MZ_CID_RANGE_STATE, "Range Correction State",
				   mz_menu_range_state, 3, 0, true);
	if (h->error) {
		i = h->error;
		v4l2_ctrl_handler_free(h);
		return i;
	}
	c->vdev.ctrl_handler = h;
	return 0;
}

/* ------------------------------------------------------------------ Card */
static int mz_v4l2_init(struct mz_card *c)
{
	struct vb2_queue *q = &c->q;
	int ret;

	ret = mz_ctrls_init(c);
	if (ret)
		return ret;
	ret = v4l2_device_register(&c->main->pdev->dev, &c->v4l2);
	if (ret)
		goto err_ctrls;
	mutex_init(&c->vlock);
	INIT_LIST_HEAD(&c->bufs);
	q->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	q->io_modes = VB2_MMAP | VB2_READ | VB2_DMABUF;
	q->drv_priv = c;
	q->buf_struct_size = sizeof(struct mz_buf);
	q->ops = &mz_qops;
	q->mem_ops = &vb2_vmalloc_memops;
	q->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
	q->min_queued_buffers = 2;
	q->lock = &c->vlock;
	q->dev = &c->main->pdev->dev;
	ret = vb2_queue_init(q);
	if (ret)
		goto err;
	strscpy(c->vdev.name, "Elgato 4K60 Pro MK.1", sizeof(c->vdev.name));
	c->vdev.release = video_device_release_empty;
	c->vdev.fops = &mz_fops;
	c->vdev.ioctl_ops = &mz_ioctl_ops;
	c->vdev.v4l2_dev = &c->v4l2;
	c->vdev.queue = q;
	c->vdev.lock = &c->vlock;
	c->vdev.device_caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING | V4L2_CAP_READWRITE;
	video_set_drvdata(&c->vdev, c);
	ret = video_register_device(&c->vdev, VFL_TYPE_VIDEO, -1);
	if (!ret)
		return 0;
err:
	v4l2_device_unregister(&c->v4l2);
err_ctrls:
	v4l2_ctrl_handler_free(&c->hdl);
	c->vdev.ctrl_handler = NULL;
	return ret;
}

/* ------------------------------------------------------------------ IOMMU / trap page */
static bool mz_iommu_ok(struct pci_dev *pdev)
{
	struct iommu_domain *d = iommu_get_domain_for_dev(&pdev->dev);

	return d && (d->type & __IOMMU_DOMAIN_DMA_API);
}

/* the trap page is reserved memory, not System RAM (memmap=4K$0x60000000) */
static bool mz_trap_reserved(void)
{
	return region_intersects(MZ_TRAP_ADDR, MZ_TRAP_SIZE, IORESOURCE_SYSTEM_RAM,
				 IORES_DESC_NONE) == REGION_DISJOINT &&
	       region_intersects(MZ_TRAP_ADDR, MZ_TRAP_SIZE, IORESOURCE_MEM,
				 IORES_DESC_RESERVED) == REGION_INTERSECTS;
}

/* clear the first word of the trap page before the first bus master enable, to see the write */
static void mz_trap_clear(struct pci_dev *pdev)
{
	u32 *p = memremap(MZ_TRAP_ADDR, MZ_TRAP_SIZE, MEMREMAP_WB);

	if (!p)
		return;
	WRITE_ONCE(*p, 0);
	memunmap(p);
	mz_trap_mapped = true;
}

static void mz_trap_report(struct pci_dev *pdev)
{
	u32 *p, v;

	if (!mz_trap_mapped)
		return;
	p = memremap(MZ_TRAP_ADDR, MZ_TRAP_SIZE, MEMREMAP_WB);
	if (!p)
		return;
	v = READ_ONCE(*p);
	memunmap(p);
	dev_info(&pdev->dev, "reserved page 0x60000000: 0x%08x (%s)\n", v,
		 v ? "the card's start-up write landed here, harmless" :
		     "no write, the card only writes once after power-on");
}

/* Counters for bug reports: cat /sys/bus/pci/devices/<main function>/stats */
static ssize_t stats_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct mz_fn *f = dev_get_drvdata(dev);
	struct mz_card *c = f ? f->card : NULL;
	unsigned long fl;
	int i, n = 0;

	if (!c)
		return -ENODEV;
	spin_lock_irqsave(&c->slock, fl);
	n += sysfs_emit_at(buf, n, "signal %ux%u@%u flags 0x%02x\n", c->sig.hact, c->sig.vact,
			   c->sig.fps, c->sig.sync_flags);
	n += sysfs_emit_at(buf, n, "delivered %llu\ndrop_no_buffer %llu\ndrop_busy %llu\n",
			   c->sets, c->drops, c->drops_busy);
	n += sysfs_emit_at(buf, n, "range_fix %s%s\nassembly_us avg %llu max %llu\n",
			   c->range_fixed ? "active" : "inactive",
			   c->range_full_seen ? " (content: full scale seen)" : "",
			   c->sets ? div_u64(c->asm_ns, c->sets * 1000) : 0, div_u64(c->asm_ns_max, 1000));
	for (i = 0; i < NFN; i++)
		if (c->fn[i])
			n += sysfs_emit_at(buf, n, "stripe%d %s frames %llu overruns %llu recovered %llu\n",
					   c->fn[i]->pos, pci_name(c->fn[i]->pdev), c->fn[i]->frames,
					   c->fn[i]->overruns, c->fn[i]->recovered);
	spin_unlock_irqrestore(&c->slock, fl);
	return n;
}
static DEVICE_ATTR_RO(stats);

static void mz_card_init(struct work_struct *w)
{
	struct mz_card *c = container_of(w, struct mz_card, init_work);
	struct mz_fn *sort[NFN];
	int i, j, ret = 0;

	/* stripe order: descending bus number from the left (verified on hardware) */
	memcpy(sort, c->fn, sizeof(sort));
	for (i = 0; i < NFN; i++)
		for (j = i + 1; j < NFN; j++)
			if (sort[j]->pdev->bus->number > sort[i]->pdev->bus->number)
				swap(sort[i], sort[j]);
	for (i = 0; i < NFN; i++)
		sort[i]->pos = i;
	if (!c->main) {
		dev_err(&c->fn[0]->pdev->dev, "no main function (subsystem 000b) found\n");
		return;
	}
	/* main function first, as Windows does */
	ret = mz_window_and_version(c->main);
	for (i = 0; i < NFN && !ret; i++)
		if (c->fn[i] != c->main)
			ret = mz_window_and_version(c->fn[i]);
	for (i = -1; i < NFN && !ret; i++) {
		struct mz_fn *f = i < 0 ? c->main : c->fn[i];

		if (i >= 0 && f == c->main)
			continue;
		mz_set_time(f);
		ret = mz_register_buffers(f);
		ret = ret ?: mz_init_peripherals(f);
	}
	if (ret) {
		dev_err(&c->main->pdev->dev, "initialisation failed (%d)\n", ret);
		return;
	}
	mz_trap_report(c->main->pdev);
	mz_fmt_from_signal(c, &c->sig);
	ret = mz_v4l2_init(c);
	if (ret) {
		dev_err(&c->main->pdev->dev, "V4L2: %d\n", ret);
		return;
	}
	ret = mz_alsa_init(c);
	if (ret)
		dev_warn(&c->main->pdev->dev, "ALSA: %d (video only)\n", ret);
	c->ready = true;
	if (device_create_file(&c->main->pdev->dev, &dev_attr_stats))
		dev_warn(&c->main->pdev->dev, "no stats file\n");
	dev_info(&c->main->pdev->dev, "ready: %s, audio %s (driver %s)\n",
		 video_device_node_name(&c->vdev), c->snd ? "yes" : "no", MZ0380_VERSION);
	queue_delayed_work(c->wq, &c->poll_work, msecs_to_jiffies(150));
}

static void mz_card_teardown(struct mz_card *c)
{
	mutex_lock(&c->lock);
	c->dead = true;
	mutex_unlock(&c->lock);
	cancel_work_sync(&c->init_work);
	cancel_delayed_work_sync(&c->poll_work);
	if (c->main)
		device_remove_file(&c->main->pdev->dev, &dev_attr_stats);
	if (c->snd) {
		snd_card_disconnect(c->snd);
		snd_card_free_when_closed(c->snd);
		c->snd = NULL;
	}
	if (video_is_registered(&c->vdev)) {
		vb2_video_unregister_device(&c->vdev);
		v4l2_device_unregister(&c->v4l2);
	}
	cancel_work_sync(&c->pic_work);	/* no new control calls once the device is unregistered */
	mutex_lock(&c->lock);
	c->users = 0;
	mz_stream_stop_locked(c);
	mutex_unlock(&c->lock);
	cancel_work_sync(&c->frame_work);
}

/* ------------------------------------------------------------------ PCI */
static int mz_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct pci_dev *up = pci_upstream_bridge(pdev);
	struct mz_card *c;
	struct mz_fn *f;
	int i, ret;

	up = up ? pci_upstream_bridge(up) : NULL;
	if (!up)
		return -ENODEV;
	if (!mz_iommu_ok(pdev)) {
		bool resv = mz_trap_reserved();

		if (!resv && !allow_no_iommu) {
			dev_err(&pdev->dev, "no IOMMU DMA translation and 0x60000000 is not reserved: the card would overwrite memory there on start. Enable the IOMMU or boot with memmap=4K$0x60000000. Refusing to load.\n");
			return -EPERM;
		}
		mutex_lock(&mz_cards_lock);
		if (!mz_trap_checked) {
			mz_trap_checked = true;
			if (resv) {
				dev_info(&pdev->dev, "no IOMMU DMA translation, using the reserved page at 0x60000000\n");
				mz_trap_clear(pdev);
			} else {
				dev_warn(&pdev->dev, "allow_no_iommu: memory at 0x60000000 may be overwritten by the card\n");
			}
		}
		mutex_unlock(&mz_cards_lock);
	}
	/* never D3, never reset: the SoCs only recover from that after a full power cycle */
	pdev->dev_flags |= PCI_DEV_FLAGS_NO_D3 | PCI_DEV_FLAGS_NO_BUS_RESET |
			   PCI_DEV_FLAGS_NO_FLR_RESET | PCI_DEV_FLAGS_NO_PM_RESET;
	pci_d3cold_disable(pdev);

	f = devm_kzalloc(&pdev->dev, sizeof(*f), GFP_KERNEL);
	if (!f)
		return -ENOMEM;
	f->pdev = pdev;
	f->main = pdev->subsystem_device == 0x000b;
	mutex_init(&f->cmd_lock);
	init_completion(&f->cmd_done);
	f->vidx = -1;

	ret = pcim_enable_device(pdev);
	if (ret)
		return ret;
	if (pci_resource_len(pdev, 0) != 0x100000 || pci_resource_len(pdev, 5) != 0x1000)
		return -ENODEV;
	f->bar0 = pcim_iomap_region(pdev, 0, DRV_NAME);
	if (IS_ERR(f->bar0))
		return PTR_ERR(f->bar0);
	f->bar5 = pcim_iomap_region(pdev, 5, DRV_NAME);
	if (IS_ERR(f->bar5))
		return PTR_ERR(f->bar5);
	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;
	for (i = 0; i < VBUF_N; i++) {
		f->vbuf[i] = dmam_alloc_coherent(&pdev->dev, VBUF_SIZE, &f->vdma[i],
						 GFP_KERNEL | __GFP_NOWARN);
		if (!f->vbuf[i]) {
			/*
			 * Without IOMMU translation every frame buffer must be physically
			 * contiguous (6.3 MiB, above the page allocator's limit): only CMA
			 * can provide that.
			 */
			dev_err(&pdev->dev, "cannot allocate the frame buffers%s\n",
				mz_iommu_ok(pdev) ? "" :
				" (no IOMMU DMA translation: boot with cma=256M@0-4G)");
			return -ENOMEM;
		}
	}
	f->abuf = dmam_alloc_coherent(&pdev->dev, ABUF_SIZE * ABUF_N, &f->adma, GFP_KERNEL);
	if (!f->abuf)
		return -ENOMEM;

	pci_intx(pdev, 1);
	pci_set_master(pdev);	/* triggers the one-time write to 0x60000000 (blocked by the IOMMU) */
	ret = devm_request_irq(&pdev->dev, pdev->irq, mz_irq, IRQF_SHARED, DRV_NAME, f);
	if (ret)
		return ret;
	pci_set_drvdata(pdev, f);

	mutex_lock(&mz_cards_lock);
	c = NULL;
	{
		struct mz_card *k;

		list_for_each_entry(k, &mz_cards, node)
			if (k->switch_up == up && !k->dead)
				c = k;
	}
	if (!c) {
		c = kzalloc(sizeof(*c), GFP_KERNEL);
		if (!c) {
			mutex_unlock(&mz_cards_lock);
			return -ENOMEM;
		}
		c->switch_up = up;
		mutex_init(&c->lock);
		spin_lock_init(&c->slock);
		spin_lock_init(&c->alock);
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 13, 0)
		hrtimer_setup(&c->silence, mz_silence_tick, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
#else
		hrtimer_init(&c->silence, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
		c->silence.function = mz_silence_tick;
#endif
		INIT_WORK(&c->init_work, mz_card_init);
		INIT_DELAYED_WORK(&c->poll_work, mz_poll);
		INIT_WORK(&c->pic_work, mz_pic_work);
		INIT_WORK(&c->frame_work, mz_frame);
		c->wq = alloc_ordered_workqueue("mz0380", WQ_HIGHPRI);
		c->fwq = alloc_ordered_workqueue("mz0380-frame", WQ_HIGHPRI);
		if (!c->wq || !c->fwq) {
			if (c->wq)
				destroy_workqueue(c->wq);
			if (c->fwq)
				destroy_workqueue(c->fwq);
			kfree(c);
			mutex_unlock(&mz_cards_lock);
			return -ENOMEM;
		}
		list_add(&c->node, &mz_cards);
	}
	if (c->nfn >= NFN) {
		mutex_unlock(&mz_cards_lock);
		return -EBUSY;
	}
	f->card = c;
	c->fn[c->nfn++] = f;
	if (f->main)
		c->main = f;
	if (c->nfn == NFN)
		schedule_work(&c->init_work);	/* don't block probe (MCU delays) */
	mutex_unlock(&mz_cards_lock);
	return 0;
}

static void mz_remove(struct pci_dev *pdev)
{
	struct mz_fn *f = pci_get_drvdata(pdev);
	struct mz_card *c = f->card;
	int i;

	mutex_lock(&mz_cards_lock);
	if (!c->dead)
		mz_card_teardown(c);
	for (i = 0; i < NFN; i++)
		if (c->fn[i] == f)
			c->fn[i] = NULL;
	devm_free_irq(&pdev->dev, pdev->irq, f);	/* no IRQ can touch c after this */
	f->card = NULL;
	c->nfn--;
	pci_clear_master(pdev);		/* no more DMA into buffers that are about to be freed */
	if (c->nfn == 0) {
		list_del(&c->node);
		destroy_workqueue(c->wq);
		destroy_workqueue(c->fwq);
		v4l2_ctrl_handler_free(&c->hdl);	/* no-op if it was never set up */
		kfree(c);
	}
	mutex_unlock(&mz_cards_lock);
}

/* Suspend would put the SoCs into D3 or cut their power → refuse it. */
static int mz_suspend(struct device *dev)
{
	dev_warn(dev, "suspend is not supported with the MK.1 (the card does not survive D3)\n");
	return -EBUSY;
}

static DEFINE_SIMPLE_DEV_PM_OPS(mz_pm, mz_suspend, NULL);

static const struct pci_device_id mz_ids[] = {
	{ PCI_DEVICE_SUB(0x12ab, 0x0371, 0x1cfa, 0x000b) },
	{ PCI_DEVICE_SUB(0x12ab, 0x0371, 0x1cfa, 0x000c) },
	{ }
};
MODULE_DEVICE_TABLE(pci, mz_ids);

static struct pci_driver mz_driver = {
	.name = DRV_NAME,
	.id_table = mz_ids,
	.probe = mz_probe,
	.remove = mz_remove,
	.driver.pm = pm_sleep_ptr(&mz_pm),
};
static int __init mz_init(void)
{
	mz_init_luts();
	return pci_register_driver(&mz_driver);
}

static void __exit mz_exit(void)
{
	pci_unregister_driver(&mz_driver);
}

module_init(mz_init);
module_exit(mz_exit);

MODULE_DESCRIPTION("Elgato Game Capture 4K60 Pro MK.1 (YUAN MZ0380)");
MODULE_LICENSE("GPL");
MODULE_VERSION(MZ0380_VERSION);
