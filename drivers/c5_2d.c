// SPDX-License-Identifier: GPL-2.0-only
/*
 * The 2D engine of Ingenic's X2600 (Vivante GC200, revision 0x4510) in the FlashForge
 * Creator 5, for kernel 6.6. From c5-2d-module, which has the one for the stock kernel
 * and describes the engine. See c5_2d.h for programs.
 *
 * The engine reads one endless list of commands. After an END it only ever repeats
 * what it has read, until the printer restarts, and its soft reset does not help on
 * this revision. So the list is started once and ends in a WAIT and a LINK back to
 * that WAIT. New jobs are hooked on by turning the WAIT into a LINK to them. This is
 * also why the module can't be unloaded: the engine never stops reading its memory.
 */
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/fb.h>
#include <linux/fs.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#include "c5_2d.h"
#include "gc200.h"

#define ENGINE_BASE 0x13100000
#define ENGINE_IRQ (8 + 28) /* the interrupt controller's inputs start at 8 */
#define ENGINE_HZ 600000000 /* as Ingenic's own driver */
#define CPM_CLKGR1 0x10000028
#define CLKGR1_G2D BIT(15)

#define SLOT_SIZE 512 /* bytes of commands: what a job takes at most, or many that are alike */
#define SLOT_WORDS (SLOT_SIZE / 4)
#define SLOTS 128
#define MAX_JOBS 32
#define MAX_PENDING 28 /* submissions, each has one of the engine's 29 free events */
#define MAX_BUFFERS 64
#define MAX_BUFFER_SIZE (4 << 20)
#define WAIT_CYCLES 1000

/* The filter: 9 pixels mixed, at 17 places from one pixel to half way to the next */
#define TAPS 9
#define PHASES 17
#define KERNEL_WORDS ((TAPS * PHASES + 1) / 2)
#define ONE 65536 /* 16.16 */
#define BAND_SIZE (256 << 10) /* what lies between its two directions, part by part */
#define MAX_STEPS 100

#define STRIPE 64 /* bytes: a line of the engine's cache */
/* A quarter turn goes a fifth faster in stripes that are as wide. Up to a panel's width, so
 * that 32 of them fit in the ring. */
#define MOST_STRIPES 31
#define STRIPES_FROM 64 /* rows, for less it is not worth it */

/* From here on the cache is cleaned as a whole, which takes as long as this many rows */
#define MANY_ROWS 128

struct buffer {
	void *cpu;
	dma_addr_t dma;
	u32 size; /* 0: there is none */
	bool pages; /* of its own, not of the screen's second picture */
	unsigned int mappings;
	u32 fence; /* of the last jobs with it */
	u32 written_from, written_to; /* what they write that no wait has returned for */
	struct client *client;
};

struct palette {
	u32 serial; /* 0: there is none */
	struct c5_2d_palette table;
};

struct client {
	struct buffer buffers[MAX_BUFFERS]; /* number 1 is the first */
	struct palette palette;
	struct mutex lock;
};

/* drivers/video/fbdev/core/fbmem.c */
extern struct fb_info *registered_fb[FB_MAX];

static struct engine {
	struct device *dev;
	void __iomem *regs;
	u32 *ring;
	dma_addr_t ring_dma;
	u32 *wait; /* the WAIT it goes round in */
	unsigned int slot; /* the next free one */
	unsigned int slots_used;
	struct mutex submit_lock;

	spinlock_t lock; /* the rest */
	u32 submitted, done; /* fences */
	unsigned int slots_of[MAX_PENDING];
	bool broken;
	wait_queue_head_t progress;

	struct buffer *spare; /* who has the screen's second picture, under submit_lock */
	u32 state[64]; /* what its registers from DE_SRC_ADDRESS on were last set to, */
	u64 known;     /* those that were. Under submit_lock */
	u32 palette, palettes; /* the serial of the one it has, and of the last. Under submit_lock */
	void *band; /* made for the first that is scaled both ways, under submit_lock */
	dma_addr_t band_dma;
} engine;

static bool fence_done(u32 fence)
{
	return (s32)(READ_ONCE(engine.done) - fence) >= 0;
}

static irqreturn_t engine_irq(int irq, void *data)
{
	u32 events = readl(engine.regs + HI_INTR_ACKNOWLEDGE);
	u32 fence;

	if (!events)
		return IRQ_NONE;
	spin_lock(&engine.lock);
	if (events & INTR_AXI_BUS_ERROR) {
		dev_err_ratelimited(engine.dev, "bus error, status %08x\n", readl(engine.regs + HI_AXI_STATUS));
		engine.broken = true;
	}
	/* they finish in order: a later one's event means the earlier ones are done */
	for (fence = engine.submitted; fence != engine.done; fence--) {
		if (events & BIT(fence % MAX_PENDING + 1)) {
			while (engine.done != fence) {
				engine.done++;
				engine.slots_used -= engine.slots_of[engine.done % MAX_PENDING];
			}
			break;
		}
	}
	spin_unlock(&engine.lock);
	wake_up_all(&engine.progress);
	return IRQ_HANDLED;
}

static int engine_wait(u32 fence)
{
	/* 32 jobs of a whole screen take 0.1 s */
	if (!wait_event_timeout(engine.progress, fence_done(fence) || engine.broken, 2 * HZ) && !fence_done(fence)) {
		dev_err(engine.dev, "no answer: idle %08x status %08x. It works again after a restart.\n",
			readl(engine.regs + HI_IDLE_STATE), readl(engine.regs + HI_AXI_STATUS));
		engine.broken = true;
		wake_up_all(&engine.progress);
	}
	return engine.broken ? -EIO : 0;
}

/* Drawing registers keep their values, so only what changes is sent. This one starts the filter. */
static u32 *put(u32 *at, u32 reg, u32 value)
{
	const u32 n = (reg - DE_SRC_ADDRESS) / 4;

	if (reg >= DE_SRC_ADDRESS && n < ARRAY_SIZE(engine.state) && reg != DE_VR_CONFIG) {
		if (engine.known & BIT_ULL(n) && engine.state[n] == value)
			return at;
		engine.known |= BIT_ULL(n);
		engine.state[n] = value;
	}
	*at++ = CMD_LOAD_STATE | 1 << 16 | reg >> 2;
	*at++ = value;
	return at;
}

static u32 engine_format(u32 format)
{
	switch (format) {
	case C5_2D_XRGB8888:
		return DE_FORMAT_X8R8G8B8;
	case C5_2D_ARGB8888:
		return DE_FORMAT_A8R8G8B8;
	case C5_2D_RGB565:
		return DE_FORMAT_R5G6B5;
	case C5_2D_YUYV:
		return DE_FORMAT_YUY2;
	case C5_2D_UYVY:
		return DE_FORMAT_UYVY;
	case C5_2D_INDEX8:
		return DE_FORMAT_INDEX8;
	default:
		return DE_FORMAT_A8;
	}
}

static u32 pixel_size(u32 format)
{
	return format == C5_2D_A8 || format == C5_2D_INDEX8 ? 1 : format <= C5_2D_ARGB8888 ? 4 : 2;
}

static bool is_video(u32 format)
{
	return format == C5_2D_YUYV || format == C5_2D_UYVY;
}

static bool has_source(const struct c5_2d_job *job)
{
	return job->op != C5_2D_FILL && job->op <= C5_2D_XOR;
}

