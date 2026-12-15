// main.c — entry point + core0 control loop. Reconstructed from pico2maple flipped-bt:
// main (0x10000608) and the core0 loop (0x10000308). Core1 runs the Maple engine
// (maple_core1_main, 0x10000298); core0 handles USB/BT input, rumble output, and hotkeys.
#include <stdio.h>
#include <string.h>
#include "pico/stdlib.h"
#include "pico/bootrom.h"
#include "hardware/watchdog.h"
#include "pico/multicore.h"
#include "pico/flash.h"
#include "pico/util/queue.h"
#include "board.h"
#include "storage/storage.h"
#include "maple/maple.h"
#include "control.h"
#include "usb/usb_host.h"
#include "bt/bp32_platform.h"
#include "oled/oled.h"              // OLED_DEV_* + oled_draw_device_icon

// cross-module entry points
extern void maple_core1_main(void);                 // 0x10000298 (runs on core1)
extern void usb_host_init(void);                     // 0x10007f08
extern void usb_host_task(void);                     // 0x1000726c (tuh_task + poll)
extern bool usb_pad_connected(void);                 // 0x100072c8
extern void controller_poll(void);                   // 0x100002b0
extern void rumble_tick(void);                        // around 0x10007c70 (forward DC rumble)
extern void bt_init(void);                            // 0x10008d14
extern bool bt_ready(void);                           // 0x10008dcc
extern void cyw43_poll_init(void);                    // 0x1000723c
extern void p2m_board_init(void);                 // 0x10008140 (board.c)

// hotkey/layout plumbing
extern void dc_set_device_mode(int func, int sub);    // 0x10001494 (announce kbd/mouse/pad)
extern void dc_reset_device_mode(void);               // 0x1000151c
extern void oled_draw_layout_icon(unsigned layout);   // 0x10003800
extern void oled_refresh_kick(void);                  // 0x10002eb8
extern void oled_service(void);                       // core0 owns the OLED push (oled.c)
extern void oled_bootanim_service(void);              // loop the boot animation until first LCD art

// Shared flags/globals (addresses from the 0x10000308 literal pool).
extern volatile uint8_t g_core1_ready;   // @*DAT_100005e0 (set by core1 after Maple init)
static p2m_button_t g_mode_button;        // the physical mode/select button (button_init 0x3d50)
extern queue_t g_kbd_queue;               // @0x10000664 (12-byte elements, depth 0x14)

