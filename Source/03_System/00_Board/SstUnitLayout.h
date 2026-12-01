#ifndef SST_UNIT_LAYOUT_H_
#define SST_UNIT_LAYOUT_H_

/* 每相底层由两块 501 各占一个字节，601 和 701 同位接线。
 * 屏幕只开放两组前七个口，UNIT 8 对应高字节 bit0。 */
#define SST_UNIT_BOARD_CHANNELS 8U
#define SST_UNIT_BOARD_PM_MASK 0x00FFU
#define SST_UNIT_SCREEN_GROUP_CHANNELS 7U
#define SST_UNIT_SCREEN_PM_MASK 0x7F7FU

#endif