static bool reads_target(const struct c5_2d_job *job)
{
	return job->op != C5_2D_FILL && job->op != C5_2D_COPY && job->op != C5_2D_LINE;
}

/* whether what is read lies on its side */
static bool is_across(const struct c5_2d_job *job)
{
	return job->turn & 1;
}

/* What a slot has the engine do */
struct step {
	enum { STEP_JOB, STEP_KERNEL, STEP_PASS } kind;
	u32 dst, src; /* where the surfaces start */
	/* STEP_JOB */
	const struct c5_2d_job *job;
	const struct palette *palette; /* NULL: it needs none */
	u16 src_w, src_h; /* read from src, 0: as many as are written */
	/* STEP_KERNEL: source pixels for each, 16.16 */
	u32 ratio;
	/* STEP_PASS: the filter in one direction */
	bool down;
	u32 src_format, src_stride, dst_format, dst_stride; /* the engine's formats */
	u16 left, top, right, bottom; /* of the source, it repeats what is at the edge */
	u32 from_x, from_y, ratio_x, ratio_y; /* 16.16 */
	u16 x, y, w, h; /* in dst */
};

/* The commands of a submission, in as many slots as they take */
struct list {
	u32 *at, *start; /* in the slot that is being filled */
	u32 *link;	 /* the one before ends with it, and it has to say how long this one is */
	u32 length;	 /* of the first */
	unsigned int slot, slots;
	/* what is drawn and may still be in the engine's cache */
	bool drawn, filter;
	u32 dst, stride, format, size, from, to, turn;
	u32 left, top, right, bottom; /* around those that were written without being read */
};

static void end_slot(struct list *l)
{
	const u32 length = (l->at - l->start) / 2;

	if (l->link)
		*l->link = CMD_LINK | length;
	else
		l->length = length;
	l->slots++;
}

static void make_room(struct list *l, unsigned int words)
{
	u32 *link = l->at;

	if (l->at - l->start + words + 2 <= SLOT_WORDS)
		return;
	l->slot = (l->slot + 1) % SLOTS;
	l->at++;
	*l->at++ = engine.ring_dma + l->slot * SLOT_SIZE;
	end_slot(l);
	l->link = link;
	l->at = l->start = engine.ring + l->slot * SLOT_WORDS;
}

/* Has the engine finish what it draws and write it to memory before it goes on */
#define FINISH_WORDS 12
static void put_finish(struct list *l)
{
	u32 *at = l->at;

	/* as libdrm's etnaviv test: a rectangle is only sure to be drawn with these after it */
	at = put(at, 4, 0);
	at = put(at, 4, 0);
	at = put(at, 4, 0);
	at = put(at, GL_FLUSH_CACHE, GL_FLUSH_CACHE_PE2D);
	at = put(at, GL_SEMAPHORE_TOKEN, FE_TO_PE);
	*at++ = CMD_STALL;
	*at++ = FE_TO_PE;
	l->at = at;
	l->drawn = l->filter = false;
}

/* Jobs on one surface can follow each other in the cache. One that reads what another has
 * drawn, or draws elsewhere, has to wait for it. So does one with another turn: the engine
 * takes the new angle for what it is still drawing. And one that reads what is there, in a
 * line of the cache that was only written to: it takes the pixels beside those for read. */
static void keep_order(struct list *l, const struct step *step, u32 src_rows)
{
	const struct c5_2d_job *job = step->job;
	const u32 size = job->dst.width | job->dst.height << 16;
	const u32 from = step->dst + job->y * job->dst.stride, to = from + job->h * job->dst.stride;
	const u32 src_from = step->src + job->src_y * job->src.stride, src_to = src_from + src_rows * job->src.stride;
	const bool same = l->dst == step->dst && l->stride == job->dst.stride && l->format == job->dst.format && l->size == size &&
			  l->turn == job->turn;

	const u32 line = STRIPE / pixel_size(job->dst.format);
	const u32 left = round_down(job->x, line), right = round_up(job->x + job->w, line);
	const bool beside = reads_target(job) && left < l->right && l->left < right && job->y < l->bottom && l->top < job->y + job->h;

	if (l->filter || (l->drawn && (!same || beside || (has_source(job) && src_from < l->to && l->from < src_to))))
		put_finish(l);
	if (!l->drawn)
		l->left = l->right = l->top = l->bottom = 0;
	if (!reads_target(job)) {
		const bool first = !l->right;

		l->left = first ? job->x : min_t(u32, l->left, job->x);
		l->top = first ? job->y : min_t(u32, l->top, job->y);
		l->right = max_t(u32, l->right, job->x + job->w);
		l->bottom = max_t(u32, l->bottom, job->y + job->h);
	}
	l->from = l->drawn ? min(l->from, from) : from;
	l->to = l->drawn ? max(l->to, to) : to;
	l->dst = step->dst;
	l->stride = job->dst.stride;
	l->format = job->dst.format;
	l->size = size;
	l->turn = job->turn;
	l->drawn = true;
}

static unsigned int stripes_of(const struct step *step)
{
	const struct c5_2d_job *job = step->job;
	unsigned int stripes;
	u32 wide;

	if (step->kind != STEP_JOB || step->src_w || job->op != C5_2D_COPY || job->h < STRIPES_FROM ||
	    (job->turn != C5_2D_TURN_90 && job->turn != C5_2D_TURN_270))
		return 1;
	wide = STRIPE / pixel_size(job->dst.format);
	stripes = DIV_ROUND_UP(job->x % wide + job->w, wide);
	return stripes <= MOST_STRIPES ? stripes : 1;
}

/* At most: one for the settings, and what the rectangles after the first take */
#define RECTANGLE_WORDS 6
static unsigned int slots_of(const struct step *step)
{
	return 1 + DIV_ROUND_UP((stripes_of(step) - 1) * RECTANGLE_WORDS, SLOT_WORDS - 2 - RECTANGLE_WORDS);
}

static u32 *put_rectangle(u32 *at, u32 src_x, u32 src_y, u32 x, u32 y, u32 w, u32 h)
{
	at = put(at, DE_SRC_ORIGIN, src_x | src_y << 16);
	*at++ = CMD_DRAW_2D | 1 << 8;
	*at++ = 0;
	*at++ = x | y << 16;
	*at++ = (x + w) | (y + h) << 16;
	return at;
}

/* The engine leaves the last pixel out: that is a line of its own */
static u32 *put_line(u32 *at, const struct c5_2d_job *job)
{
	const bool up = job->turn & C5_2D_MIRROR_X;
	const u32 right = job->x + job->w - 1, bottom = job->y + job->h - 1;
	const u32 from = up ? bottom : job->y, to = up ? job->y : bottom;

	*at++ = CMD_DRAW_2D | 2 << 8;
	*at++ = 0;
	*at++ = job->x | from << 16;
	*at++ = right | to << 16;
	*at++ = right | to << 16;
	*at++ = (right + 1) | to << 16;
	return at;
}

