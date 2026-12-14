// oled.h — SSD1306 128x64 status display + VMU LCD mirror. Reconstructed from
// pico2maple flipped-bt (0x10002c18–0x10003938). Alt layout: I2C on GPIO4(SDA)/5(SCL).
#ifndef P2M_OLED_H
#define P2M_OLED_H

#include <stdint.h>
#include <stdbool.h>

// One-time bring-up: alloc framebuffer, init I2C + panel, start the refresh DMA + alarm.
// `rotated` selects the flipped panel orientation (the repo's "rotated_screen" builds).
void oled_init(bool rotated);                 // from 0x10002d64

void oled_refresh_kick(void);                 // from 0x10002eb8: mark the frame stale (any core)
void oled_show_updating(void);                // SD update in progress: full-lit panel (no font exists)
void oled_show_update_progress(unsigned done, unsigned total);   // black bar grows across the white panel
void oled_service(void);                      // core0 loop: present it if stale (DMA, no wait)
void oled_bootanim_service(void);             // core0 loop: boot animation until first LCD art

// Upscale the 48x32 1bpp VMU LCD into the framebuffer region. from 0x10002ef4
void vmu_lcd_upscale(const uint8_t *lcd_fb);  // from 0x10002ef4

// Status glyph painters (write directly into the framebuffer page rows).
void oled_draw_bank(unsigned bank);           // from 0x10003188 (0..9, 10="GID")
void oled_draw_sd_icon(bool dirty);           // from 0x100033b8 (dirty-flush indicator)
void oled_draw_storage_icon(bool internal);   // from 0x10003544 (internal flash vs SD)
void oled_draw_layout_icon(unsigned layout);  // from 0x10003800
void oled_draw_attached_icon(bool attached);  // from 0x10003938

// Connected-input-device indicator (Path B addition): draw an icon for the active input source
// in the right status column's device slot (pages 4/5), matching the original pico2maple
// layout (VMU / bank# / DEVICE / SD). BT shows the text "BT". OLED_DEV_NONE clears the slot.
enum { OLED_DEV_NONE = 0, OLED_DEV_BT, OLED_DEV_PAD, OLED_DEV_KBD, OLED_DEV_MOUSE };
void oled_draw_device_icon(int type);

#endif