// from 0x10000608
int main(void)
{
    stdio_init_all();                     // 0x1000d844 (UART0 on GPIO0/1 @115200)
    sleep_ms(300);                        // let a serial terminal attach before the first prints
    puts("\n=== Starting pico2maple (Midwest Mods) ===");
    puts("[boot] build " __DATE__ " " __TIME__);

    p2m_board_init();                     // 0x10008140: GPIO15 layout sense
    printf("[boot] pin layout: %s  (Maple base GPIO%u)\n",
           g_layout_alternate ? "ALTERNATE (GPIO15 grounded)" : "standard", g_pins.maple_pin);

    // SD firmware update: must run before core1/BT exist (single core, no XIP contention).
    // Mounts the SD itself; if /Microsap/firmware.uf2 validates, this stages+applies and
    // RESETS instead of returning. On any rejection it returns and normal boot continues.
    {
        extern void sd_update_check(void);
        sd_update_check();
    }

    button_init(&g_mode_button, 15);      // 0x10003d50  // TODO(verify @0x10000608: button pin)
    usb_host_init();                      // 0x10007f08
    queue_init(&g_kbd_queue, 12, 0x14);   // 0x100091f8 + 0x1000a3d0
    puts("[boot] USB host + kbd queue up; launching core1 (Maple engine)");

    // Opt core0 into flash_safe_execute parking, so core1's settings_save can pause us
    // during its flash write (core1 opts in likewise for btstack's link-key saves).
    flash_safe_execute_core_init();
    multicore_launch_core1(maple_core1_main);   // 0x1000dd74 + 0x1000de64

    // fall into the core0 control loop (originally a separate function at 0x10000308)
    {   // wait for the Maple engine, but don't hang silently if core1 stalls
        uint64_t t = time_us_64();
        while (!g_core1_ready) {
            if (time_us_64() - t > 5000000) { puts("[boot] WARNING: core1 not ready after 5s"); t = time_us_64(); }
            tight_loop_contents();
        }
    }
    puts("[boot] core1 ready (Maple engine initialized)");

    bt_init();                            // 0x10008d14 ("failed to initialise cyw43_arch" on err)
    {   // BT is optional: time out instead of hanging so USB + Maple still work if BT fails
        uint64_t t = time_us_64();
        while (!bt_ready() && time_us_64() - t < 3000000) tight_loop_contents();
        puts(bt_ready() ? "[boot] Bluetooth ready" : "[boot] WARNING: Bluetooth not ready (USB + Maple still OK)");
    }
    cyw43_poll_init();                    // 0x1000723c

    control_init();                       // load settings + custom map now that SD/flash are up
    puts("[boot] control init done; entering main loop");

    // 300ms USB settle window before first poll (from the time_us_64 gate at 0x10000308 head)
    uint64_t t0 = time_us_64();
    while (time_us_64() - t0 < 300000 && !usb_pad_connected())
        usb_host_task();

    uint64_t hb = time_us_64();
    // Per-service worst-case latency meter (us), printed+reset each heartbeat. The BT stack
    // starves whenever core0 blocks; this fingers which service holds the loop (bench: pad
    // report stream freezes seconds at a time with the link up and no HCI events).
    static uint32_t svc_max[8];
    #define TIMED(i, call) do { uint64_t _t = time_us_64(); call; \
        uint32_t _d = (uint32_t)(time_us_64() - _t); if (_d > svc_max[i]) svc_max[i] = _d; } while (0)
    uint64_t loop_prev = time_us_64();
    static uint32_t s_loop_iters;
    for (;;) {
        {   uint64_t now = time_us_64();
            uint32_t gap = (uint32_t)(now - loop_prev); loop_prev = now;
            if (gap > svc_max[7]) svc_max[7] = gap;
            s_loop_iters++; }
        TIMED(0, usb_host_task());        // 0x1000726c
        TIMED(1, controller_poll());      // 0x100002b0 (reads pads, runs custom+layout mapping)
        TIMED(2, rumble_tick());          // 0x10007c70 (forward DC vibration to USB/BT pad)
        TIMED(3, slot2_tick());           // slot 2's SD-or-Pulsar choice
        TIMED(4, oled_bootanim_service()); // boot animation loop (no-op once real art arrived)
        TIMED(5, oled_service());         // present a frame core1 or the layout toggle kicked
        TIMED(6, sd_write_queue_service()); // write one VMU page core1 queued for the SD card

        // connected-device indicator: show the active input source (BT / pad / kbd / mouse)
        // in the OLED top-middle band; only redraw when it changes.
        {
            static int last_dev = -1;
            int dev = OLED_DEV_NONE;
            if (bp32_pad_connected())                   dev = OLED_DEV_BT;
            else {
                unsigned k = usb_host_kinds();
                if (xinput_pad_connected() || (k & 4u)) dev = OLED_DEV_PAD;
                else if (k & 1u)                        dev = OLED_DEV_KBD;
                else if (k & 2u)                        dev = OLED_DEV_MOUSE;
            }
            if (dev != last_dev) { last_dev = dev; oled_draw_device_icon(dev); }

            // Slot identity at the top of the status column once the console has addressed
            // us: "SLOT" + port letter (A-D) + active units "(1)" / "(1&2)".
            extern uint8_t maple_get_port(void);
            extern bool maple_dual_vmu(void);
            extern void oled_draw_slot(unsigned port, bool dual);
            extern void oled_bootanim_fullscreen(bool full);
            extern void oled_draw_storage_icon(bool internal);
            static uint8_t last_slot = 0xfe;
            static bool was_full = true;
            uint8_t slot = (uint8_t)(maple_get_port() | (maple_dual_vmu() ? 0x80 : 0));
            // Boot animation mode: full-screen until the console first addresses us, then
            // windowed so the status column shows. On that transition the full-screen frames
            // have been painting over the chrome — force every indicator to redraw.
            bool full = (slot & 0x7f) == 0x7f;
            oled_bootanim_fullscreen(full);
            if (was_full && !full) {
                was_full = false;
                last_dev = -1;
                last_slot = 0xfe;
                oled_draw_storage_icon(false);
            }
            if (slot != last_slot) { last_slot = slot; oled_draw_slot(slot & 0x7f, slot >> 7); }
        }

        // heartbeat every ~3s so the log shows the loop is alive + current status
        if (time_us_64() - hb > 3000000) {
            hb = time_us_64();
            extern volatile uint32_t g_maple_frames, g_maple_dev_req, g_maple_get_cond;
            extern volatile uint32_t g_maple_rx_words, g_maple_rx_resync, g_maple_cond_sent, g_maple_devreq_sent, g_maple_last_miss;
            extern volatile uint32_t g_bp32_reports;
            extern volatile uint64_t g_bp32_last_report_us;
            extern const char *pulsar_link_heartbeat(void);
            static uint32_t prev_reports;
            uint32_t rate = (g_bp32_reports - prev_reports) / 3;
            prev_reports = g_bp32_reports;
            uint32_t age_ms = g_bp32_last_report_us
                ? (uint32_t)((time_us_64() - g_bp32_last_report_us) / 1000) : 0;
            if (age_ms > 9999) age_ms = 9999;
            extern dc_controller_cond_t g_dc_controller_cond;
            const p2m_gamepad_t *gp = usb_get_gamepad();
            if (!gp) gp = xinput_get_gamepad();
            if (!gp) gp = bp32_get_gamepad();
            const dc_controller_cond_t *c = &g_dc_controller_cond;
            extern uint8_t g_storage_status;
            extern uint8_t g_txdump_main[120], g_txdump_vmu[120];
            extern volatile uint8_t g_txdump_main_len, g_txdump_vmu_len;
            static bool dumped_main, dumped_vmu;
            if (!dumped_main && g_txdump_main_len) {
                dumped_main = true;
                printf("[txdump] main devinfo:");
                for (int i = 0; i < g_txdump_main_len; i++) printf(" %02x", g_txdump_main[i]);
                printf("\n");
            }
            if (!dumped_vmu && g_txdump_vmu_len) {
                dumped_vmu = true;
                printf("[txdump] vmu devinfo:");
                for (int i = 0; i < g_txdump_vmu_len; i++) printf(" %02x", g_txdump_vmu[i]);
                printf("\n");
            }
            extern volatile uint32_t g_maple_lcd_minfo, g_maple_lcd_writes;
            extern volatile uint32_t g_maple_rx_badsum;
            extern volatile uint32_t g_core1_ticks, g_maple_rx_timeouts, g_maple_tx_wedges;
            extern volatile uint8_t g_core1_phase;
            extern uint32_t g_rxdump_rej[24], g_rxdump_dtx[24];
            extern volatile uint8_t g_rxdump_pending;
            if (g_rxdump_pending) {        // core1-captured reject ring (core1 never prints)
                g_rxdump_pending = 0;
                uint32_t rs = g_maple_rx_resync;
                printf("[rxdump] resync=%lu badsum=%lu last 24 rejected words:",
                       (unsigned long)rs, (unsigned long)g_maple_rx_badsum);
                for (int i = 0; i < 24; i++)
                    printf(" %02x", (unsigned)(g_rxdump_rej[(rs + i) % 24] & 0xff));
                printf("\n[rxdump] us-after-txend:");
                for (int i = 0; i < 24; i++)
                    printf(" %lu", (unsigned long)g_rxdump_dtx[(rs + i) % 24]);
                printf("\n");
            }
            {   // bad-checksum frame headers (full frame received, checksum failed):
                // len,src,dst,cmd of the corrupt frame @ us-after-our-TX-end / our last TX cmd
                extern uint32_t g_bsdump_hdr[12], g_bsdump_ctx[12];
                static uint32_t s_bs_seen;
                uint32_t bs = g_maple_rx_badsum;
                if (bs != s_bs_seen) {
                    s_bs_seen = bs;
                    printf("[bsdump] badsum=%lu newest-last len,src,dst,cmd@dtx/txcmd:",
                           (unsigned long)bs);
                    for (int i = 0; i < 12; i++) {
                        uint32_t h = g_bsdump_hdr[(bs + i) % 12], c = g_bsdump_ctx[(bs + i) % 12];
                        printf(" %02x,%02x,%02x,%02x@%lu/%02x",
                               (unsigned)(h & 0xff), (unsigned)((h >> 8) & 0xff),
                               (unsigned)((h >> 16) & 0xff), (unsigned)(h >> 24),
                               (unsigned long)(c & 0xffffffu), (unsigned)(c >> 24));
                    }
                    printf("\n");
                }
            }
            extern volatile uint16_t g_cond_btn_and;
            extern volatile uint8_t g_cond_jx_min, g_cond_jx_max, g_cond_jy_min, g_cond_jy_max;
            printf("[sent] btnAND=%04x jx=%02x-%02x jy=%02x-%02x\n",
                   g_cond_btn_and, g_cond_jx_min, g_cond_jx_max, g_cond_jy_min, g_cond_jy_max);
            g_cond_btn_and = 0xffff;
            g_cond_jx_min = 0xff; g_cond_jx_max = 0;
            g_cond_jy_min = 0xff; g_cond_jy_max = 0;
            printf("[hb] sd=%u usb_pad=%d xpad=%d bt_pad=%d layout=%d | DC rxw=%lu rsync=%lu bsum=%lu frames=%lu "
                   "devreq=%lu/%lu cond=%lu/%lu lcd=%lu/%lu miss=%06lx c1=%lu/%u rxto=%lu txw=%lu%s | bt %lu/s age=%lums | out: btn=%04x lt=%02x rt=%02x stick=%02x,%02x s2=%02x,%02x | pulsar=%s\n",
                   g_storage_status, usb_pad_connected(), xinput_pad_connected(), bp32_pad_connected(), g_active_layout,
                   (unsigned long)g_maple_rx_words, (unsigned long)g_maple_rx_resync,
                   (unsigned long)g_maple_rx_badsum,
                   (unsigned long)g_maple_frames, (unsigned long)g_maple_dev_req,
                   (unsigned long)g_maple_devreq_sent,
                   (unsigned long)g_maple_get_cond, (unsigned long)g_maple_cond_sent,
                   (unsigned long)g_maple_lcd_minfo, (unsigned long)g_maple_lcd_writes,
                   (unsigned long)g_maple_last_miss,
                   (unsigned long)g_core1_ticks, (unsigned)g_core1_phase,
                   (unsigned long)g_maple_rx_timeouts, (unsigned long)g_maple_tx_wedges,
                   gp ? " [pad active]" : "",
                   (unsigned long)rate, (unsigned long)age_ms,
                   c->buttons, c->ltrig, c->rtrig, c->joyx, c->joyy, c->joy2x, c->joy2y, pulsar_link_heartbeat());
            printf("[svc] max-us usb=%lu ctl=%lu rum=%lu s2=%lu anim=%lu oled=%lu sdq=%lu loop=%lu iters=%lu\n",
                   (unsigned long)svc_max[0], (unsigned long)svc_max[1], (unsigned long)svc_max[2],
                   (unsigned long)svc_max[3], (unsigned long)svc_max[4], (unsigned long)svc_max[5],
                   (unsigned long)svc_max[6], (unsigned long)svc_max[7], (unsigned long)s_loop_iters);
            s_loop_iters = 0;
            memset(svc_max, 0, sizeof svc_max);
        }

        // Serial console commands (debug UART): CLI reflash/reboot without touching BOOTSEL.
        //   P2M_BOOTSEL -> reboot into the USB bootloader (mass-storage; flash.sh copies the UF2)
        //   P2M_REBOOT  -> plain reboot (re-runs boot + self-test)
        {
            static char cmd[24];
            static unsigned cmdlen;
            int ch = getchar_timeout_us(0);
            if (ch >= 0) {
                if (ch == '\n' || ch == '\r') {
                    cmd[cmdlen] = 0;
                    cmdlen = 0;
                    if (strcmp(cmd, "P2M_BOOTSEL") == 0) {
                        puts("[cmd] rebooting into BOOTSEL (USB drive mode)");
                        sleep_ms(50);
                        reset_usb_boot(0, 0);
                    } else if (strcmp(cmd, "P2M_BT_CLEAR") == 0) {
                        extern void uni_bt_del_keys_safe(void);
                        uni_bt_del_keys_safe();      // wipe all stored BT bonds (fresh-sync state)
                        puts("[cmd] BT bonds cleared - put the pad in sync mode to re-pair");
                    } else if (strcmp(cmd, "P2M_BT_SCAN") == 0) {
                        extern void uni_bt_start_scanning_and_autoconnect_safe(void);
                        uni_bt_start_scanning_and_autoconnect_safe();
                        puts("[cmd] BT scanning/pairing window forced open");
                    } else if (strcmp(cmd, "P2M_CMDSTATS") == 0) {
                        extern volatile uint32_t g_maple_cmd_hist[256];
                        printf("[cmdstats]");
                        for (int i = 0; i < 256; i++)
                            if (g_maple_cmd_hist[i])
                                printf(" %02x:%lu", i, (unsigned long)g_maple_cmd_hist[i]);
                        printf("\n");
                    } else if (strcmp(cmd, "P2M_VMU_DIR") == 0) {
                        extern uint8_t *g_vmu_image_dbg;
                        extern volatile uint32_t g_maple_blk_writes, g_maple_last_wspec;
                        extern volatile uint32_t g_maple_blk_reads, g_maple_blk_read_errs,
                                                 g_maple_last_rspec, g_maple_minfo_reqs;
                        printf("[vmu] writes=%lu last_wspec=%08lx\n",
                               (unsigned long)g_maple_blk_writes, (unsigned long)g_maple_last_wspec);
                        printf("[vmu] reads=%lu errs=%lu last_rspec=%08lx minfo=%lu\n",
                               (unsigned long)g_maple_blk_reads, (unsigned long)g_maple_blk_read_errs,
                               (unsigned long)g_maple_last_rspec, (unsigned long)g_maple_minfo_reqs);
                        if (g_vmu_image_dbg) {
                            const uint8_t *dir = g_vmu_image_dbg + 253 * 512;  // directory block
                            for (int e = 0; e < 4; e++) {
                                const uint8_t *d = dir + e * 32;
                                printf("[vmu] dir%d: %02x %02x loc=%02x%02x name=%.12s\n",
                                       e, d[0], d[1], d[3], d[2], (const char *)d + 4);
                            }
                            const uint8_t *fat = g_vmu_image_dbg + 254 * 512;
                            int used = 0;
                            for (int b = 0; b < 512; b += 2)
                                if (!(fat[b] == 0xfc && fat[b+1] == 0xff)) used++;
                            printf("[vmu] fat non-free entries=%d\n", used);
                        }
                    } else if (strcmp(cmd, "P2M_REBOOT") == 0) {
                        puts("[cmd] rebooting");
                        sleep_ms(50);
                        watchdog_reboot(0, 0, 50);
                    }
                } else if (cmdlen < sizeof cmd - 1) {
                    cmd[cmdlen++] = (char)ch;
                } else {
                    cmdlen = 0;    // overlong garbage: drop
                }
            }
        }

        // Mode button DISABLED: it was wired to GPIO15 (a guess; original pin is a TODO),
        // which on the Maple Tap is the floating layout-sense pin. Noise on the floating
        // input produced phantom presses: random VMU bank switches ("memory card removed/
        // recognized" on screen) plus settings flash writes that park core0 (BT) mid-game.
        // Controller hotkeys (View+RB/LB etc.) provide the same functions.
        int ev = 0; (void)g_mode_button;        // TODO: map the real button pin from the schematic
        if (ev == 1) {
            maple_request_bank_switch(+1);       // 0x100008f0
        } else if (ev == 2) {
            // layout toggle path (0x10000308: 0x10001494 + icon 0x10003800)
            dc_reset_device_mode();              // 0x1000151c
            oled_draw_layout_icon(0);
            oled_refresh_kick();                 // 0x10002eb8
        }
    }
}