static void put_job(struct list *l, const struct step *step)
{
	const struct c5_2d_job *job = step->job;
	unsigned int stripes = stripes_of(step);
	static const u32 angles[] = {0, 6, 5, 4};
	/* what is mixed with what is there, and how */
	static const u32 mixes[C5_2D_LINE + 1] = {
		[C5_2D_BLEND] = DE_ALPHA_MODES_OVER, [C5_2D_MASK] = DE_ALPHA_MODES_OVER, [C5_2D_TINT] = DE_ALPHA_MODES_OVER,
		[C5_2D_ADD] = DE_ALPHA_MODES_ADD, [C5_2D_SOFT_ADD] = DE_ALPHA_MODES_SOFT_ADD, [C5_2D_MULTIPLY] = DE_ALPHA_MODES_MULTIPLY,
	};
	/* one without a source gets its own place as one: a job never reads outside of what was checked */
	const bool reads = has_source(job);
	const struct c5_2d_surface *src = reads ? &job->src : &job->dst;
	const bool line = job->op == C5_2D_LINE, keyed = job->op == C5_2D_KEYED;
	const bool plain = line || job->op == C5_2D_TINT; /* its source is a colour */
	const bool mask = reads && src->format == C5_2D_A8;
	const u32 format = plain ? DE_FORMAT_MONOCHROME : engine_format(src->format);
	const u32 colour = 0xff000000 | job->colour;
	/* the clear value is in the target's own format, twice */
	const u32 r = job->colour >> 16 & 255, g = job->colour >> 8 & 255, b = job->colour & 255;
	const u32 fill = job->dst.format == C5_2D_RGB565 ? ((r >> 3) << 11 | (g >> 2) << 5 | b >> 3) * 0x10001 : colour;
	const bool across = is_across(job);
	u32 command = job->op == C5_2D_FILL ? 0 : line ? DE_DEST_CONFIG_LINE : DE_DEST_CONFIG_BIT_BLT;
	u32 rop = keyed ? DE_ROP_KEYED : job->op == C5_2D_XOR ? DE_ROP_XOR : job->op == C5_2D_INVERT ? DE_ROP_INVERT : DE_ROP_SOURCE;
	/* of a pixel with a palette the engine compares its value, in the highest byte */
	const u32 key = src->format == C5_2D_INDEX8 ? job->colour << 24 : job->colour;
	const u32 key_high = src->format == C5_2D_INDEX8 ? key | 0xffffff : colour;
	u32 *at, modes = mixes[job->op], multiply = 0, at_x, x, y, w = job->w, h = job->h; /* what is read, once turned */
	u32 size = src->width | src->height << 16, ratio_x = 0, ratio_y = 0;

	if (step->src_w) {
		w = across ? step->src_h : step->src_w;
		h = across ? step->src_w : step->src_h;
		command = DE_DEST_CONFIG_STRETCH_BLT;
	}
	/* where the part to read starts in the source once that is turned */
	switch (job->turn & 3) {
	case C5_2D_TURN_90:
		x = src->height - job->src_y - w;
		y = job->src_x;
		break;
	case C5_2D_TURN_180:
		x = src->width - job->src_x - w;
		y = src->height - job->src_y - h;
		break;
	case C5_2D_TURN_270:
		x = job->src_y;
		y = src->width - job->src_x - h;
		break;
	default:
		x = reads ? job->src_x : job->x;
		y = reads ? job->src_y : job->y;
	}
	if (step->src_w) {
		/* corners on corners, and of a row for a single pixel the middle */
		if (job->w == 1) {
			x += w / 2;
			w = 1;
		} else {
			ratio_x = (w - 1) * ONE / (job->w - 1);
		}
		if (job->h == 1) {
			y += h / 2;
			h = 1;
		} else {
			ratio_y = (h - 1) * ONE / (job->h - 1);
		}
		size = w | h << 16;
	}
	keep_order(l, step, step->src_w ? step->src_h : across ? job->w : job->h);
	at = l->at;
	if (modes) {
		multiply = DE_COLOR_MULTIPLY_SRC;
		if (job->alpha < 255) {
			modes |= DE_ALPHA_MODES_SRC_SCALED;
			multiply |= DE_COLOR_MULTIPLY_SRC_GLOBAL_ALPHA;
		}
	}

	at = put(at, DE_SRC_ADDRESS, step->src);
	at = put(at, DE_SRC_STRIDE, src->stride);
	at = put(at, DE_SRC_ROTATION_CONFIG, src->width);
	at = put(at, DE_SRC_CONFIG, format << 24 | (format & 15));
	at = put(at, DE_SRC_SIZE, size);
	at = put(at, DE_SRC_COLOR_BG, keyed ? key : plain ? colour : 0);
	at = put(at, DE_SRC_COLOR_FG, plain ? colour : 0);
	at = put(at, DE_SRC_COLOR_KEY_HIGH, keyed ? key_high : 0);
	at = put(at, DE_STRETCH_FACTOR_LOW, ratio_x);
	at = put(at, DE_STRETCH_FACTOR_HIGH, ratio_y);
	at = put(at, DE_DEST_ADDRESS, step->dst);
	at = put(at, DE_DEST_STRIDE, job->dst.stride);
	at = put(at, DE_DEST_ROTATION_CONFIG, job->dst.width);
	at = put(at, DE_DEST_CONFIG, engine_format(job->dst.format) | command);
	at = put(at, DE_ROP, rop);
	/* it is checked that a job stays inside of them */
	at = put(at, DE_CLIP_TOP_LEFT, 0);
	at = put(at, DE_CLIP_BOTTOM_RIGHT, min_t(u32, job->dst.width, 32767) | min_t(u32, job->dst.height, 32767) << 16);
	at = put(at, DE_CONFIG, line ? 0 : (job->turn & C5_2D_MIRROR_X ? DE_CONFIG_MIRROR_X : 0) | (job->turn & C5_2D_MIRROR_Y ? DE_CONFIG_MIRROR_Y : 0));
	at = put(at, DE_SRC_ORIGIN_FRACTION, 0);
	at = put(at, DE_ALPHA_CONTROL, modes != 0);
	at = put(at, DE_ALPHA_MODES, modes);
	at = put(at, DE_DEST_ROTATION_HEIGHT, job->dst.height);
	at = put(at, DE_SRC_ROTATION_HEIGHT, src->height);
	at = put(at, DE_ROT_ANGLE, line ? 0 : angles[job->turn & 3]);
	at = put(at, DE_CLEAR_PIXEL_VALUE32, colour);
	at = put(at, DE_CLEAR_BYTE_MASK, 0xff);
	at = put(at, DE_CLEAR_PIXEL_VALUE_LOW, fill);
	at = put(at, DE_CLEAR_PIXEL_VALUE_HIGH, fill);
	at = put(at, DE_DEST_COLOR_KEY, 0);
	at = put(at, DE_GLOBAL_SRC_COLOR, job->alpha << 24 | (mask ? job->colour : 0));
	at = put(at, DE_GLOBAL_DEST_COLOR, 0xffffffff);
	at = put(at, DE_COLOR_MULTIPLY_MODES, multiply);
	at = put(at, DE_PE_TRANSPARENCY, keyed ? DE_PE_TRANSPARENCY_SOURCE_KEY : 0);
	at = put(at, DE_PE_CONTROL, 0);
	at = put(at, DE_PE_DITHER_LOW, 0xffffffff);
	at = put(at, DE_PE_DITHER_HIGH, 0xffffffff);
	if (line) {
		l->at = put_line(at, job);
		return;
	}
	if (stripes == 1) {
		l->at = put_rectangle(at, x, y, job->x, job->y, job->w, job->h);
		return;
	}
	l->at = at;
	for (at_x = 0; at_x < job->w; at_x += w) {
		const u32 wide = STRIPE / pixel_size(job->dst.format);

		w = min_t(u32, job->w - at_x, wide - (job->x + at_x) % wide);
		make_room(l, RECTANGLE_WORDS);
		l->at = put_rectangle(l->at, x + at_x, y, job->x + at_x, job->y, w, job->h);
	}
}

