// oled.c — SSD1306 128x64 status display + VMU LCD mirror. Reconstructed from pico2maple
// flipped-bt (0x10002c18 oled_dma_init, 0x10002cd4 ssd1306_send, 0x10002d64 oled_init,
// 0x10002eb8 oled_refresh_kick, 0x10002ef4 vmu_lcd_upscale, 0x10003188/33b8/3544/3800/3938
// glyph painters). Alt layout wires I2C to GPIO4 (SDA) / GPIO5 (SCL).
//
// Framebuffer: heap block of 0x80E bytes. Bytes [0..0xD] hold the DMA command prefix; the
// display data follows as 1024 uint16_t entries (one per SSD1306 byte). The low byte of each
// entry is the pixel data; the high byte carries I2C control flags, so the DMA can stream the
// whole frame to I2C0->IC_DATA_CMD with a STOP flag (0x200) set on the final entry (byte 0x80C).
#include <string.h>
#include <stdlib.h>
#include "pico/stdlib.h"
#include "hardware/i2c.h"
#include "hardware/dma.h"
#include "hardware/gpio.h"
#include "hardware/sync.h"
#include "pico/time.h"
#include "oled.h"
#include "../assets/p2m_assets.h"
#include "../assets/bootlogo.h"
#include "../assets/mw_bootanim.h"

#define SSD1306_ADDR 0x3C
#define OLED_I2C     i2c0            // TODO(verify @0x20002b38: i2c instance global)
#define FB_SIZE      0x80E
#define FB_DATA_OFF  0x0E            // first uint16_t data entry
#define FB_LAST_ENTRY 0x80C         // byte offset of the last data entry (gets STOP flag)
#define I2C_STOP_FLAG 0x200

// Board-config globals (resolved by the board-init module; alt layout = 4/5).
extern uint8_t g_oled_sda_pin;      // GPIO4
extern uint8_t g_oled_scl_pin;      // GPIO5

static uint8_t *g_oled_fb;          // @*DAT_10002e80 / *DAT_10002ca8
static int      g_oled_dma_ch;      // @*DAT_100022cc-ish
static volatile bool g_oled_enabled;   // set by core1 at the end of oled_init; read by core0

// Boot-animation state: the loop runs on core0 (oled_bootanim_service) from the end of
// oled_init until core1's first VMU LCD render clears the flag. While no console has
// addressed us the animation runs full-screen (128x64); once one has, it drops into the
// art area (96 cols) so the status column shows (main.c drives the mode).
static volatile bool s_bootanim_active;
static bool s_bootanim_full = true;
static const uint8_t *volatile s_vmu_lcd_live;   // latest VMU LCD fb, for clobber recovery

void oled_bootanim_fullscreen(bool full) { s_bootanim_full = full; }

// The DMA push's transfer buffer, see tx_start.
#define TX_CMDS  7
#define TX_LEN   (TX_CMDS + 1 + 1024)
static uint16_t s_tx[TX_LEN];

// Store one display byte into framebuffer entry `index` (low byte = data).
static inline void fb_put(unsigned index, uint8_t v)
{
    ((uint16_t *)(g_oled_fb + FB_DATA_OFF))[index] = v;
}

// Blit a glyph strip of n bytes into the framebuffer at raw byte offset `fb_off`
// (each source byte becomes one uint16_t entry). Mirrors the icon-painter inner loops.
// Clamped at the 128-column row end: anything longer would wrap into column 0 of the NEXT
// page (bench 2026-12-06: the 0x40-entry right-column blits painted garbage down the left
// side of the bottom half that way).
static void fb_blit(uint32_t fb_off, const uint8_t *glyph, int n)
{
    if (!g_oled_fb) return;
    unsigned idx = (fb_off - FB_DATA_OFF) / 2;
    int room = 128 - (int)(idx & 127);
    if (n > room) n = room;
    uint16_t *dst = (uint16_t *)(g_oled_fb + fb_off);
    for (int i = 0; i < n; i++) dst[i] = glyph[i];
}

