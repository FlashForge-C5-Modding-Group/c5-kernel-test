/* SPDX-License-Identifier: MIT */
/* The registers and commands of Vivante's GC200 used here. Names and values are from
 * the etnaviv project (state.xml.h, state_2d.xml.h, cmdstream.xml.h, state_hi.xml.h). */
#ifndef GC200_H
#define GC200_H

#define HI_CLOCK_CONTROL 0x000
#define HI_IDLE_STATE 0x004
#define HI_AXI_STATUS 0x00c
#define HI_INTR_ACKNOWLEDGE 0x010
#define HI_INTR_ENBL 0x014
#define HI_CHIP_MODEL 0x020
#define HI_CHIP_REV 0x024
#define MC_MEMORY_BASE_ADDR_FIRST 0x418 /* for each of five readers */
#define MC_MEMORY_BASE_ADDR_LAST 0x428
#define FE_COMMAND_ADDRESS 0x654
#define FE_COMMAND_CONTROL 0x658
#define FE_COMMAND_CONTROL_ENABLE 0x10000

#define FSCALE_FULL (0x40 << 2)
#define FSCALE_CMD_LOAD 0x200
#define INTR_AXI_BUS_ERROR 0x80000000u

#define CMD_LOAD_STATE 0x08000000 /* | count << 16 | register >> 2 */
#define CMD_NOP 0x18000000
#define CMD_DRAW_2D 0x20000000 /* | rectangles << 8 */
#define CMD_WAIT 0x38000000    /* | cycles */
#define CMD_LINK 0x40000000    /* | 64 bit words to read */
#define CMD_STALL 0x48000000
#define FE_TO_PE 0x701

#define GL_PIPE_SELECT 0x3800
#define GL_EVENT 0x3804
#define GL_EVENT_FROM_PE 0x40
#define GL_SEMAPHORE_TOKEN 0x3808
#define GL_FLUSH_CACHE 0x380c
#define GL_FLUSH_CACHE_PE2D 0x8

#define DE_SRC_ADDRESS 0x1200
#define DE_SRC_STRIDE 0x1204
#define DE_SRC_ROTATION_CONFIG 0x1208
#define DE_SRC_CONFIG 0x120c
#define DE_SRC_ORIGIN 0x1210
#define DE_SRC_SIZE 0x1214
#define DE_SRC_COLOR_BG 0x1218
#define DE_SRC_COLOR_FG 0x121c
#define DE_STRETCH_FACTOR_LOW 0x1220 /* source pixels for each, 16.16. To enlarge, STRETCH_BLT */
#define DE_STRETCH_FACTOR_HIGH 0x1224 /* goes by DE_SRC_SIZE and the rectangle instead */
#define DE_DEST_ADDRESS 0x1228
#define DE_DEST_STRIDE 0x122c
#define DE_DEST_ROTATION_CONFIG 0x1230
#define DE_DEST_CONFIG 0x1234
#define DE_DEST_CONFIG_LINE 0x1000 /* a rectangle is from where to where, without the last pixel */
#define DE_DEST_CONFIG_BIT_BLT 0x2000
#define DE_DEST_CONFIG_STRETCH_BLT 0x4000
#define DE_DEST_CONFIG_HOR_FILTER_BLT 0x5000
#define DE_DEST_CONFIG_VER_FILTER_BLT 0x6000
#define DE_ROP 0x125c
#define DE_ROP_SOURCE 0x30cccc
#define DE_ROP_KEYED 0x30aacc /* where it is see-through what is there stays */
#define DE_ROP_XOR 0x306666
#define DE_ROP_INVERT 0x305555 /* what is there */
#define DE_CLIP_TOP_LEFT 0x1260
#define DE_CLIP_BOTTOM_RIGHT 0x1264
#define DE_CLEAR_BYTE_MASK 0x1268
#define DE_CONFIG 0x126c
#define DE_CONFIG_MIRROR_X 0x11
#define DE_CONFIG_MIRROR_Y 0x21
#define DE_CLEAR_PIXEL_VALUE_LOW 0x1270
#define DE_CLEAR_PIXEL_VALUE_HIGH 0x1274
#define DE_SRC_ORIGIN_FRACTION 0x1278
#define DE_ALPHA_CONTROL 0x127c
#define DE_ALPHA_MODES 0x1280
#define DE_ALPHA_MODES_OVER 0x31000000 /* src * 1 + dst * (1 - src's alpha) */
#define DE_ALPHA_MODES_ADD 0x11000000 /* src + dst */
#define DE_ALPHA_MODES_SOFT_ADD 0x51000000 /* src + dst * (1 - src) */
#define DE_ALPHA_MODES_MULTIPLY 0x34000000 /* src * dst + dst * (1 - src's alpha) */
#define DE_ALPHA_MODES_SRC_SCALED 0x200
#define DE_VR_CONFIG 0x1294 /* starts the filter: 0 across, 1 down. Both at once (2) only goes across here */
#define DE_VR_SOURCE_IMAGE_LOW 0x1298 /* left, top: pixels outside are those at the edge */
#define DE_VR_SOURCE_IMAGE_HIGH 0x129c
#define DE_VR_SOURCE_ORIGIN_LOW 0x12a0 /* x, 16.16 */
#define DE_VR_SOURCE_ORIGIN_HIGH 0x12a4
#define DE_VR_TARGET_WINDOW_LOW 0x12a8
#define DE_VR_TARGET_WINDOW_HIGH 0x12ac
#define DE_DEST_ROTATION_HEIGHT 0x12b4
#define DE_SRC_ROTATION_HEIGHT 0x12b8
#define DE_ROT_ANGLE 0x12bc
#define DE_CLEAR_PIXEL_VALUE32 0x12c0
#define DE_DEST_COLOR_KEY 0x12c4
#define DE_GLOBAL_SRC_COLOR 0x12c8
#define DE_GLOBAL_DEST_COLOR 0x12cc
#define DE_COLOR_MULTIPLY_MODES 0x12d0
#define DE_COLOR_MULTIPLY_SRC 0x1
#define DE_COLOR_MULTIPLY_SRC_GLOBAL_ALPHA 0x100
#define DE_PE_TRANSPARENCY 0x12d4
#define DE_PE_TRANSPARENCY_SOURCE_KEY 0x2 /* DE_SRC_COLOR_BG to this: */
#define DE_SRC_COLOR_KEY_HIGH 0x12dc
#define DE_PE_CONTROL 0x12d8
#define DE_VR_CONFIG_EX 0x12e4
#define DE_PE_DITHER_LOW 0x12e8
#define DE_PE_DITHER_HIGH 0x12ec
#define DE_FILTER_KERNEL 0x1800
#define DE_INDEX_COLOR_TABLE32 0x3400

#define DE_FORMAT_R5G6B5 0x4
#define DE_FORMAT_X8R8G8B8 0x5
#define DE_FORMAT_A8R8G8B8 0x6
#define DE_FORMAT_YUY2 0x7 /* both read by the filter only, others give black */
#define DE_FORMAT_UYVY 0x8
#define DE_FORMAT_INDEX8 0x9
#define DE_FORMAT_MONOCHROME 0xa /* without more all of it is DE_SRC_COLOR_BG */
#define DE_FORMAT_A8 0x10

#endif