/* Nearer pixels count for more. Made smaller, each is a mix of all that it covers, as far
 * as 9 of them reach. */
static u32 *put_kernel(u32 *at, u32 ratio)
{
	const u32 reach = clamp_t(u32, ratio, ONE, 16 * ONE) / 32; /* half as wide, 2048 a pixel */
	u32 *words;
	int phase, i, n = 0;

	*at++ = CMD_LOAD_STATE | KERNEL_WORDS << 16 | DE_FILTER_KERNEL >> 2;
	words = at;
	memset(words, 0, KERNEL_WORDS * 4);
	for (phase = 0; phase < PHASES; phase++) {
		u32 weight[TAPS], sum = 0, all = 0;

		for (i = 0; i < TAPS; i++) {
			const u32 away = abs((i - TAPS / 2) * 32 + 16 - phase) * 64;

			weight[i] = reach > away ? reach - away : 0;
			sum += weight[i];
		}
		for (i = 0; i < TAPS; i++) {
			weight[i] = (weight[i] * 16384 + sum / 2) / sum;
			all += weight[i];
		}
		weight[TAPS / 2] += 16384 - all; /* exactly 1, or a plain colour would change */
		for (i = 0; i < TAPS; i++, n++)
			words[n / 2] |= (weight[i] & 0xffff) << (n % 2 * 16);
	}
	return at + KERNEL_WORDS; /* an odd number, and with the command before it an even one */
}

static u32 *put_pass(u32 *at, const struct step *s)
{
	at = put(at, DE_SRC_ADDRESS, s->src);
	at = put(at, DE_SRC_STRIDE, s->src_stride);
	at = put(at, DE_SRC_ROTATION_CONFIG, s->right);
	at = put(at, DE_SRC_CONFIG, s->src_format << 24 | (s->src_format & 15));
	at = put(at, DE_SRC_ORIGIN, 0);
	at = put(at, DE_SRC_SIZE, s->right | s->bottom << 16);
	at = put(at, DE_STRETCH_FACTOR_LOW, s->ratio_x);
	at = put(at, DE_STRETCH_FACTOR_HIGH, s->ratio_y);
	at = put(at, DE_DEST_ADDRESS, s->dst);
	at = put(at, DE_DEST_STRIDE, s->dst_stride);
	at = put(at, DE_DEST_ROTATION_CONFIG, s->x + s->w);
	at = put(at, DE_DEST_CONFIG, s->dst_format | (s->down ? DE_DEST_CONFIG_VER_FILTER_BLT : DE_DEST_CONFIG_HOR_FILTER_BLT));
	at = put(at, DE_ROP, DE_ROP_SOURCE);
	at = put(at, DE_CLIP_TOP_LEFT, s->x | s->y << 16);
	at = put(at, DE_CLIP_BOTTOM_RIGHT, (s->x + s->w) | (s->y + s->h) << 16);
	at = put(at, DE_CONFIG, 0);
	at = put(at, DE_SRC_ORIGIN_FRACTION, 0);
	at = put(at, DE_ALPHA_CONTROL, 0);
	at = put(at, DE_ALPHA_MODES, 0);
	at = put(at, DE_DEST_ROTATION_HEIGHT, s->y + s->h);
	at = put(at, DE_SRC_ROTATION_HEIGHT, s->bottom);
	at = put(at, DE_ROT_ANGLE, 0);
	at = put(at, DE_DEST_COLOR_KEY, 0);
	at = put(at, DE_GLOBAL_SRC_COLOR, 0xff000000);
	at = put(at, DE_GLOBAL_DEST_COLOR, 0xffffffff);
	at = put(at, DE_COLOR_MULTIPLY_MODES, 0);
	at = put(at, DE_PE_TRANSPARENCY, 0);
	at = put(at, DE_PE_CONTROL, 0);
	at = put(at, DE_PE_DITHER_LOW, 0xffffffff);
	at = put(at, DE_PE_DITHER_HIGH, 0xffffffff);
	at = put(at, DE_VR_CONFIG_EX, 0);
	at = put(at, DE_VR_SOURCE_IMAGE_LOW, s->left | s->top << 16);
	at = put(at, DE_VR_SOURCE_IMAGE_HIGH, s->right | s->bottom << 16);
	at = put(at, DE_VR_SOURCE_ORIGIN_LOW, s->from_x);
	at = put(at, DE_VR_SOURCE_ORIGIN_HIGH, s->from_y);
	at = put(at, DE_VR_TARGET_WINDOW_LOW, s->x | s->y << 16);
	at = put(at, DE_VR_TARGET_WINDOW_HIGH, (s->x + s->w) | (s->y + s->h) << 16);
	return put(at, DE_VR_CONFIG, s->down);
}

/* All of the drawing registers, the first rectangle, and what may have to be finished before */
#define STEP_WORDS (FINISH_WORDS + 86)
static void put_step(struct list *l, const struct step *step)
{
	BUILD_BUG_ON(STEP_WORDS + 2 > SLOT_WORDS);
	make_room(l, STEP_WORDS);
	if (step->kind == STEP_JOB) {
		put_job(l, step);
		return;
	}
	if (l->drawn)
		put_finish(l);
	l->at = step->kind == STEP_KERNEL ? put_kernel(l->at, step->ratio) : put_pass(l->at, step);
	l->drawn = l->filter = step->kind == STEP_PASS;
}

/* Nothing is being drawn yet, or that would get the new colours */
#define PALETTE_WORDS 120 /* at a time, what fits in a slot */
#define PALETTE_SLOTS (256 / PALETTE_WORDS + 1)
static void put_palette(struct list *l, const struct palette *palette)
{
	unsigned int i, n;

	for (i = 0; i < 256; i += n) {
		n = min(256 - i, (unsigned int)PALETTE_WORDS);
		make_room(l, n + 2);
		*l->at++ = CMD_LOAD_STATE | n << 16 | (DE_INDEX_COLOR_TABLE32 + i * 4) >> 2;
		memcpy(l->at, &palette->table.colours[i], n * 4);
		l->at += n;
		*l->at++ = 0;
	}
	engine.palette = palette->serial;
}

static u32 *put_wait(u32 *at)
{
	const u32 here = engine.ring_dma + (at - engine.ring) * 4;

	*at++ = CMD_WAIT | WAIT_CYCLES;
	*at++ = 0;
	*at++ = CMD_LINK | 2;
	*at++ = here;
	return at;
}