// from 0x10002cd4 — push a command+data block to the panel over blocking I2C.
// Sends {0x21,col0,col1, 0x22,page0,page1} as six {0x80,cmd} control writes, then a single
// {0x40, data...} data write.
void ssd1306_send(const uint8_t *data, size_t len,
                  uint8_t col0, uint8_t col1, uint8_t page0, uint8_t page1)
{
    const uint8_t cmds[6] = { 0x21, col0, col1, 0x22, page0, page1 };
    for (int i = 0; i < 6; i++) {
        uint8_t pkt[2] = { 0x80, cmds[i] };
        i2c_write_blocking(OLED_I2C, SSD1306_ADDR, pkt, 2, false);
    }
    uint8_t *buf = malloc(len + 1);
    buf[0] = 0x40;
    memcpy(buf + 1, data, len);
    i2c_write_blocking(OLED_I2C, SSD1306_ADDR, buf, len + 1, false);
    free(buf);
}

// from 0x10002c18 — set up the framebuffer command prefix and the refresh DMA channel.
static void oled_dma_init(void)
{
    memset(g_oled_fb, 0, FB_SIZE);
    // Command prefix bytes the DMA replays before pixel data (col/page window = full screen).
    g_oled_fb[0] = 0x21;            // (DAT_10002cb0) column-address command stream header
    *(uint16_t *)(g_oled_fb + 3) = 0x40;
    // Hold the boot logo in the art area (status column pre-blanked in the asset) until the
    // first VMU LCD write overwrites it — the DMA loop would otherwise blank the splash on
    // its first push.
    for (unsigned i = 0; i < 1024; i++) fb_put(i, g_mw_hold[i]);
    // Preload the two bank-label glyph strips (static chrome) — see oled_dma_init @0x10002c18.
    fb_blit(0xCE, g_icon_attach_off_a, 0x20);   // right-column chrome, page 0
    fb_blit(0x1CE, g_icon_attach_off_b, 0x40);  // page 1

    g_oled_dma_ch = dma_claim_unused_channel(true);
    dma_channel_config c = dma_channel_get_default_config(g_oled_dma_ch);
    channel_config_set_transfer_data_size(&c, DMA_SIZE_16);
    channel_config_set_read_increment(&c, true);
    channel_config_set_write_increment(&c, false);
    channel_config_set_dreq(&c, i2c_get_dreq(OLED_I2C, true));
    dma_channel_configure(g_oled_dma_ch, &c,
                          &i2c_get_hw(OLED_I2C)->data_cmd,   // write: IC_DATA_CMD
                          s_tx, 0, false);                   // read: set by each push

    // The DMA stream carries no address: the target is the panel's, set once here.
    i2c_hw_t *hw = i2c_get_hw(OLED_I2C);
    hw->enable = 0;
    hw->tar = SSD1306_ADDR;
    hw->enable = 1;
}

// from 0x10002d64 — panel bring-up. `rotated` flips COM/segment scan (the "rotated_screen"
// builds). Command bytes transcribed from the init-table literals (DAT_10002e94..0x10002ea8).
void oled_init(bool rotated)
{
    g_oled_fb = malloc(FB_SIZE);

    i2c_init(OLED_I2C, 800000);        // 0x000c3500 baud config
    gpio_set_function(g_oled_sda_pin, GPIO_FUNC_I2C);
    gpio_set_function(g_oled_scl_pin, GPIO_FUNC_I2C);
    gpio_pull_up(g_oled_sda_pin);
    gpio_pull_up(g_oled_scl_pin);
    sleep_ms(50);                       // 0x32

    // Init command sequence (values dumped from the binary init table).
    const uint8_t init_seq[] = {
        0xAE,                           // display off
        0x20, 0x00,                     // memory addressing mode: horizontal
        0x40,                           // display start line 0
        0xD5, 0x80,                     // clock divide / osc freq
        0xD9, 0xF1,                     // pre-charge period
        0xDB, 0x30,                     // VCOMH deselect
        0x81, 0xFF,                     // contrast max
        0xD3, 0x00,                     // display offset 0
        0xDA, 0x12,                     // COM pins config
        0xA4,                           // resume to RAM content
        0xA6,                           // normal (non-inverted)
        0x8D, 0x14,                     // charge pump enable
        0xA8, 0x3F,                     // multiplex ratio 63 (= 64 rows)
        (uint8_t)(rotated ? 0xC0 : 0xC8),   // COM output scan direction
        (uint8_t)(rotated ? 0xA0 : 0xA1),   // segment re-map
        0x2E,                           // deactivate scroll
        0xAF,                           // display on
    };
    for (unsigned i = 0; i < sizeof init_seq; i++) {
        uint8_t pkt[2] = { 0x80, init_seq[i] };
        i2c_write_blocking(OLED_I2C, SSD1306_ADDR, pkt, 2, false);
    }
    sleep_ms(50);

    // show the animation's first frame immediately; playback then loops on core0
    // (oled_bootanim_service) until the first real VMU LCD write arrives.
    ssd1306_send(g_mw_bootanim_full[0], 1024, 0, 0x7F, 0, 7);

    oled_dma_init();
    s_bootanim_active = true;
    g_oled_enabled = true;

    // Periodic refresh: alarm pool repeating timer re-arms the DMA (DAT_10002eb0 µs period).
    // from 0x10002d64 tail: FUN_10009ec8(alarm, ..., oled_refresh_cb)   // TODO(verify period)
}

