// mw_bootanim.h — boot animation frames (SSD1306 page format).
#ifndef P2M_MW_BOOTANIM_H
#define P2M_MW_BOOTANIM_H
#include <stdint.h>
#define MW_BOOTANIM_FRAMES 25
#define MW_BOOTANIM_FRAME_MS 100
extern const uint8_t g_mw_bootanim_full[MW_BOOTANIM_FRAMES][1024];
extern const uint8_t g_mw_bootanim[MW_BOOTANIM_FRAMES][1024];
extern const uint8_t *const g_mw_hold;
#endif