/* Steps that are checked, and that there is room for. Under submit_lock. */
static u32 engine_submit(const struct step *steps, unsigned int count)
{
	u32 *first = engine.ring + engine.slot * SLOT_WORDS, *old = engine.wait;
	struct list l = {.at = first, .start = first, .slot = engine.slot};
	const u32 fence = engine.submitted + 1;
	unsigned long flags;
	unsigned int i;

	l.at = put(l.at, GL_PIPE_SELECT, 1);
	for (i = 0; i < count; i++) {
		if (steps[i].palette && steps[i].palette->serial != engine.palette)
			put_palette(&l, steps[i].palette);
	}
	for (i = 0; i < count; i++)
		put_step(&l, &steps[i]);
	make_room(&l, FINISH_WORDS + 6);
	put_finish(&l);
	l.at = put(l.at, GL_EVENT, (fence % MAX_PENDING + 1) | GL_EVENT_FROM_PE);
	engine.wait = l.at;
	l.at = put_wait(l.at);
	end_slot(&l);

	spin_lock_irqsave(&engine.lock, flags);
	engine.slots_of[fence % MAX_PENDING] = l.slots;
	engine.slots_used += l.slots;
	engine.submitted = fence;
	spin_unlock_irqrestore(&engine.lock, flags);
	engine.slot = (l.slot + 1) % SLOTS;

	/* the engine may be reading these two words: the address goes first */
	old[1] = engine.ring_dma + (first - engine.ring) * 4;
	wmb();
	WRITE_ONCE(old[0], CMD_LINK | l.length);
	wmb();
	(void)READ_ONCE(old[0]); /* and out of the write buffer */
	return fence;
}

static struct buffer *find_buffer(struct client *client, u32 number, struct buffer *screen)
{
	struct buffer *buffer;

	if (number == C5_2D_SCREEN)
		return screen->size ? screen : NULL;
	if (number > MAX_BUFFERS)
		return NULL;
	buffer = &client->buffers[number - 1];
	return buffer->size ? buffer : NULL;
}

/* 0 when all of it lies in its buffer */
static int check_surface(const struct c5_2d_surface *s, const struct buffer *buffer)
{
	const u32 row = s->width * pixel_size(s->format);

	if (!buffer || !s->width || !s->height || s->offset % 64 || s->stride % 16 || s->stride < row || s->stride > 0xffff)
		return -EINVAL;
	if ((u64)s->offset + (u64)s->stride * (s->height - 1) + row > buffer->size)
		return -EINVAL;
	return 0;
}

/* src_w and src_h: what is read, or 0. Fills in where it reads and writes. */
static int check_job(const struct c5_2d_job *job, u32 src_w, u32 src_h, struct client *client, struct buffer *screen, struct step *step)
{
	const struct buffer *dst = find_buffer(client, job->dst.buffer, screen);
	const bool across = is_across(job);

	if (!src_w) {
		src_w = across ? job->h : job->w;
		src_h = across ? job->w : job->h;
	}

	if (job->op > C5_2D_LINE || job->turn > (C5_2D_TURN_270 | C5_2D_MIRROR_X | C5_2D_MIRROR_Y) || job->alpha > 255 || job->colour > 0xffffff ||
	    job->dst.format > C5_2D_RGB565 || !job->w || !job->h)
		return -EINVAL;
	if (check_surface(&job->dst, dst) || job->x + job->w > job->dst.width || job->y + job->h > job->dst.height)
		return -EINVAL;
	step->dst = dst->dma + job->dst.offset;
	step->src = step->dst;
	if (has_source(job)) {
		const bool mixes = job->op == C5_2D_ADD || job->op == C5_2D_SOFT_ADD || job->op == C5_2D_MULTIPLY;
		const struct buffer *src = find_buffer(client, job->src.buffer, screen);

		if (job->src.format > C5_2D_INDEX8 || (!mixes && (job->src.format == C5_2D_A8) != (job->op == C5_2D_MASK)))
			return -EINVAL;
		if (job->op == C5_2D_KEYED && job->src.format == C5_2D_RGB565)
			return -EINVAL;
		if (job->src.format == C5_2D_INDEX8) {
			if (!client->palette.serial || (job->op == C5_2D_KEYED && job->colour > 255))
				return -EINVAL;
			step->palette = &client->palette;
		}
		if (check_surface(&job->src, src) || job->src_x + src_w > job->src.width || job->src_y + src_h > job->src.height)
			return -EINVAL;
		step->src = src->dma + job->src.offset;
	} else if (job->turn & ~(job->op == C5_2D_LINE ? C5_2D_MIRROR_X : 0)) {
		return -EINVAL;
	}
	return 0;
}

static void sync(const struct buffer *buffer, dma_addr_t at, u32 length, enum dma_data_direction direction)
{
	if (buffer->pages)
		dma_sync_single_for_device(engine.dev, at, length, direction);
	else /* no memory of Linux's own, which that is for */
		dma_cache_wback_inv((unsigned long)buffer->cpu + (at - buffer->dma), length);
}

/* the processor's cache is not the engine's: write back, and forget, what it has of these rows */
static void sync_rows(struct client *client, const struct c5_2d_surface *s, u32 x, u32 y, u32 w, u32 h, bool written)
{
	const enum dma_data_direction direction = written ? DMA_BIDIRECTIONAL : DMA_TO_DEVICE;
	const u32 pixel = pixel_size(s->format), length = w * pixel;
	const struct buffer *buffer;
	dma_addr_t at;

	if (s->buffer == C5_2D_SCREEN)
		return; /* nobody maps that one cached */
	buffer = &client->buffers[s->buffer - 1];
	at = buffer->dma + s->offset + y * s->stride + x * pixel;
	if (length * 2 > s->stride) {
		sync(buffer, at, (h - 1) * s->stride + length, direction);
		return;
	}
	for (; h; h--, at += s->stride)
		sync(buffer, at, length, direction);
}

static void find_screen(struct buffer *screen)
{
	const struct fb_info *info = READ_ONCE(registered_fb[0]);

	/* in the memory set aside for it at the start, where it stays */
	screen->dma = info ? info->fix.smem_start : 0;
	screen->size = info ? info->fix.smem_len : 0;
	screen->written_to = 0;
}

/* The second picture: where it is, and its size or 0 */
static u32 find_spare(phys_addr_t *at)
{
	const struct fb_info *info = READ_ONCE(registered_fb[0]);
	u32 picture;

	if (!info)
		return 0;
	picture = info->var.yres * info->fix.line_length;
	*at = info->fix.smem_start + picture;
	if (!picture || info->var.yoffset || info->fix.smem_len < 2 * picture || !PAGE_ALIGNED(*at) || *at + picture > HIGHMEM_START)
		return 0;
	return picture & PAGE_MASK;
}

static void sync_job(struct client *client, const struct c5_2d_job *job, u32 src_w, u32 src_h)
{
	const bool across = is_across(job);

	if (!src_w) {
		src_w = across ? job->h : job->w;
		src_h = across ? job->w : job->h;
	}
	if (has_source(job))
		sync_rows(client, &job->src, job->src_x, job->src_y, src_w, src_h, false);
	sync_rows(client, &job->dst, job->x, job->y, job->w, job->h, true);
}

/* Many narrow jobs are many short pieces. At some point all at once is faster. */
static void sync_jobs(struct client *client, const struct c5_2d_job *jobs, unsigned int count)
{
	u64 whole = 0;
	u32 rows = 0;
	unsigned int i;

	for (i = 0; i < count; i++)
		rows += jobs[i].w * pixel_size(jobs[i].dst.format) * 2 > jobs[i].dst.stride ? 1 : jobs[i].h;
	if (rows < MANY_ROWS) {
		for (i = 0; i < count; i++)
			sync_job(client, &jobs[i], 0, 0);
		return;
	}
	for (i = 0; i < count; i++) {
		if (jobs[i].dst.buffer != C5_2D_SCREEN)
			whole |= BIT_ULL(jobs[i].dst.buffer - 1);
		if (has_source(&jobs[i]) && jobs[i].src.buffer != C5_2D_SCREEN)
			whole |= BIT_ULL(jobs[i].src.buffer - 1);
	}
	for (i = 0; i < MAX_BUFFERS; i++) {
		if (whole & BIT_ULL(i))
			sync(&client->buffers[i], client->buffers[i].dma, client->buffers[i].size, DMA_BIDIRECTIONAL);
	}
}