// One whole-frame transfer as IC_DATA_CMD entries, so a DMA channel can stream it with no CPU:
// a command transaction (control byte 0x00, the full-screen column and page window, STOP), then a
// data transaction (control byte 0x40, the 1024 pixel bytes, STOP). The controller starts the
// second transaction by itself after the first one's STOP.
static const uint16_t s_tx_head[TX_CMDS + 1] = {
    0x00, 0x21, 0x00, 0x7F, 0x22, 0x00, 0x07 | I2C_STOP_FLAG, 0x40,
};
static uint64_t s_tx_started_us;
static bool     s_tx_aborting;      // a wedged push is being aborted by the controller

// A push owns the bus while the DMA is feeding it or bytes are still in the FIFO or on the wire.
static bool tx_busy(const i2c_hw_t *hw)
{
    return dma_channel_is_busy(g_oled_dma_ch) || !(hw->status & I2C_IC_STATUS_TFE_BITS)
        || (hw->status & I2C_IC_STATUS_ACTIVITY_BITS);
}

// Copy the framebuffer into the transfer buffer and start the DMA; returns at once. The copy
// lets drawing go on during the ~11.5 ms the frame takes on the wire.
static void tx_start(i2c_hw_t *hw)
{
    // A NAK (panel missing or glitched) holds the TX FIFO flushed until the abort is cleared.
    if (hw->tx_abrt_source) (void)hw->clr_tx_abrt;

    memcpy(s_tx, s_tx_head, sizeof s_tx_head);
    const uint16_t *e = (const uint16_t *)(g_oled_fb + FB_DATA_OFF);
    for (int i = 0; i < 1024; i++) s_tx[TX_CMDS + 1 + i] = (uint8_t)e[i];
    s_tx[TX_LEN - 1] |= I2C_STOP_FLAG;

    s_tx_started_us = time_us_64();
    dma_channel_transfer_from_buffer_now(g_oled_dma_ch, s_tx, TX_LEN);
}

// from 0x10002eb8 — in the original a DMA kick: the caller never waited for the panel.
// The kick's callers include core1's Maple reply path (VMU LCD and block writes, the flush
// before a GET_CONDITION reply), where the budget is ~100 us. So a kick only marks the frame
// stale and core0's loop starts the DMA push (oled_service). That also makes core0 the only
// user of the I2C bus and of the transfer buffer, which core0's layout toggle and core1 used
// to share. A frame takes ~11.5 ms on the wire at 800 kHz; neither core waits for it.
static volatile bool s_present_pending;
void oled_refresh_kick(void)
{
    __dmb();                     // framebuffer writes before the flag
    s_present_pending = true;
}

// SD firmware update starting: the captioned white panel with an empty bar ("busy, do not
// power off"; details go to /Microsap/update.log). Caller pumps oled_service() to push it.
void oled_show_updating(void)
{
    oled_show_update_progress(0, 1);   // captions up, bar empty
}

// Minimal caption glyphs for the updater screen only (the firmware has no general font).
// 5x7 column bytes (LSB = top row), drawn black-on-white doubled to 10x14.
static const char    s_up_chars[] = "ADEFGIMNPRTUW";
static const uint8_t s_up_glyphs[][5] = {
    {0x7E,0x11,0x11,0x11,0x7E}, {0x7F,0x41,0x41,0x22,0x1C}, {0x7F,0x49,0x49,0x49,0x41},
    {0x7F,0x09,0x09,0x09,0x01}, {0x3E,0x41,0x49,0x49,0x7A}, {0x00,0x41,0x7F,0x41,0x00},
    {0x7F,0x02,0x0C,0x02,0x7F}, {0x7F,0x04,0x08,0x10,0x7F}, {0x7F,0x09,0x09,0x09,0x06},
    {0x7F,0x09,0x19,0x29,0x46}, {0x01,0x01,0x7F,0x01,0x01}, {0x3F,0x40,0x40,0x40,0x3F},
    {0x3F,0x40,0x38,0x40,0x3F},
};

