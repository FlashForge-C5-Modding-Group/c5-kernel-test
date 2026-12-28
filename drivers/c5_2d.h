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

#define C5_2D_FILL 0  /* dst = colour */
#define C5_2D_COPY 1  /* dst = src */
#define C5_2D_BLEND 2 /* src over dst, by src's alpha times .alpha */
#define C5_2D_MASK 3  /* colour over dst, by src's cover times .alpha */

/* Clockwise. With 90 and 270 the part read of src is .h wide and .w high. */
#define C5_2D_TURN_0 0
#define C5_2D_TURN_90 1
#define C5_2D_TURN_180 2
#define C5_2D_TURN_270 3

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

#define C5_2D_IOC_INFO _IOR('2', 0, struct c5_2d_info)
#define C5_2D_IOC_ALLOC _IOWR('2', 1, struct c5_2d_alloc)
#define C5_2D_IOC_SUBMIT _IOWR('2', 2, struct c5_2d_submit)
#define C5_2D_IOC_WAIT _IOW('2', 3, __u32) /* the fence. EIO: the engine hangs */

#endif