/* A job's surfaces are busy until this fence */
static void set_fence(struct client *client, const struct c5_2d_job *job, struct buffer *screen, u32 fence)
{
	const struct c5_2d_surface *s = &job->dst;
	const u32 pixel = pixel_size(s->format);
	const u32 from = s->offset + job->y * s->stride + job->x * pixel;
	const u32 to = from + (job->h - 1) * s->stride + job->w * pixel;
	struct buffer *dst = find_buffer(client, s->buffer, screen);

	dst->written_from = dst->written_to ? min(dst->written_from, from) : from;
	dst->written_to = max(dst->written_to, to);
	dst->fence = fence;
	if (has_source(job))
		find_buffer(client, job->src.buffer, screen)->fence = fence;
}

/* The processor reads ahead: beside a job, or above it, it may have got what was there
 * before the engine wrote. What the processor wrote meanwhile is kept, so this can go over
 * more than the jobs' own rows. */
static void forget_old(struct client *client)
{
	struct buffer *buffer;

	mutex_lock(&client->lock);
	for (buffer = client->buffers; buffer < client->buffers + MAX_BUFFERS; buffer++) {
		if (!buffer->size || !buffer->written_to)
			continue;
		sync(buffer, buffer->dma + buffer->written_from, buffer->written_to - buffer->written_from, DMA_BIDIRECTIONAL);
		if (fence_done(buffer->fence))
			buffer->written_to = 0;
	}
	mutex_unlock(&client->lock);
}

static bool room_for(unsigned int slots)
{
	/* one slot stays free: the engine still waits in the last one of the job before */
	return engine.broken ||
	       (READ_ONCE(engine.slots_used) + slots < SLOTS - 1 && engine.submitted - READ_ONCE(engine.done) < MAX_PENDING - 1);
}

/* Under the client's lock. 0 and the fence, or an error. */
static int hand_over(const struct step *steps, unsigned int count, u32 *fence)
{
	unsigned int slots = 1, i; /* the end may need one */
	bool palette = false;
	int result = 0;

	for (i = 0; i < count; i++) {
		slots += slots_of(&steps[i]);
		palette |= steps[i].palette != NULL;
	}
	if (palette)
		slots += PALETTE_SLOTS;
	mutex_lock(&engine.submit_lock);
	if (!wait_event_timeout(engine.progress, room_for(slots), 2 * HZ))
		engine.broken = true;
	if (engine.broken)
		result = -EIO;
	else
		*fence = engine_submit(steps, count);
	mutex_unlock(&engine.submit_lock);
	return result;
}

static long submit(struct client *client, struct c5_2d_submit __user *argument)
{
	struct c5_2d_submit request;
	struct c5_2d_job *jobs;
	struct step *steps;
	struct buffer screen;
	unsigned int i;
	long result = 0;

	if (copy_from_user(&request, argument, sizeof(request)))
		return -EFAULT;
	if (!request.count || request.count > MAX_JOBS)
		return -EINVAL;
	jobs = memdup_user(u64_to_user_ptr(request.jobs), request.count * sizeof(*jobs));
	if (IS_ERR(jobs))
		return PTR_ERR(jobs);
	steps = kcalloc(request.count, sizeof(*steps), GFP_KERNEL);
	if (!steps) {
		kfree(jobs);
		return -ENOMEM;
	}

	find_screen(&screen);
	mutex_lock(&client->lock);
	for (i = 0; i < request.count && !result; i++) {
		steps[i].job = &jobs[i];
		result = has_source(&jobs[i]) && is_video(jobs[i].src.format) ? -EINVAL : check_job(&jobs[i], 0, 0, client, &screen, &steps[i]);
	}
	if (!result)
		sync_jobs(client, jobs, request.count);
	if (!result)
		result = hand_over(steps, request.count, &request.fence);
	for (i = 0; i < request.count && !result; i++)
		set_fence(client, &jobs[i], &screen, request.fence);
	mutex_unlock(&client->lock);
	kfree(steps);
	kfree(jobs);
	if (!result && copy_to_user(argument, &request, sizeof(request)))
		result = -EFAULT;
	return result;
}

static bool have_band(void)
{
	mutex_lock(&engine.submit_lock);
	if (!engine.band)
		engine.band = dma_alloc_coherent(engine.dev, BAND_SIZE, &engine.band_dma, GFP_KERNEL | __GFP_NOWARN);
	mutex_unlock(&engine.submit_lock);
	return engine.band;
}

/* The filter goes one way at a time: across into a band of rows, and down from there into
 * the target, band by band. How many steps, or an error. */
static int smooth_steps(const struct c5_2d_scale *request, const struct step *surfaces, struct step *steps)
{
	const struct c5_2d_job *job = &request->job;
	const bool scale_x = request->src_w != job->w, scale_y = request->src_h != job->h;
	const u32 ratio_x = request->src_w * ONE / job->w, ratio_y = request->src_h * ONE / job->h;
	const u32 stride = ALIGN(job->w * 4, 64), rows = BAND_SIZE / stride;
	const u32 between = job->src.format == C5_2D_ARGB8888 ? DE_FORMAT_A8R8G8B8 : DE_FORMAT_X8R8G8B8;
	const struct step across = {
		.kind = STEP_PASS, .src = surfaces->src, .src_format = engine_format(job->src.format), .src_stride = job->src.stride,
		.left = job->src_x, .top = job->src_y, .right = job->src_x + request->src_w, .bottom = job->src_y + request->src_h,
		/* the middle of a pixel is half a one along */
		.from_x = job->src_x * ONE + ratio_x / 2, .from_y = job->src_y * ONE, .ratio_x = ratio_x, .ratio_y = ONE,
		.dst = surfaces->dst, .dst_format = engine_format(job->dst.format), .dst_stride = job->dst.stride,
		.x = job->x, .y = job->y, .w = job->w, .h = job->h,
	};
	struct step down = across;
	u32 y, first, last;
	int n = 0;

	down.down = true;
	down.from_x = job->src_x * ONE;
	down.from_y = job->src_y * ONE + ratio_y / 2;
	down.ratio_x = ONE;
	down.ratio_y = ratio_y;
	if (!scale_x || !scale_y) {
		steps[n++] = (struct step){.kind = STEP_KERNEL, .ratio = scale_y ? ratio_y : ratio_x};
		steps[n++] = scale_y ? down : across;
		return n;
	}
	if (rows < 4 * TAPS)
		return -EINVAL;
	if (!have_band())
		return -ENOMEM;
	down.src = engine.band_dma;
	down.src_format = between;
	down.src_stride = stride;
	down.left = down.top = 0;
	down.right = job->w;
	down.from_x = 0;
	for (y = 0; y < job->h; y = last) {
		const u32 middle = y * ratio_y + ratio_y / 2; /* in the source, 16.16 */
		u32 end;

		first = middle / ONE > TAPS / 2 ? middle / ONE - TAPS / 2 : 0;
		end = min(first + rows, (u32)request->src_h);
		/* as many as have all of their pixels in it */
		last = job->h;
		if (end < request->src_h)
			last = min(last, ((end - TAPS / 2) * ONE - ratio_y / 2 - 1) / ratio_y + 1);
		if (n + 4 > MAX_STEPS)
			return -EINVAL;
		if (!n || ratio_x != ratio_y)
			steps[n++] = (struct step){.kind = STEP_KERNEL, .ratio = ratio_x};
		steps[n] = across;
		steps[n].from_y = (job->src_y + first) * ONE;
		steps[n].dst = engine.band_dma;
		steps[n].dst_format = between;
		steps[n].dst_stride = stride;
		steps[n].x = steps[n].y = 0;
		steps[n++].h = end - first;
		if (ratio_x != ratio_y)
			steps[n++] = (struct step){.kind = STEP_KERNEL, .ratio = ratio_y};
		steps[n] = down;
		steps[n].bottom = end - first;
		steps[n].from_y = middle - first * ONE;
		steps[n].y = job->y + y;
		steps[n++].h = last - y;
	}
	return n;
}