// Center `s` (uppercase, letters from s_up_chars only) on page pair `page`/`page+1`.
static void up_caption(uint16_t *d, const char *s, unsigned page)
{
    unsigned n = 0; while (s[n]) n++;
    unsigned x = (128 - n * 12) / 2;
    for (; *s; s++, x += 12) {
        const uint8_t *g = NULL;
        for (unsigned i = 0; s_up_chars[i]; i++)
            if (s_up_chars[i] == *s) { g = s_up_glyphs[i]; break; }
        if (!g) continue;
        for (unsigned c = 0; c < 5; c++) {
            uint16_t v = 0;                       // 7 rows doubled -> 14-bit column
            for (unsigned b = 0; b < 7; b++)
                if (g[c] & (1u << b)) v |= 3u << (2 * b);
            uint8_t lo = (uint8_t)~v, hi = (uint8_t)~(v >> 8);
            d[page * 128 + x + 2 * c]           = lo;
            d[page * 128 + x + 2 * c + 1]       = lo;
            d[(page + 1) * 128 + x + 2 * c]     = hi;
            d[(page + 1) * 128 + x + 2 * c + 1] = hi;
        }
    }
}

// SD update screen: white panel, "FIRMWARE" on top, black bar growing left->right across the
// middle two pages (rows 24..39), "UPDATING" on the bottom. A full bar means staging is done
// and the apply/reset phase is running (display freezes there — flash apply runs from RAM
// with interrupts off and cannot touch I2C).
void oled_show_update_progress(unsigned done, unsigned total)
{
    if (!g_oled_fb || !total) return;
    unsigned cols = done >= total ? 128 : done * 128u / total;
    uint16_t *d = (uint16_t *)(g_oled_fb + FB_DATA_OFF);
    for (int i = 0; i < 1024; i++) d[i] = 0xFF;
    up_caption(d, "FIRMWARE", 0);
    up_caption(d, "UPDATING", 6);
    for (unsigned x = 0; x < cols; x++) {
        d[3 * 128 + x] = 0x00;
        d[4 * 128 + x] = 0x00;
    }
    oled_refresh_kick();
}

// Core0 main loop: start a push if a kick is pending and the bus is free. A kick during the push
// re-arms it. Never waits on the panel.
void oled_service(void)
{
    if (!g_oled_enabled) return;
    i2c_hw_t *hw = i2c_get_hw(OLED_I2C);

    if (s_tx_aborting) {
        if (hw->enable & I2C_IC_ENABLE_ABORT_BITS) return;   // controller still aborting
        (void)hw->clr_tx_abrt;
        s_tx_aborting = false;
    }
    if (tx_busy(hw)) {
        // A frame takes ~12 ms. One still on the bus after 100 ms is wedged (the clock held low
        // mid-frame). Stopping the DMA alone would leave the data transaction open, and the next
        // frame's window commands would land as pixels; the controller's ABORT sends a STOP and
        // flushes the FIFO, so the next push starts a clean transaction. The frame is repainted.
        if (time_us_64() - s_tx_started_us < 100000) return;
        dma_channel_abort(g_oled_dma_ch);
        hw->enable |= I2C_IC_ENABLE_ABORT_BITS;
        s_tx_aborting = true;
        s_present_pending = true;
        return;
    }
    if (!s_present_pending) return;
    s_present_pending = false;
    __dmb();
    tx_start(hw);
}

// Core0 main loop: loop the boot animation in the art area (cols 0..95, status column
// untouched) at the GIF's native 100 ms cadence until the first real VMU LCD write. If
// that write lands on core1 while a frame blit is in flight here, the art is repainted
// from the live VMU LCD so a one-shot writer (openMenu draws exactly once) is never lost.
void oled_bootanim_service(void)
{
    if (!g_oled_enabled || !s_bootanim_active) return;
    static uint64_t next_us;
    static unsigned frame;
    uint64_t now = time_us_64();
    if (now < next_us) return;
    next_us = now + MW_BOOTANIM_FRAME_MS * 1000ull;
    bool full = s_bootanim_full;
    const uint8_t *fr = (full ? g_mw_bootanim_full : g_mw_bootanim)[frame];
    frame = (frame + 1) % MW_BOOTANIM_FRAMES;
    unsigned cols = full ? 128 : 96;
    uint16_t *e = (uint16_t *)(g_oled_fb + FB_DATA_OFF);
    for (unsigned p = 0; p < 8; p++)
        for (unsigned x = 0; x < cols; x++)
            e[p * 128 + x] = fr[p * 128 + x];
    if (!s_bootanim_active && s_vmu_lcd_live)    // lost the race: restore the real art
        vmu_lcd_upscale(s_vmu_lcd_live);
    oled_refresh_kick();
}

