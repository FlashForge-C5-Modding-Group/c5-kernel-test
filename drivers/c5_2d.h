/* SPDX-License-Identifier: GPL-2.0-only WITH Linux-syscall-note */
/* /dev/c5_2d: drawing jobs for the 2D engine of the X2600 (FlashForge Creator 5) */
#ifndef C5_2D_H
#define C5_2D_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define C5_2D_VERSION 2

/* Bytes in memory, lowest address first: B G R A (as LVGL's 32 bit formats) */
#define C5_2D_XRGB8888 0
#define C5_2D_ARGB8888 1 /* its colours not multiplied by alpha */
#define C5_2D_RGB565 2
#define C5_2D_A8 3 /* a source for C5_2D_MASK only */
/* Video, 16 bits a pixel, a source for C5_2D_SMOOTH only. As BT.601 has it: black is
 * 16 and white 235, and what is outside of that is limited to it. Both .width and
 * .src_x have to be even. */
#define C5_2D_YUYV 4 /* what cameras and the X2600's JPEG decoder give */
#define C5_2D_UYVY 5
#define C5_2D_INDEX8 6 /* a source only: a colour each of C5_2D_IOC_PALETTE. Not for C5_2D_SMOOTH */

#define C5_2D_FILL 0  /* dst = colour */
#define C5_2D_COPY 1  /* dst = src */
#define C5_2D_BLEND 2 /* src over dst, by src's alpha times .alpha */
#define C5_2D_MASK 3  /* colour over dst, by src's cover times .alpha */
/* What follows came later: drivers from before it say EINVAL.
 * As C5_2D_BLEND, and with a C5_2D_A8 as C5_2D_MASK, but with light: */
#define C5_2D_ADD 4	 /* dst + src, up to white: a glow */
#define C5_2D_SOFT_ADD 5 /* the same, but never quite white ("screen") */
#define C5_2D_MULTIPLY 6 /* dst * src: a shadow, coloured glass */
#define C5_2D_KEYED 7	 /* dst = src, but where src has .colour it is left alone: with
			  * C5_2D_INDEX8 the value, not what the palette has for it. Not from C5_2D_RGB565 */
#define C5_2D_XOR 8	 /* dst = dst ^ src */
/* Without a source: */
#define C5_2D_INVERT 9 /* dst = white - dst */
#define C5_2D_TINT 10  /* colour over dst, by .alpha */
/* dst = colour, from the top left to the bottom right pixel of .x, .y, .w, .h. With
 * .turn C5_2D_MIRROR_X from the bottom left to the top right one. */
#define C5_2D_LINE 11

/* Clockwise. With 90 and 270 the part read of src is .h wide and .w high. */
#define C5_2D_TURN_0 0
#define C5_2D_TURN_90 1
#define C5_2D_TURN_180 2
#define C5_2D_TURN_270 3
/* Added to one of these, and done after it. Drivers from before it say EINVAL. */
#define C5_2D_MIRROR_X 4 /* left and right change places */
#define C5_2D_MIRROR_Y 8

#define C5_2D_SCREEN 0 /* the buffer that is the framebuffer's memory */

struct c5_2d_surface {
	__u32 buffer; /* C5_2D_SCREEN, or one from C5_2D_IOC_ALLOC */
	__u32 offset; /* of its first pixel, a multiple of 64 */
	__u32 stride; /* bytes from a row to the next, a multiple of 16 */
	__u16 width, height;
	__u32 format;
};

struct c5_2d_job {
	__u32 op;
	__u32 turn;
	__u32 colour; /* 0xRRGGBB */
	__u32 alpha;  /* 0 to 255 */
	struct c5_2d_surface dst, src;
	__u16 x, y, w, h;   /* in dst */
	__u16 src_x, src_y; /* in src, as it lies there before the turn */
};

struct c5_2d_info {
	__u32 version;
	__u32 screen_size; /* bytes */
	__u32 spare_size;  /* bytes for C5_2D_SPARE_PICTURE, or 0 */
	__u32 max_jobs;	   /* in a submission */
	__u32 max_buffer;  /* bytes */
};

/* From the framebuffer's second picture, which is set aside at the start and not
 * shown: it takes no other memory. For one program at a time that keeps the first
 * picture on the screen. EBUSY: another has it, ENODEV: there is none. */
#define C5_2D_SPARE_PICTURE 1

/* mmap() it at offset .buffer * page size. It goes with munmap(), and one that was
 * never mapped when the file is closed. A program can have 64 at a time. */
struct c5_2d_alloc {
	__u32 size;
	__u32 flags;
	__u32 buffer; /* out */
};

/* Jobs run in order, after those of earlier submissions. Until C5_2D_IOC_WAIT has
 * returned for them, leave the rows they write to and read from alone. */
struct c5_2d_submit {
	__u64 jobs; /* struct c5_2d_job * */
	__u32 count;
	__u32 fence; /* out */
};

/* A part of a picture made larger or smaller: .src_w x .src_h of it become .job.w x .job.h.
 * Drivers from before it was added say ENOTTY.
 * Without flags every pixel is the nearest of the source, corners on corners. .job is as
 * always but no C5_2D_FILL; .src_w is along the source's rows, also when it is turned.
 * With C5_2D_SMOOTH pixels are mixed, which takes about three times as long, and .job
 * has to be a C5_2D_COPY that is not turned. Colours of see-through pixels are mixed
 * in as well. EINVAL also when it is too large: 800 wide may be from 1700 rows. */
#define C5_2D_SMOOTH 1

struct c5_2d_scale {
	struct c5_2d_job job;
	__u16 src_w, src_h;
	__u32 flags;
	__u32 fence; /* out */
};

/* 0xAARRGGBB for each value of a C5_2D_INDEX8 pixel, for what the program submits from then
 * on. There has to be one first. Drivers from before it was added say ENOTTY. */
struct c5_2d_palette {
	__u32 colours[256];
};

#define C5_2D_IOC_INFO _IOR('2', 0, struct c5_2d_info)
#define C5_2D_IOC_ALLOC _IOWR('2', 1, struct c5_2d_alloc)
#define C5_2D_IOC_SUBMIT _IOWR('2', 2, struct c5_2d_submit)
#define C5_2D_IOC_WAIT _IOW('2', 3, __u32) /* the fence. EIO: the engine hangs */
#define C5_2D_IOC_SCALE _IOWR('2', 4, struct c5_2d_scale)
#define C5_2D_IOC_PALETTE _IOW('2', 5, struct c5_2d_palette)

#endif