static long scale(struct client *client, struct c5_2d_scale __user *argument)
{
	struct c5_2d_scale request;
	const struct c5_2d_job *job = &request.job;
	struct step *steps;
	struct buffer screen;
	long result;
	int count = 1;

	if (copy_from_user(&request, argument, sizeof(request)))
		return -EFAULT;
	if (!request.src_w || !request.src_h || request.flags & ~C5_2D_SMOOTH || !has_source(job))
		return -EINVAL;
	if (request.flags & C5_2D_SMOOTH) {
		if (job->op != C5_2D_COPY || job->turn || job->src.format == C5_2D_INDEX8)
			return -EINVAL;
		if (is_video(job->src.format) && (job->src.width | job->src_x) & 1)
			return -EINVAL;
		/* what 16.16 has room for */
		if (request.src_w >= 32768 || request.src_h >= 32768 || job->src_x + request.src_w >= 32768 || job->src_y + request.src_h >= 32768)
			return -EINVAL;
	} else if (is_video(job->src.format)) {
		return -EINVAL;
	}
	steps = kcalloc(MAX_STEPS, sizeof(*steps), GFP_KERNEL);
	if (!steps)
		return -ENOMEM;

	find_screen(&screen);
	mutex_lock(&client->lock);
	steps[0].job = job;
	steps[0].src_w = request.src_w;
	steps[0].src_h = request.src_h;
	result = check_job(job, request.src_w, request.src_h, client, &screen, &steps[0]);
	if (!result && request.flags & C5_2D_SMOOTH) {
		const struct step surfaces = steps[0];

		count = smooth_steps(&request, &surfaces, steps);
		result = min(count, 0);
	}
	if (!result) {
		sync_job(client, job, request.src_w, request.src_h);
		result = hand_over(steps, count, &request.fence);
	}
	if (!result)
		set_fence(client, job, &screen, request.fence);
	mutex_unlock(&client->lock);
	kfree(steps);
	if (!result && copy_to_user(argument, &request, sizeof(request)))
		result = -EFAULT;
	return result;
}

/* Under the client's lock */
static void free_buffer(struct buffer *buffer)
{
	/* What an engine that hangs still reads or writes can't be known: that memory is lost */
	const int hangs = engine_wait(buffer->fence);

	if (!buffer->pages) {
		mutex_lock(&engine.submit_lock);
		if (!hangs)
			engine.spare = NULL;
		mutex_unlock(&engine.submit_lock);
	} else if (!hangs) {
		dma_unmap_single(engine.dev, buffer->dma, buffer->size, DMA_BIDIRECTIONAL);
		free_pages_exact(buffer->cpu, buffer->size);
	}
	buffer->size = 0;
	buffer->written_to = 0;
}

static long allocate(struct client *client, struct c5_2d_alloc __user *argument)
{
	struct c5_2d_alloc request;
	struct buffer *buffer = NULL;
	phys_addr_t spare;
	long result = 0;
	u32 size;
	int i;

	if (copy_from_user(&request, argument, sizeof(request)))
		return -EFAULT;
	if (!request.size || request.size > MAX_BUFFER_SIZE || request.flags & ~C5_2D_SPARE_PICTURE)
		return -EINVAL;
	size = PAGE_ALIGN(request.size);
	mutex_lock(&client->lock);
	for (i = 0; i < MAX_BUFFERS && !buffer; i++)
		if (!client->buffers[i].size)
			buffer = &client->buffers[i];
	if (!buffer) {
		result = -ENOSPC;
		goto out;
	}
	if (request.flags & C5_2D_SPARE_PICTURE) {
		if (size > find_spare(&spare)) {
			result = -ENODEV;
			goto out;
		}
		mutex_lock(&engine.submit_lock);
		if (engine.spare)
			result = -EBUSY;
		else
			engine.spare = buffer;
		mutex_unlock(&engine.submit_lock);
		if (result)
			goto out;
		buffer->pages = false;
		buffer->cpu = phys_to_virt(spare);
		buffer->dma = spare;
		goto made;
	}
	buffer->pages = true;
	buffer->cpu = alloc_pages_exact(size, GFP_KERNEL | __GFP_ZERO | __GFP_NOWARN);
	if (!buffer->cpu) {
		result = -ENOMEM;
		goto out;
	}
	buffer->dma = dma_map_single(engine.dev, buffer->cpu, size, DMA_BIDIRECTIONAL);
	if (dma_mapping_error(engine.dev, buffer->dma)) {
		free_pages_exact(buffer->cpu, size);
		result = -ENOMEM;
		goto out;
	}
made:
	buffer->size = size;
	buffer->mappings = 0;
	buffer->fence = READ_ONCE(engine.done);
	buffer->client = client;
	request.buffer = i;
out:
	mutex_unlock(&client->lock);
	/* not under the lock, which mmap() takes under the one a page fault needs */
	if (!result && copy_to_user(argument, &request, sizeof(request)))
		result = -EFAULT; /* it goes with the file */
	return result;
}

static long set_palette(struct client *client, const struct c5_2d_palette __user *argument)
{
	struct c5_2d_palette *table = memdup_user(argument, sizeof(*table));

	if (IS_ERR(table))
		return PTR_ERR(table);
	mutex_lock(&client->lock);
	client->palette.table = *table;
	mutex_lock(&engine.submit_lock);
	if (!++engine.palettes)
		engine.palettes++;
	client->palette.serial = engine.palettes;
	mutex_unlock(&engine.submit_lock);
	mutex_unlock(&client->lock);
	kfree(table);
	return 0;
}

static long device_ioctl(struct file *file, unsigned int command, unsigned long argument)
{
	struct client *client = file->private_data;
	void __user *user = (void __user *)argument;
	struct buffer screen;
	phys_addr_t spare;
	long result;
	u32 fence;

	switch (command) {
	case C5_2D_IOC_INFO: {
		struct c5_2d_info info = {.version = C5_2D_VERSION, .max_jobs = MAX_JOBS, .max_buffer = MAX_BUFFER_SIZE};

		find_screen(&screen);
		info.screen_size = screen.size;
		info.spare_size = find_spare(&spare);
		return copy_to_user(user, &info, sizeof(info)) ? -EFAULT : 0;
	}
	case C5_2D_IOC_ALLOC:
		return allocate(client, user);
	case C5_2D_IOC_SUBMIT:
		return submit(client, user);
	case C5_2D_IOC_SCALE:
		return scale(client, user);
	case C5_2D_IOC_PALETTE:
		return set_palette(client, user);
	case C5_2D_IOC_WAIT:
		if (get_user(fence, (u32 __user *)user))
			return -EFAULT;
		if ((s32)(READ_ONCE(engine.submitted) - fence) < 0)
			return -EINVAL;
		result = engine_wait(fence);
		forget_old(client);
		return result;
	}
	return -ENOTTY;
}