// from 0x10002ef4 — upscale the 48x32 1bpp VMU LCD into the framebuffer's main area.
// Functional reconstruction: the original is a dense bit-packing loop. The VMU LCD is 48x32,
// 6 bytes/row (MSB = leftmost pixel). Each VMU pixel becomes a 2x2 block, so the art fills
// 96x64 — the whole panel height, up to the status column at col 96.
// The console writes VMU art already turned 180°, because a VMU sits upside down in the
// controller; the framebuffer here is upright (the panel's own flip is oled_init's), so the
// frame is read turned back: pixel (row, col) comes from (31 - row, 47 - col). Bench, 2026-10-19:
// without it the game's art showed upside down.
void vmu_lcd_upscale(const uint8_t *lcd_fb)
{
    if (!g_oled_fb) return;
    s_bootanim_active = false;       // first real art ends the boot-animation loop
    s_vmu_lcd_live = lcd_fb;         // remembered so a racing anim frame can be repainted
    uint16_t *fb = (uint16_t *)(g_oled_fb + FB_DATA_OFF);
    for (int row = 0; row < 32; row++) {
        unsigned page = (unsigned)row >> 2;              // 2 dest rows per source row
        uint16_t mask = (uint16_t)(3u << ((row & 3) * 2));
        for (int col = 0; col < 48; col++) {
            int sr = 31 - row, sc = 47 - col;
            int bit = (lcd_fb[sr * 6 + (sc >> 3)] >> (7 - (sc & 7))) & 1;
            uint16_t *e = &fb[page * 128 + col * 2];
            if (bit) { e[0] |= mask;            e[1] |= mask; }
            else     { e[0] &= (uint16_t)~mask; e[1] &= (uint16_t)~mask; }
        }
    }
}

// --- status glyph painters (write into fixed framebuffer page rows) ---

// from 0x10003188 — 0..9 digit, 10 = "GID". Banks 0/1 use label strips; 2..10 use digit glyphs.
void oled_draw_bank(unsigned bank)
{
    if (!g_oled_fb) return;
    switch (bank) {
    case 0:  fb_blit(0x2CE, g_glyph_bank1_a, 0x20); fb_blit(0x3CE, g_glyph_bank1_b, 0x40); break;
    case 1:  fb_blit(0x2CE, g_glyph_bank0_a, 0x20); fb_blit(0x3CE, g_glyph_bank0_b, 0x40); break;
    default: {
        // banks 2..10: 0x40-byte digit glyph split into two 0x20 strips on pages 2 and 3
        static const uint8_t *const digit[11] = {
            0, 0, g_glyph_bank2, g_glyph_bank3, g_glyph_bank4, g_glyph_bank5,
            g_glyph_bank6, g_glyph_bank7, g_glyph_bank8, g_glyph_bank9, g_glyph_bank10_gid,
        };
        if (bank > 10 || !digit[bank]) return;
        fb_blit(0x2CE, digit[bank], 0x20);
        fb_blit(0x3CE, digit[bank] + 0x20, 0x20);
        break;
    }
    }
}

// Dreamcast slot identity, top of the right column: "SLOT" (page 0), the port letter A-D
// (page 1), and the active VMU units "(1)" or "(1&2)" (page 2, page 3 cleared) — mirroring
// the BIOS's port-slot naming. port 0..3 = A..D; anything else keeps the "VMU" chrome until
// the console addresses us. (A bank cycle still paints the bank digit over pages 2/3; the
// unit list returns on the next port/dual-VMU state change.)
void oled_draw_slot(unsigned port, bool dual)
{
    if (!g_oled_fb) return;
    static const uint8_t *const letter[4] = {
        g_txt_port_a, g_txt_port_b, g_txt_port_c, g_txt_port_d,
    };
    if (port < 4) {
        fb_blit(0xCE,  g_txt_slot,    0x20);
        fb_blit(0x1CE, letter[port],  0x20);
        fb_blit(0x2CE, dual ? g_txt_units_12 : g_txt_units_1, 0x20);
        memset(g_oled_fb + 0x3CE, 0, 0x20 * 2);
    } else {
        fb_blit(0xCE,  g_icon_attach_off_a, 0x20);
        fb_blit(0x1CE, g_icon_attach_off_b, 0x20);
    }
    oled_refresh_kick();
}

// Storage-medium label (page 6 of the right column: "INT" alone, or "INT SD" when the
// card is mounted — this firmware uses internal flash AND SD at once) and the firmware
// version in the bottom-right corner (page 7, "FW 1.00").
void oled_draw_storage_icon(bool internal)
{
    (void)internal;                      // medium is a global property now, not per-VMU
    if (!g_oled_fb) return;
    extern uint8_t g_storage_status;     // 1 = no SD, 2 = SD mounted
    fb_blit(0x6CE, (g_storage_status == 2) ? g_txt_stor_intsd : g_txt_stor_int, 0x20);
    fb_blit(0x7CE, g_txt_fw, 0x20);
}

// from 0x100033b8 — was the SD dirty/flush indicator in the same slot; now just repaints
// the storage label (the dirty blink used unverified glyphs that rendered as garbage).
void oled_draw_sd_icon(bool dirty)
{
    (void)dirty;
    oled_draw_storage_icon(false);
}

// from 0x10003800 — active-layout icon (pages 4/5). layout: 1 std, 2 twin-stick, 3 alt, 4 racing.
void oled_draw_layout_icon(unsigned layout)
{
    if (!g_oled_fb) return;
    const uint8_t *a, *b;
    switch (layout) {
    case 1:  a = g_icon_layout_std_a;    b = g_icon_layout_std_b;    break;
    case 2:  a = g_icon_layout_ts_a;     b = g_icon_layout_ts_b;     break;
    case 4:  a = g_icon_layout_racing_a; b = g_icon_layout_racing_b; break;
    default: a = g_icon_layout_alt;      b = NULL;                   break;
    }
    fb_blit(0x4CE, a, 0x20);
    if (b) fb_blit(0x5CE, b, 0x40);
}

// from 0x10003938 — device-attached indicator (pages 0/1).
void oled_draw_attached_icon(bool attached)
{
    if (!g_oled_fb) return;
    if (attached) {
        fb_blit(0xCE, g_icon_attach_on_a, 0x20);
    } else {
        fb_blit(0xCE, g_icon_attach_off_a, 0x20);
        fb_blit(0x1CE, g_icon_attach_off_b, 0x40);
    }
}

// Path B addition — connected-input-device indicator. Matches the original pico2maple layout:
// the right-hand status column reads VMU (pages 0/1) / bank# (2/3) / DEVICE (4/5) / SD (6/7).
// We draw a 32x16 icon for the active input source into the pages-4/5 slot (cols 95..126) —
// the slot the dormant layout icon targeted (its only caller is dead code: main's mode-button
// branch, disabled on the floating pin). Called from core0 only, so it never races core1's
// VMU-art/bank/storage writes. Each icon is 32B page0 + 32B page1.
#define DEVICON_P0_OFF 0x4CE    // page4 col96:  FB_DATA_OFF + 2*(4*128 + 96)
#define DEVICON_P1_OFF 0x5CE    // page5 col96:  FB_DATA_OFF + 2*(5*128 + 96)
void oled_draw_device_icon(int type)
{
    if (!g_oled_fb) return;
    const uint8_t *g;
    switch (type) {
    case OLED_DEV_BT:    g = g_icon_dev_bt;    break;
    case OLED_DEV_PAD:   g = g_icon_dev_pad;   break;
    case OLED_DEV_KBD:   g = g_icon_dev_kbd;   break;
    case OLED_DEV_MOUSE: g = g_icon_dev_mouse; break;
    default:             g = NULL;             break;   // OLED_DEV_NONE -> clear the slot
    }
    if (g) {
        fb_blit(DEVICON_P0_OFF, g,      32);
        fb_blit(DEVICON_P1_OFF, g + 32, 32);
    } else {
        memset(g_oled_fb + DEVICON_P0_OFF, 0, 32 * 2);   // 32 uint16_t entries per page strip
        memset(g_oled_fb + DEVICON_P1_OFF, 0, 32 * 2);
    }
    oled_refresh_kick();
}