static void mapping_open(struct vm_area_struct *vma)
{
	struct buffer *buffer = vma->vm_private_data;

	mutex_lock(&buffer->client->lock);
	buffer->mappings++;
	mutex_unlock(&buffer->client->lock);
}

static void mapping_close(struct vm_area_struct *vma)
{
	struct buffer *buffer = vma->vm_private_data;
	struct client *client = buffer->client;

	mutex_lock(&client->lock);
	if (!--buffer->mappings)
		free_buffer(buffer);
	mutex_unlock(&client->lock);
}

static const struct vm_operations_struct mapping_operations = {
	.open = mapping_open,
	.close = mapping_close,
};

static int device_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct client *client = file->private_data;
	const unsigned long size = vma->vm_end - vma->vm_start;
	struct buffer *buffer;
	int result = -EINVAL;

	if (!vma->vm_pgoff || vma->vm_pgoff > MAX_BUFFERS)
		return -EINVAL;
	mutex_lock(&client->lock);
	buffer = &client->buffers[vma->vm_pgoff - 1];
	if (buffer->size && size <= buffer->size)
		result = remap_pfn_range(vma, vma->vm_start, buffer->dma >> PAGE_SHIFT, size, vma->vm_page_prot);
	if (!result) {
		vm_flags_set(vma, VM_DONTCOPY); /* a forked program's child has no use for it */
		vma->vm_private_data = buffer;
		vma->vm_ops = &mapping_operations;
		buffer->mappings++;
	}
	mutex_unlock(&client->lock);
	return result;
}

static int device_open(struct inode *inode, struct file *file)
{
	struct client *client = kzalloc(sizeof(*client), GFP_KERNEL);

	if (!client)
		return -ENOMEM;
	mutex_init(&client->lock);
	file->private_data = client;
	return 0;
}

/* Mappings hold the file open, so only buffers never mapped are left */
static int device_release(struct inode *inode, struct file *file)
{
	struct client *client = file->private_data;
	int i;

	for (i = 0; i < MAX_BUFFERS; i++)
		if (client->buffers[i].size)
			free_buffer(&client->buffers[i]);
	kfree(client);
	return 0;
}

static const struct file_operations device_operations = {
	.owner = THIS_MODULE,
	.open = device_open,
	.release = device_release,
	.unlocked_ioctl = device_ioctl,
	.mmap = device_mmap,
	.llseek = no_llseek,
};

static struct miscdevice device = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "c5_2d",
	.fops = &device_operations,
	.mode = 0600,
};

static int clock_on(void)
{
	struct clk *mux = clk_get(NULL, "mux_g2d"), *mpll = clk_get(NULL, "mpll");
	struct clk *divider = clk_get(NULL, "div_g2d"), *gate = clk_get(NULL, "gate_g2d");
	int result;

	if (IS_ERR(mux) || IS_ERR(mpll) || IS_ERR(divider) || IS_ERR(gate))
		return -ENODEV;
	result = clk_set_parent(mux, mpll);
	if (!result)
		result = clk_set_rate(divider, ENGINE_HZ);
	if (!result)
		result = clk_prepare_enable(divider);
	if (!result)
		result = clk_prepare_enable(gate);
	if (!result)
		dev_info(engine.dev, "engine clock %lu MHz\n", clk_get_rate(gate) / 1000000);
	return result;
}

static int __init c5_2d_init(void)
{
	struct platform_device *platform;
	void __iomem *gates;
	u32 model, revision;
	bool running;
	int result, reg;

	/* somebody else's list may be running on it */
	gates = ioremap(CPM_CLKGR1, 4);
	if (!gates)
		return -ENOMEM;
	running = !(readl(gates) & CLKGR1_G2D);
	iounmap(gates);
	if (running) {
		pr_err("c5_2d: the 2D engine is in use already\n");
		return -EBUSY;
	}

	mutex_init(&engine.submit_lock);
	spin_lock_init(&engine.lock);
	init_waitqueue_head(&engine.progress);
	platform = platform_device_register_simple("c5_2d", -1, NULL, 0);
	if (IS_ERR(platform))
		return PTR_ERR(platform);
	engine.dev = &platform->dev;
	result = dma_set_mask_and_coherent(engine.dev, DMA_BIT_MASK(31)); /* above are its page tables */
	if (result)
		goto no_device;
	engine.ring = dma_alloc_coherent(engine.dev, SLOTS * SLOT_SIZE, &engine.ring_dma, GFP_KERNEL);
	if (!engine.ring) {
		result = -ENOMEM;
		goto no_device;
	}
	engine.regs = ioremap(ENGINE_BASE, 0x4000);
	if (!engine.regs) {
		result = -ENOMEM;
		goto no_registers;
	}
	result = clock_on();
	if (result)
		goto no_clock;
	udelay(100);
	model = readl(engine.regs + HI_CHIP_MODEL);
	revision = readl(engine.regs + HI_CHIP_REV);
	if (model != 0x200 || revision != 0x4510) {
		dev_err(engine.dev, "not the engine expected: model %x revision %x\n", model, revision);
		result = -ENODEV;
		goto no_clock;
	}

	writel(FSCALE_FULL | FSCALE_CMD_LOAD, engine.regs + HI_CLOCK_CONTROL);
	writel(FSCALE_FULL, engine.regs + HI_CLOCK_CONTROL);
	for (reg = MC_MEMORY_BASE_ADDR_FIRST; reg <= MC_MEMORY_BASE_ADDR_LAST; reg += 4)
		writel(0, engine.regs + reg);
	(void)readl(engine.regs + HI_INTR_ACKNOWLEDGE);
	result = request_irq(ENGINE_IRQ, engine_irq, 0, "c5_2d", &engine);
	if (result)
		goto no_clock;
	writel(~0u, engine.regs + HI_INTR_ENBL);

	engine.wait = engine.ring;
	put_wait(engine.ring);
	engine.slot = 1;
	wmb();
	(void)READ_ONCE(engine.ring[3]);
	writel(engine.ring_dma, engine.regs + FE_COMMAND_ADDRESS);
	writel(FE_COMMAND_CONTROL_ENABLE | 2, engine.regs + FE_COMMAND_CONTROL);

	/* From here on it reads the list for good, so nothing is given back, and a failure
	 * leaves the module loaded but without its device. */
	mutex_lock(&engine.submit_lock);
	result = engine_wait(engine_submit(NULL, 0));
	mutex_unlock(&engine.submit_lock);
	if (!result)
		result = misc_register(&device);
	if (result)
		dev_err(engine.dev, "not usable: %d\n", result);
	else
		dev_info(engine.dev, "2D engine GC%x revision %x is ready\n", model, revision);
	return 0;

no_clock:
	/* a clock that is on stays on: cut off while it reads, the engine would take the bus with it */
	iounmap(engine.regs);
no_registers:
	dma_free_coherent(engine.dev, SLOTS * SLOT_SIZE, engine.ring, engine.ring_dma);
no_device:
	platform_device_unregister(platform);
	return result;
}
module_init(c5_2d_init);

MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("2D engine of the X2600 in the FlashForge Creator 5");
