// maple.c — Maple bus engine, reconstructed from pico2maple flipped-bt (build "Mar 4 2026").
// Primary sources: FUN_10000298 (core1 main, LTO-inlined giant), FUN_10001550 (rx),
// FUN_10001660 (tx), FUN_100008f0/0x1000090c helpers; PIO programs @0x1005e4b4/0x1005e4f8
// (reconstructed byte-exact in maple.pio).
//
// Topology (verified from literal pools):
//   RX engine: PIO0 (0x50200000), SM0, program maple_rx (24 instr), clkdiv 1.0 (0x10000),
//              SHIFTCTRL=0x80890000 (FJOIN_RX | PUSH_THRESH=8 | OUT_SHIFTDIR_R | AUTOPUSH),
//              PINCTRL = IN_BASE=pin.  Wrap: offset+0 .. offset+23.
//   TX engine: PIO1 (0x50300000), SM0, program maple_tx (30 instr), clkdiv 0x0008e700
//              (= 8 + 231/256 ≈ 8.902 → ~16.85 MHz at 150 MHz sysclk → ~2 Mbps Maple cell),
//              SHIFTCTRL=0x50060000 (FJOIN_TX | PULL_THRESH=8 | AUTOPULL | OUT_SHIFTDIR_R
//              TODO(verify @0x10001bb0 const 0x50060000: exact field decode)),
//              PINCTRL = OUT_BASE=pin,OUT_COUNT=2, SET_BASE=pin,SET_COUNT=2, (SIDESET_BASE=pin+1
//              set but side-set unused).  Wrap: offset+0 .. offset+29.
//   Both Maple GPIOs carry function PIO1 (TX) by default; PIO0 reads raw input levels, so RX
//   needs no gpio muxing.  Pin base comes from the config global @0x20002a01 (alternate layout
//   build: GPIO6=SDCKA "Maple 1", GPIO7=SDCKB "Maple 2").

#include <string.h>
#include <stdio.h>
#include "pico/stdlib.h"
#include "pico/multicore.h"
#include "pico/flash.h"
#include "pico/util/queue.h"
#include "hardware/pio.h"
#include "hardware/gpio.h"
#include "hardware/structs/sio.h"   // sio_hw->gpio_set/gpio_clr for the scope trigger
#include "maple.h"

#ifndef SCOPE_TRIG_GPIO
#define SCOPE_TRIG_GPIO 20          // bench: RX-resync scope trigger (Ch3); unused in std layout
#endif
#include "maple.pio.h"   // generated: maple_tx_program / maple_rx_program
#include "maple_frames.h"   // decoded Maple response headers
#include "pulsar_card.h"
#include "slot2.h"
#include "bt/pulsar_lcd.h"

// Controller GET_CONDITION reply: DATA_TRANSFER (cmd 8), 3 words (func + 8-byte condition),
// src AP 0x20 (main peripheral). Verified from the original: header DAT_10001b6c = 0x08002003.
#define MAPLE_HDR_DATA_COND_CONTROLLER 0x08002003u

// ---- Globals (addresses from the binary; names ours) --------------------------
// @0x20002a01: Maple GPIO base pin (u8, part of the board-config struct in .data)
extern uint8_t g_maple_pin;                       // = 6 in this flipped build
extern uint8_t g_storage_status;                  // 1 = no SD, 2 = SD mounted
// @0x2000fd4b: Maple port/unit number captured from the last host frame (bits 7:6 of AP)
static uint8_t g_maple_port;
// set to 1 by core1 once the Maple engine has finished initializing (core0 waits on it)
volatile uint8_t g_core1_ready;
// diagnostics: how many Maple frames the Dreamcast has sent us (printed by core0 heartbeat)
volatile uint32_t g_maple_frames, g_maple_dev_req, g_maple_get_cond;
// raw RX activity: FIFO words pulled / resyncs on garbage — tells "no line activity" apart
// from "activity we can't sync on"
volatile uint32_t g_maple_rx_words, g_maple_rx_resync;
volatile uint32_t g_maple_rx_badsum;     // complete frames that failed the XOR checksum
volatile uint32_t g_core1_ticks;         // protocol-loop iterations (aliveness; hb c1=)
volatile uint8_t  g_core1_phase;         // 1=housekeeping 2=rx-wait 3=handler/tx
volatile uint32_t g_maple_rx_timeouts;   // rx waits that hit the 250ms silent-bus deadline
volatile uint32_t g_maple_tx_wedges;     // TX feed/TXSTALL waits that hit their deadline
uint32_t g_rxdump_rej[24];               // last 24 rejected RX words (core0 prints)
uint32_t g_rxdump_dtx[24];               // us since our last TX end, per rejected word
volatile uint8_t g_rxdump_pending;       // core1 requests a core0-side [rxdump] print
uint32_t g_bsdump_hdr[12];               // headers of the last 12 bad-checksum frames
uint32_t g_bsdump_ctx[12];               // frame-start us after prev TX end (24b) | last TX cmd << 24
volatile uint32_t g_last_tx_hdr;         // header word of our most recent TX frame
// Heartbeat-interval aggregates of the controller condition actually transmitted.
volatile uint16_t g_cond_btn_and = 0xffff;
volatile uint8_t  g_cond_jx_min = 0xff, g_cond_jx_max, g_cond_jy_min = 0xff, g_cond_jy_max;
static uint64_t g_prev_txend_us;         // when our previous TX finished (bus released)
volatile uint32_t g_maple_cond_sent;   // controller condition replies actually transmitted
volatile uint32_t g_maple_devreq_sent;  // DEVICE_STATUS replies actually transmitted
volatile uint32_t g_maple_last_miss;    // latest unanswered GET_CONDITION: (func << 8) | dst
volatile uint32_t g_maple_blk_writes;   // BLOCK_WRITE count (storage func)
volatile uint32_t g_maple_last_wspec;   // raw spec word of the latest storage write
volatile uint32_t g_maple_blk_reads;    // BLOCK_READ count (storage func)
volatile uint32_t g_maple_blk_read_errs;// BLOCK_READs we answered with a file error
volatile uint32_t g_maple_last_rspec;   // raw spec word of the latest storage read
volatile uint32_t g_maple_minfo_reqs;   // GET_MEDIA_INFO (storage) count
volatile uint32_t g_maple_lcd_minfo;    // GET_MEDIA_INFO (LCD func) count
volatile uint32_t g_maple_lcd_writes;   // BLOCK_WRITE (LCD func) count
uint8_t *g_vmu_image_dbg;               // debug window into the VMU image (set at core1 init)
// @0x20001668: attached sub-peripheral mask (P2M_SUBPERIPH_*); also patches sender AP on TX
uint8_t g_subperiph_mask;
// After an RX resync, hide the subdevice bits from this many main DEVICE_STATUS replies so
// the console re-probes the VMU slot (KOS 2.x otherwise never retries a lost probe).
static volatile uint8_t g_subdev_renudge;
static volatile uint64_t g_last_vmu_devreq_us;   // last console DEVINFO aimed at the VMU
// true when controller slot 2 hosts a second (SD-backed) VMU instead of the rumble pack; when
// false, slot 2's buffer backs the VMU docked in a Pulsar instead (pulsar_card.c)
static bool g_dual_vmu;
// Rewrite a response header's source-AP byte (bits 8..15) to `src` (slot nibble: 0x01 / 0x02).
#define VMU_HDR(base, src) (((uint32_t)(base) & 0xffff00ffu) | ((uint32_t)(src) << 8))
// @0x2000e970: RX frame buffer (0x400 bytes: len,src,dst,cmd + payload + xor)
static uint8_t g_rx_buf[0x400];
// @0x2000f98c: TX staging buffer (header + byte-swapped payload + checksum)
static uint8_t g_tx_buf[0x400 + 8];
// @0x20005e2c / @0x20005e68: controller / mouse condition blocks.
// Controller cond is defined in dc_mapping.c (its producer); the rest live here (the engine owns them).
extern dc_controller_cond_t g_dc_controller_cond;
dc_mouse_cond_t g_dc_mouse_cond;
// @0x20006b20 (+ body) : current DEVICE_STATUS payload, rebuilt on layout switch
uint8_t g_devinfo_payload[112];
// keyboard condition block + feed queue (queue_init(q, 12, 5) with claimed spinlock, @core1 init)
uint8_t g_dc_kbd_cond[16];
queue_t g_kbd_queue;

// Cross-module (other reconstruction units)
extern void sd_ensure_dirs(void);                           // 0x100039d0
extern void maple_build_device_info_blocks(void *hdr, void *body, int func); // 0x1000066c
extern void vmu_build_device_info(void *hdr, void *body);   // 0x10000824
extern void vmu_init(uint8_t *vmu_buf);                     // 0x10002568
extern int  vmu_init_slot2(uint8_t *v);                    // second SD-backed VMU (slot 2)
extern void vmu_load_bank(uint8_t *vmu_buf, int bank, int gameid, ...); // 0x10002948
extern void vmu_load_gameid_bank(uint8_t *vmu_buf, int flags);          // 0x10002aa0
extern void vmu_bank_cycle(uint8_t *vmu_buf, bool forward, uint32_t t_lo, uint32_t t_hi); // 0x10002ac4
extern int  vmu_flush_dirty(uint8_t *vmu_buf, ...);         // 0x1000278c (1 flushed, 0 clean, -1 queue full)
extern int  vmu_block_read(void *v, uint32_t addr);         // 0x10002748 (0 = ok)
extern void vmu_block_write(uint8_t *vmu_buf, uint32_t addr, const void *data, int words); // 0x100028a4
extern void vmu_lcd_write(uint8_t *vmu_buf, uint32_t addr, const void *data, int words);   // 0x1000290c
extern int  vmu_set_condition(uint8_t *vmu_buf, const void *cond, int len); // 0x10002bbc (buzzer)
extern int  vmu_gameid_store(uint8_t *vmu_buf, const void *payload, int len); // 0x10002b44
extern void vmu_storage_enable(int en);                     // 0x10003938
extern void vmu_invalidate(void);                           // 0x10002eb8
extern void vmu_media_info_build(void *v);                  // 0x10002250
extern int  vmu_lcd_render_notify(void *v);                 // 0x100028f4
extern void oled_init(bool rotated);          // 0x10002d64
extern void oled_draw_bank(unsigned bank);
extern queue_t g_sd_write_queue;                            // drained on core0
extern volatile uint32_t g_sd_write_fails;                  // page writes that failed
extern int  rumble_get_cond(void *a, void *b);              // 0x10007c30
extern void rumble_set_block(void *a, void *b);             // 0x10007c14 (BLOCK_WRITE func 0x100)
extern void rumble_start(void *a, void *b);                 // 0x10007b60 (SET_CONDITION func 0x100)
extern void rumble_stop(void);                              // 0x10007c4c
extern void usb_announce(void *x);                          // 0x10007b24 TODO(verify semantics)
// settings (storage module)
extern int  settings_load(void *s, int x);                  // 0x10003e94
extern int  settings_save(void *s, int x);                  // 0x10003f48
extern void settings_defaults(void *s);                     // 0x10003fe4
extern void settings_set(void *s, int field, const void *v);// 0x10004020
extern int  settings_get(void *s, int field, void *out);    // 0x100040d0
extern int  settings_update_field(int field, const void *v, int x); // 0x10004120
extern int  settings_read_field(int field, void *v, int x); // 0x10004218
// config (mapping module)

// ---- Hotkey-side requests ------------------------------------------------------
// @0x2000????: pending bank-switch request (0 = none, +1/-1) — set by mapper hotkeys.
static volatile int8_t g_bank_switch_req;

// from 0x100008f0 (FUN_100008f0)
void maple_request_bank_switch(int dir)
{
    if ((dir == 1 || dir == -1) && g_bank_switch_req == 0)
        g_bank_switch_req = (int8_t)dir;
}

// from 0x1000090c (FUN_1000090c): every g_hotplug_interval_us, toggle storage attach state —
// detaches/attaches the VMU storage function so the DC re-enumerates after SD insert/remove.
static uint64_t g_hotplug_deadline;      // @DAT_1000097c
static uint8_t  g_storage_state;         // @DAT_10000980 (bit1 = attached)
extern uint32_t g_hotplug_interval_us;   // @DAT_10000988
void maple_storage_hotplug_tick(void)
{
    if (time_us_64() < g_hotplug_deadline) return;
    if (g_storage_state & 2) {
        g_storage_state &= ~2;
        rumble_stop();                   // TODO(verify @0x1000090c): call is 0x10007c4c
        vmu_storage_enable(0);
        vmu_invalidate();
    } else {
        usb_announce(/*@DAT_10000984*/ 0);
        g_storage_state |= 2;
        vmu_storage_enable(1);
        vmu_invalidate();
    }
    g_hotplug_deadline = time_us_64() + g_hotplug_interval_us;
}

// ---- Slot 2: the SD card's VMU or the Pulsar's ----------------------------------
// One buffer, never both: slot2.h decides where slot 2 heads, this moves it. A switch is an unplug
// and a replug: slot 2's bit is down from its first step until 300 ms after its last, answered
// throughout as the bank switch does, so the console sees the card go and drops its cached
// directory. A switch can end in the pass it began (a drained Pulsar to SD); without the 300 ms no
// reply would ever carry the bit down. Leaving SD flushes first; leaving the Pulsar drains first,
// then reloads SD, the one step that stops core1.
static slot2_backing_t s_slot2;            // what vmu_buf2 holds
static volatile uint8_t s_slot2_choice;    // SETTINGS_FIELD_SLOT2, posted by core0
static bool     s_slot2_moving;            // a switch has begun: the bit is down
static uint64_t s_slot2_back;              // a switch has ended: the bit stays down until then
static uint64_t s_slot2_lost;              // when the Pulsar holding slot 2 went; 0 while it has not
static uint32_t s_slot2_fails;             // g_sd_write_fails as the switch began

void maple_request_slot2(uint8_t choice) { s_slot2_choice = choice; }

static void slot2_set_bit(bool on)
{
#ifdef P2M_BARE_CONTROLLER
    (void)on;                              // bare A/B build: no subdevices, ever
    g_subperiph_mask &= ~P2M_SUBPERIPH_RUMBLE;
#else
    if (on) g_subperiph_mask |= P2M_SUBPERIPH_RUMBLE;
    else    g_subperiph_mask &= ~P2M_SUBPERIPH_RUMBLE;
#endif
}

// One step per pass of the protocol loop, so Maple is answered throughout but for the SD read.
// Returns early while a step cannot finish yet.
static void slot2_move(uint8_t *vmu_buf, uint8_t *vmu_buf2, bool linked, uint32_t idle_frames)
{
    if (!s_slot2_moving) {
        if (idle_frames < 100) return;   // as the bank switch: never pull a card out mid-save
        s_slot2_moving = true;
        s_slot2_fails = g_sd_write_fails;
        slot2_set_bit(false);
        printf("[slot2] leaving %s\n", s_slot2 == SLOT2_SD ? "SD" : "the Pulsar");
    }
    if (s_slot2 == SLOT2_SD) {
        // Every dirty page into the write queue, and the queue onto the card. A card pulled while
        // it held slot 2 is never initialised again (no detect pin): its page fails and is retried
        // each second for ever, and must not wedge the switch. Three failures since the switch
        // began count as that, and it goes on without what is unwritten; a transient failure
        // clears on a retry, and the flush carries on.
        if (g_sd_write_fails - s_slot2_fails < 3 &&
            (vmu_flush_dirty(vmu_buf2) != 0 || !queue_is_empty(&g_sd_write_queue)))
            return;
        g_dual_vmu = false;
        s_slot2 = SLOT2_PULSAR;
        pulsar_card_attach();            // the link pulls it; the bit follows presence
    } else {
        // The push drains first. With no link nothing can drain: only the chord gets here then,
        // since slot2_target holds the slot while the card is owed blocks. A drop gets the same
        // grace as there, so a reconnect inside it still delivers them; after it they are dropped.
        if (!pulsar_card_drained()) {
            if (linked || time_us_64() - s_slot2_lost < SLOT2_GRACE_US) return;
            puts("[slot2] the Pulsar is gone: blocks owed to its card dropped");
        }
        pulsar_card_release();
        uint64_t t = time_us_64();
        g_dual_vmu = vmu_init_slot2(vmu_buf2) == 0;  // core1 answers nothing during the read
        oled_draw_bank(vmu_buf[0x202cc]);            // vmu_state_t.bank: the load drew slot 2's
        printf("[slot2] SD %s in %lu ms\n", g_dual_vmu ? "loaded" : "failed",
               (unsigned long)((time_us_64() - t) / 1000));
        s_slot2 = SLOT2_SD;
    }
    s_slot2_moving = false;
    s_slot2_back = time_us_64() + 300000;   // the bank switch's 300 ms off the bus
    printf("[slot2] now %s\n", s_slot2 == SLOT2_SD ? "SD" : "the Pulsar");
}

// Each pass, ahead of the frame: head slot 2 where slot2_target says, then hold its bit to what
// it holds, so the console sees the card once pulled and loses it when the Pulsar goes. Without
// SD, slot 2 is the Pulsar's for good, as on main.
static void slot2_service(uint8_t *vmu_buf, uint8_t *vmu_buf2, uint32_t idle_frames)
{
    if (g_storage_status == 2) {
        bool linked = pulsar_card_linked();
        uint64_t now = time_us_64();
        if (linked || s_slot2 != SLOT2_PULSAR) s_slot2_lost = 0;
        else if (!s_slot2_lost) s_slot2_lost = now;
        slot2_backing_t want = slot2_target(s_slot2_choice, s_slot2, linked,
                                            s_slot2_lost ? now - s_slot2_lost : 0,
                                            !pulsar_card_drained());
        if (want != s_slot2) slot2_move(vmu_buf, vmu_buf2, linked, idle_frames);
        else s_slot2_moving = false;     // a switch called off before it moved anything
    } else s_slot2_moving = false;       // the card failed mid-switch: slot 2 stays where it is
    // Down from a switch's first step until 300 ms after its last; until a switch begins (it waits
    // for the bus to go idle), it follows the card as ever.
    if (!s_slot2_moving && time_us_64() >= s_slot2_back)
        slot2_set_bit(s_slot2 == SLOT2_SD ? g_dual_vmu : pulsar_card_present());
}

// ---- RX -----------------------------------------------------------------------
// from 0x10001550 (FUN_10001550).  Frame arrives as PIO-autopushed 8-bit groups; the start
// pattern leaves the stream misaligned by 2 bits, so bytes are rebuilt as
// (prev & 3) << 6 | cur >> 2.  First synchronized byte whose FIFO word matches
// (w & 0xfc) == 0x84 begins the frame.  Layout: [len][src][dst][cmd] + len*4 + xor.
// Re-arm the RX state machine: restart at program start, flush the FIFO, release SDCKB.
// Called at TX END (maple_tx_frame tail) so the receiver is live within a couple of us of
// the bus going idle, and once at protocol-loop start. It must NOT run on every
// maple_rx_frame entry: dca3 DMAs its next frame back-to-back behind our reply (bench
// 2026-12-12: rejected words timestamped 11-40us after TX end), and an entry-restart
// destroys the words of a frame that is already arriving.
void __no_inline_not_in_flash_func(maple_rx_rearm)(maple_pio_ctx_t *rx)
{
    PIO pio = rx->pio;
    uint sm = rx->sm;
    pio->sm[sm].instr = pio_encode_jmp(rx->offset) & 0x1f;    // raw: SM_INSTR = offset&0x1f
    hw_xor_bits(&pio->sm[sm].shiftctrl, PIO_SM0_SHIFTCTRL_FJOIN_RX_BITS);
    hw_xor_bits(&pio->sm[sm].shiftctrl, PIO_SM0_SHIFTCTRL_FJOIN_RX_BITS);
    hw_set_bits(&pio->ctrl, 1u << (PIO_CTRL_SM_RESTART_LSB + sm));
    pio->sm[sm].instr = pio_encode_jmp(rx->offset) & 0x1f;
    // release SDCKB back to input with pull-up (host drives the bus now)
    gpio_set_pulls(g_maple_pin + 1, true, false);
    gpioc_bit_oe_put(g_maple_pin + 1, 0);   // RP2350 GPIO coprocessor single-bit OE clear
                                            // TODO(verify @0x10001594): OUT vs OE register
}

// RX context for the TX-end re-arm (set once at protocol-loop init).
static maple_pio_ctx_t *s_rearm_rx_ctx;

// RAM-resident: core1 must keep draining the 8-word RX FIFO (~128us at Maple
// speed) even while core0's prints/reads monopolize the XIP bus; an instruction
// fetch stall mid-frame overflows the FIFO by a word -> badsum + resync.
int __no_inline_not_in_flash_func(maple_rx_frame)(maple_pio_ctx_t *rx)
{
    PIO pio = rx->pio;
    uint sm = rx->sm;

    int idx = 0, expect = 5;
    uint8_t prev = 0, xorsum = 0;
    bool synced = false;
    for (;;) {
        // Busy-poll (core1 dedicated), bounded: a word-to-word gap on a live bus is ~us,
        // so 250ms of silence means no frame is in flight. Return -2 and let the protocol
        // loop re-arm the RX SM and tick its aliveness counter — a wedged/deaf receiver
        // (bench 2026-12-12: core1 never recovered from a console hard-freeze, deaf across
        // a DC reboot, counters frozen at frames=2699) now self-heals instead of blocking
        // here forever.
        {
            uint32_t spins = 0;
            // raw timer register, not time_us_64(): that call fetches flash code and
            // this wait runs between the words of a live frame (wrap-safe 32-bit cmp)
            uint32_t dl = timer_hw->timerawl + 250000u;
            while (pio->fstat & (1u << (PIO_FSTAT_RXEMPTY_LSB + sm)))
                if ((++spins & 0x3ff) == 0 && (int32_t)(timer_hw->timerawl - dl) > 0) {
                    g_maple_rx_timeouts++;
                    return -2;
                }
        }
        uint32_t w = pio->rxf[sm];
        g_maple_rx_words++;
        uint8_t raw = (uint8_t)w;
        uint8_t byte = (uint8_t)(((prev & 3) << 6) | (raw >> 2));
        if (!synced) {
            if ((w & 0xfc) == 0x84) {                   // start-pattern residue signature
                synced = true; idx = 0; expect = 5; prev = raw;
                sio_hw->gpio_clr = 1u << SCOPE_TRIG_GPIO;   // regained sync -> trigger low
            } else {                                     // garbage: clear FIFO, resync
                sio_hw->gpio_set = 1u << SCOPE_TRIG_GPIO;   // lost sync -> trigger high
                g_maple_rx_resync++;
                // We provably dropped (part of) a frame. KOS 2.x probes a subdevice exactly
                // once — if the lost frame was its VMU probe (or our reply to it), the VMU
                // stays invisible forever. Hide the VMU bit from the next few main-device
                // replies, then restore it: the mask change makes KOS re-probe the slot.
                //
                // RATE-LIMITED (2026-12-11): at most one nudge per second, edge-triggered.
                // dca3/GTA3's forked KOS (skmp/dca3-kos) re-probes any device whose
                // maple_dev_valid() is false on EVERY vblank, and — lacking the unmerged
                // one-frame-per-destination fix — DMAs that DEVINFO back-to-back with the
                // GET_CONDITION to the same slot. Setting renudge on every resync pinned the
                // VMU hidden, held maple_dev_valid() false, and the game then flooded DEVINFO
                // every vblank: a self-sustaining resync storm unique to this game. Nudging at
                // most 1 Hz lets the VMU stay visible, the device validate, and the flood stop,
                // while still recovering the one-shot KOS 2.x probe loss it was added for.
                // GATED (2026-12-12): additionally, only nudge when the console has NOT
                // probed the VMU recently. The nudge exists for KOS 2.x, which probes a
                // subdevice exactly once and needs the mask toggle to retry; a console that
                // is already re-probing on its own (dca3 re-probes every vblank) needs no
                // nudge — hiding the mask there just invalidates the device it was about to
                // accept, sustaining the probe flood (GTA3 stuck at load, bench 2026-12-12).
                {
                    static uint64_t s_next_renudge_us;
                    uint64_t now = time_us_64();
                    if (g_subdev_renudge == 0 && now >= s_next_renudge_us &&
                        (g_last_vmu_devreq_us == 0 || now - g_last_vmu_devreq_us > 2000000)) {
                        g_subdev_renudge = 3;
                        s_next_renudge_us = now + 1000000;
                    }
                }
                // re-arming diagnostic: keep the last 24 rejected words in a ring; CORE0
                // prints them (hb tick) when g_rxdump_pending is set. core1 must NEVER
                // printf in the protocol path: stdout is mutex-serialized across cores, so
                // a core1 print can block ~ms behind core0's heartbeat while dca3's next
                // back-to-back frame lands 11-40us later into an 8-word FIFO — the eaten
                // frames caused the resync burst -> VMU re-probe spike -> console crash
                // chain seen at both hard freezes (bench 2026-12-13, wired pad plays clean).
                g_rxdump_rej[(g_maple_rx_resync - 1) % 24] = w;
                {
                    uint64_t dtx = time_us_64() - g_prev_txend_us;
                    g_rxdump_dtx[(g_maple_rx_resync - 1) % 24] =
                        dtx > 0xffffffffu ? 0xffffffffu : (uint32_t)dtx;
                }
                if (g_maple_rx_resync == 24 || (g_maple_rx_resync % 4096) == 0)
                    g_rxdump_pending = 1;
                // full re-arm: FIFO flush + SM restart + jump to program start (the old
                // entry-restart used to redo the jmp; entry no longer touches the SM)
                maple_rx_rearm(rx);
            }
            continue;
        }
        g_rx_buf[idx++] = byte;
        if (idx == 1)
            expect = (int16_t)byte * 4 + 5;             // len*4 payload + 4 hdr + 1 xor
        else if (idx == expect) {
            if (xorsum == byte) return 0;               // final byte is the checksum
            {   // bad checksum: we DO have the whole frame — ring-log its header + timing
                unsigned k = g_maple_rx_badsum % 12;    // (core0 prints; never printf here)
                g_bsdump_hdr[k] = g_rx_buf[0] | (g_rx_buf[1] << 8) |
                                  ((uint32_t)g_rx_buf[2] << 16) | ((uint32_t)g_rx_buf[3] << 24);
                uint64_t dtx = time_us_64() - g_prev_txend_us;   // frame END vs our TX end
                g_bsdump_ctx[k] = (dtx > 0xffffffu ? 0xffffffu : (uint32_t)dtx) |
                                  (g_last_tx_hdr & 0xff000000u);
            }
            g_maple_rx_badsum++;
            return -1;
        }
        xorsum ^= byte;
        prev = raw;
    }
}

// ---- TX -----------------------------------------------------------------------
// from 0x10001660 (FUN_10001660)
volatile uint32_t g_maple_tx_count;     // every frame we actually transmit (any command)
volatile uint32_t g_maple_cmd_hist[256]; // RX count per Maple command byte

// Which Dreamcast port (0..3 = A..D) is addressing us; 0xff until the first DEVICE_REQUEST.
// Read by core0 for the OLED port-letter display.
uint8_t maple_get_port(void)
{
    return g_maple_dev_req ? g_maple_port : 0xff;
}

// Whether controller slot 2 currently hosts the second (SD-backed) VMU (OLED unit list).
bool maple_dual_vmu(void)
{
    return g_dual_vmu;
}
static uint64_t g_rx_frame_us;          // when the current RX frame's parse began
// One-shot captures of the exact staged TX bytes (header+payload+xor) for the first
// main-device and first VMU DEVICE_STATUS replies; core0's heartbeat prints then clears.
uint8_t g_txdump_main[120], g_txdump_vmu[120];
volatile uint8_t g_txdump_main_len, g_txdump_vmu_len;

void maple_tx_frame(maple_pio_ctx_t *tx, const maple_frame_t *frame)
{
    g_maple_tx_count++;
    g_last_tx_hdr = frame->header;
    PIO pio = tx->pio;
    uint sm = tx->sm;
    uint pin = g_maple_pin;
    uint8_t *hdr = (uint8_t *)&((maple_frame_t *)frame)->header;

    // Patch AP bytes: port number into bits 7:6 of src+dst; if dst requests sub-peripherals
    // (bit6 of original src byte — TODO(verify @0x10001660 bit test)), OR in our mask.
    uint8_t port_bits = (uint8_t)(g_maple_port << 6);
    uint8_t src = hdr[1];
    hdr[2] = port_bits | (hdr[2] & 0x3f);
    hdr[1] = port_bits | (src & 0x3f);
    if (src & 0x20) {                                  // "I am a sub-peripheral" flag path
        uint8_t mask = g_subperiph_mask;
        if (g_subdev_renudge && hdr[3] == 0x05) {      // DEVICE_STATUS reply during a renudge:
            mask = 0;                                  // hide subdevices -> console re-probes
            g_subdev_renudge--;                        // them when the bits come back
        }
        hdr[1] = port_bits | (src & 0x20) | mask;
    }

    // Route both pins to the TX PIO's gpio function (func computed from PIO base),
    // preset both lines high as outputs, enable the SM.
    uint func = (((uintptr_t)pio + 0xafe00000u) >> 20) + 6;  // PIO0→6, PIO1→7 (RP2350)
    gpio_set_function(pin + 1, func);
    pio_sm_set_pins_with_mask(pio, sm, (1u << pin) | (1u << (pin + 1)),
                                        (1u << pin) | (1u << (pin + 1)));
    pio_sm_set_pindirs_with_mask(pio, sm, (1u << pin) | (1u << (pin + 1)),
                                           (1u << pin) | (1u << (pin + 1)));
    hw_set_bits(&pio->ctrl, 1u << sm);

    // Stage: header word, then payload words byte-reversed, then XOR checksum byte.
    uint32_t *stage = (uint32_t *)g_tx_buf;
    uint32_t hdrw = frame->header;
    stage[0] = hdrw;
    uint len = hdrw & 0xff;
    uint8_t x = (uint8_t)(hdrw ^ (hdrw >> 8) ^ (hdrw >> 16) ^ (hdrw >> 24));
    int total;
    if (len == 0) {
        g_tx_buf[4] = x;
        total = 5;
    } else {
        const uint8_t *p = frame->payload;
        for (uint i = 0; i < len; i++, p += 4) {
            stage[1 + i] = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
                           (uint32_t)p[2] << 8  | p[3];
            x ^= p[0] ^ p[1] ^ p[2] ^ p[3];
        }
        g_tx_buf[4 + len * 4] = x;
        total = 5 + len * 4;
    }

    // Feed one byte per FIFO word (<<24; TX program consumes 8 bits per word via autopull
    // threshold 8), then wait for true completion via the FDEBUG TXSTALL handshake.
    // Bounded waits: a full reply is <1ms of bus time, so 5ms without progress means the
    // TX SM is stuck (e.g. console froze holding a line a PIO wait is watching). Bail but
    // still fall through to the release sequence below so the bus pins are always freed.
    uint64_t txdl = time_us_64() + 5000;
    for (int i = 0; i < total; i++) {
        while (pio->fstat & (1u << (PIO_FSTAT_TXFULL_LSB + sm)))
            if (time_us_64() > txdl) { g_maple_tx_wedges++; goto tx_release; }
        pio->txf[sm] = (uint32_t)g_tx_buf[i] << 24;
    }
    {
        uint32_t stall = 1u << (PIO_FDEBUG_TXSTALL_LSB + sm);
        while (!(pio->fdebug & stall))
            if (time_us_64() > txdl) { g_maple_tx_wedges++; goto tx_release; }
        pio->fdebug = stall;                 // clear
        while (!(pio->fdebug & stall))       // set again = SM drained and stalled on pull
            if (time_us_64() > txdl) { g_maple_tx_wedges++; goto tx_release; }
    }
tx_release:

    // Return the bus to idle/RX: SDCKB driven high momentarily then released to SIO input
    // with pull, both pins back to inputs, SM disabled.
    gpioc_bit_out_put(pin + 1, 1);       // TODO(verify @0x100017a4): OUT=1 then OE=0 order
    gpioc_bit_oe_put(pin + 1, 0);
    gpio_set_function(pin + 1, GPIO_FUNC_SIO);
    gpio_set_pulls(pin + 1, false, true); // TODO(verify @0x100017d8): args read as pull-DOWN
    pio_sm_set_consecutive_pindirs(pio, sm, pin, 2, false);
    hw_clear_bits(&pio->ctrl, 1u << sm);
    g_prev_txend_us = time_us_64();
    // Re-arm RX NOW: during our TX the RX SM heard our own transmission (shared lines) and
    // its FIFO/state is garbage. The console's next frame can start within tens of us of our
    // last bit (dca3 back-to-back DMA) - it must land in a clean, armed receiver.
    if (s_rearm_rx_ctx)
        maple_rx_rearm(s_rearm_rx_ctx);
}

// ---- Line probe -------------------------------------------------------------------
// Raw SIO capture of the Maple lines around the first bus activity. Prints the state
// transition sequence: '.' = idle (both high), 'a' = SDCKA(pin) low, 'b' = SDCKB(pin+1) low,
// '0' = both low. A Maple start should read: . a 0 a 0 a 0 a 0 a .  (A low, B pulses 4x).
static void maple_line_probe(uint32_t window_ms)
{
    uint pin = g_maple_pin;
    uint32_t mask = (1u << pin) | (1u << (pin + 1));
    // Pull both lines up first — the TX teardown leaves a pulldown on SDCKB, which would
    // make a floating line read low and masquerade as "stuck".
    gpio_set_pulls(pin, true, false);
    gpio_set_pulls(pin + 1, true, false);
    sleep_ms(2);

    // Per-line edge counts over 1s: definitive liveness check for each wire.
    uint32_t ea = 0, eb = 0, prev_in = sio_hw->gpio_in;
    uint64_t end = time_us_64() + 1000000;
    while (time_us_64() < end) {
        uint32_t cur = sio_hw->gpio_in, d = cur ^ prev_in;
        if (d & (1u << pin))       ea++;
        if (d & (1u << (pin + 1))) eb++;
        prev_in = cur;
    }
    printf("[probe] edges in 1s: SDCKA(GPIO%u)=%lu  SDCKB(GPIO%u)=%lu  idle_state=%u\n",
           pin, (unsigned long)ea, pin + 1, (unsigned long)eb,
           (unsigned)((sio_hw->gpio_in >> pin) & 3));

    uint64_t dl = time_us_64() + (uint64_t)window_ms * 1000;
    while ((sio_hw->gpio_in & mask) != mask)            // wait for idle-high
        if (time_us_64() > dl) { printf("[probe] lines never idle (state=%u)\n",
                                        (unsigned)((sio_hw->gpio_in >> pin) & 3)); return; }
    while ((sio_hw->gpio_in & mask) == mask)            // wait for first activity
        if (time_us_64() > dl) { puts("[probe] no bus activity in window"); return; }

    char seq[97];
    uint32_t prev = (sio_hw->gpio_in >> pin) & 3;
    static const char glyph[4] = { '0', 'b', 'a', '.' };   // bit0=A level, bit1=B level
    seq[0] = glyph[prev];
    int n = 1;
    uint32_t quiet = 0;
    while (n < 96 && quiet < 3000000) {                 // ~20ms+ of silence ends capture
        uint32_t cur = (sio_hw->gpio_in >> pin) & 3;
        if (cur != prev) { seq[n++] = glyph[cur]; prev = cur; quiet = 0; }
        else quiet++;
    }
    seq[n] = 0;
    printf("[probe] %d transitions: %s\n", n, seq);
}

// ---- Loopback self-test ---------------------------------------------------------
// TX and RX share the Maple pins (RX taps raw input levels), so a transmitted frame should be
// captured by our own RX engine. Validates both PIO programs + framing + checksum on real
// hardware without a Dreamcast. Expected decode for the ACK test frame: 00 01 00 07 06.
static void maple_loopback_test(maple_pio_ctx_t *rx, maple_pio_ctx_t *tx)
{
    PIO pio = rx->pio;
    uint sm = rx->sm;

    // restart RX at program start + clear its FIFO (same prologue as maple_rx_frame)
    pio->sm[sm].instr = pio_encode_jmp(rx->offset) & 0x1f;
    hw_xor_bits(&pio->sm[sm].shiftctrl, PIO_SM0_SHIFTCTRL_FJOIN_RX_BITS);
    hw_xor_bits(&pio->sm[sm].shiftctrl, PIO_SM0_SHIFTCTRL_FJOIN_RX_BITS);
    hw_set_bits(&pio->ctrl, 1u << (PIO_CTRL_SM_RESTART_LSB + sm));
    pio->sm[sm].instr = pio_encode_jmp(rx->offset) & 0x1f;
    gpio_set_pulls(g_maple_pin + 1, true, false);

    maple_frame_t f = { .header = MAPLE_HDR_ACK_MAIN, .payload = 0 };
    maple_tx_frame(tx, &f);                       // blocking; RX FIFO (8 deep) holds the echo

    uint32_t w[16];
    int n = 0;
    uint64_t dl = time_us_64() + 50000;
    while (n < 16 && time_us_64() < dl) {
        if (!(pio->fstat & (1u << (PIO_FSTAT_RXEMPTY_LSB + sm))))
            w[n++] = pio->rxf[sm];
    }
    printf("[selftest] loopback raw words (%d):", n);
    for (int i = 0; i < n; i++) printf(" %02x", (unsigned)(w[i] & 0xff));
    printf("\n");
    if (n >= 6 && (w[0] & 0xfc) == 0x84) {
        static const uint8_t expect[5] = { 0x00, 0x01, 0x00, 0x07, 0x06 };
        uint8_t prev = (uint8_t)w[0], b[15];
        int k = 0;
        for (int i = 1; i < n && k < 15; i++) {
            uint8_t raw = (uint8_t)w[i];
            b[k++] = (uint8_t)(((prev & 3) << 6) | (raw >> 2));
            prev = raw;
        }
        printf("[selftest] decoded:");
        for (int i = 0; i < k; i++) printf(" %02x", b[i]);
        printf("  -> %s\n", (k >= 5 && memcmp(b, expect, 5) == 0)
               ? "PASS (Maple RX+TX verified)" : "MISMATCH (framing/bit-order bug)");
    } else {
        puts("[selftest] FAIL: RX captured nothing/no sync - Maple PIO RX or TX broken");
    }
}

// ---- Core1: engine init + protocol loop ----------------------------------------
// from 0x10000298 (FUN_10000298).  The 128KB VMU image + response staging buffers live on
// core1's stack (frame ≈ 0x20630 bytes).
void maple_core1_main(void)
{
    static maple_pio_ctx_t rx_ctx = { pio0, 0, 0 };
    static maple_pio_ctx_t tx_ctx = { pio1, 0, 0 };
    // 128KB VMU image: static (.bss) rather than on core1's stack (the original kept it on the
    // stack, which needs a custom core1 stack region; a static buffer is cleaner for our build).
    // Sized to cover the FULL vmu_state_t (image + response areas + media_resp @0x20419 +
    // slack). The previous 131264 (0x200C0) only covered image+block-response: every boot,
    // vmu_init wrote ~0x375 bytes past the buffer into adjacent .bss - which after the VMU
    // re-enable build landed on Bluetooth state and silently broke pairing.
    static uint8_t vmu_buf[0x20600];     // auStack_20468 (original stack frame was 0x20630)
    static uint8_t vmu_buf2[0x20600];    // slot-2 VMU (SD-backed); enabled only when SD mounts
    uint8_t settings[256];               // auStack_20568
    // ALL_STATUS payload: devinfo (112B) + 80B free-device-status extension.
    static uint8_t s_allstat[192];
    // Real Dreamcast controllers answer GET_ALL_STATUS with this 80-byte "free device status"
    // version string; cluoma's firmware omitted it (binary has no such text). Some games
    // (e.g. Outtrigger) require the full identity before accepting the pad. Source: MaplePad
    // (see recon/notes/device-identity-maplepad.md). Exactly 80 bytes, space-padded.
    static const char g_free_device_status[80] =
        "Version 1.010,1998/09/28,315-6211-AB   ,Analog Module : The 4th Edition.5/8  +DF";

    // (core0 is the lockout victim — set up in main before launch — so core1 can pause it
    // around flash writes; core1 itself is not a victim.)
    // Let core0 park this core during its flash writes (btstack link-key TLV saves via
    // flash_safe_execute). Without this, BT pairings silently fail to persist to flash and
    // every bond is lost on power-off.
    flash_safe_execute_core_init();

#ifndef DEBUG_UART_OLED              // OLED shares GPIO4/5 with the debug UART; skip it when debugging
    oled_init(true);                 // 180° flip so the display reads upright when plugged into
                                     // the Dreamcast (connector at the bottom). // 0x10002d64
#else
    puts("[core1] OLED disabled (debug UART on GPIO4/5)");
#endif
    sd_ensure_dirs();
    printf("[core1] SD status=%u (1=no SD, 2=mounted)\n", g_storage_status);

    // Maple pins: pull-ups on, SDCKB SIO-output-disabled (bus idles pulled high)
    uint pin = g_maple_pin;
    gpio_pull_up(pin + 1);               // 0x10008fc4(pin+1) TODO(verify single-arg identity)
    gpio_set_pulls(pin, true, false);
    gpio_set_pulls(pin + 1, true, false);

    // Device info blocks: controller (per active layout) + VMU.
    // NOTE: pass NULL for the ref pair — our dispatch uses explicit headers; the original wrote
    // the pair at devinfo-8 (adjacent globals), which here would underflow into unrelated .bss.
    // The VMU body is 112 bytes and needs a real static home (a 28-byte stack buffer overflowed).
    static uint8_t vmu_devinfo_body[112];
    static uint8_t vmu_devinfo_ref[8];           // {header, body*} pair (vmu_devinfo_ref_t)
    maple_build_device_info_blocks(NULL, g_devinfo_payload, MAPLE_FUNC_CONTROLLER);
    memcpy(s_allstat, g_devinfo_payload, 112);
    memset(s_allstat + 112, 0, 80);
    vmu_build_device_info(vmu_devinfo_ref, vmu_devinfo_body);

    // Condition blocks
    g_dc_controller_cond.func = 0x01000000;          // FUNC_CONTROLLER big-endian
    g_dc_controller_cond.buttons = 0xffff;
    memset(&g_dc_controller_cond.joyx, 0x80, 4);
    g_dc_mouse_cond.func = 0x00020000;               // FUNC_MOUSE big-endian (0x200)
    g_dc_mouse_cond.buttons = 0xff;
    g_dc_mouse_cond.dx = g_dc_mouse_cond.dy = g_dc_mouse_cond.wheel = 0x200;
    *(uint32_t *)g_dc_kbd_cond = 0x40000000;         // FUNC_KEYBOARD big-endian

    // keyboard event queue: 12-byte elements, depth 5, own spinlock
    queue_init_with_spinlock(&g_kbd_queue, 12, 5, spin_lock_claim_unused(true));

    g_vmu_image_dbg = vmu_buf;
    puts("[core1] VMU init...");
    vmu_init(vmu_buf);
    puts("[core1] VMU ready");
    // NOTE: the status screen (bank/INT/SD glyphs) is drawn into the framebuffer but NOT
    // presented yet — our reconstructed glyph offsets wrap across page boundaries and render
    // garbled. Keep the clean splash until the OLED layout is corrected with hardware feedback.
    // TODO(oled): fix glyph offsets / page wrapping, then present the status screen here.
    // VMU re-enabled: its devinfo body is now byte-verified against the binary, and the
    // ALL_STATUS garbage reply (prime rejection suspect) is fixed.
#ifdef P2M_BARE_CONTROLLER
    // A/B discriminator build (bench 2026-12-13): present a bare controller — no VMU, no
    // slot-2 device — so dca3 never exercises its VMU-LCD/save paths through us. If this
    // build survives where the full build freezes, the dca3 hang lives in the subdevice
    // interaction; if it still freezes, it's the controller data itself.
    puts("[core1] BARE-CONTROLLER build: no VMU / no slot 2");
#else
    g_subperiph_mask |= P2M_SUBPERIPH_VMU;        // slot 1 occupied (internal VMU)

    // Dual-VMU: if an SD card mounted, bring up a second VMU on controller slot 2 (SD-backed).
    // This occupies the slot the rumble pack would use, so rumble is off while dual-VMU is on.
    if (g_storage_status == 2 && vmu_init_slot2(vmu_buf2) == 0) {
        g_dual_vmu = true;
        g_subperiph_mask |= P2M_SUBPERIPH_RUMBLE; // slot-2 bit set; answered as a VMU below
        puts("[core1] slot 2: SD-backed VMU up (dual VMU; rumble disabled)");
    }
#endif
    // Without the SD card, slot 2's buffer holds the VMU docked in a Pulsar, which the link
    // fills once one connects. With it, slot 2 boots as SD: no Pulsar is up before Bluetooth,
    // and slot2_service moves it once one connects, if chosen. Before g_core1_ready: core0
    // starts Bluetooth only after it.
    pulsar_card_init(vmu_buf2);
    s_slot2 = g_storage_status == 2 ? SLOT2_SD : SLOT2_PULSAR;
    if (s_slot2 == SLOT2_PULSAR) pulsar_card_attach();
    pulsar_lcd_init();
    usb_announce(/*DAT_10001b80*/ 0);

    // Settings load + custom-map load now live on core0 in control_init(); core1 just loads the
    // default VMU bank. The gameid/bank selection re-runs once control_init() sets the prefs and
    // bumps g_devinfo_rebuild. (See control.c; this split is a Path-B change from the original,
    // which did all of this on core1.)
    (void)settings;
    vmu_load_bank(vmu_buf, 0, false);

    // ---- PIO bring-up (exact register values preserved) ----
    rx_ctx.offset = pio_add_program(pio0, &maple_rx_program);
    pio_sm_set_consecutive_pindirs(pio0, 0, pin, 2, false);
    {
        pio_sm_config c = {0};
        c.clkdiv    = 0x00010000;                                   // 1.0
        c.execctrl  = (rx_ctx.offset << 7) | ((rx_ctx.offset + 23) << 12)
                      | ((uint)(pin & 0x1f) << 24);   // JMP_PIN = SDCKA — the RX program's
                                                      // `jmp pin`; without it RX watches GPIO0
        c.shiftctrl = 0x80890000;  // FJOIN_RX | PUSH_THRESH=8 | OUT_SHIFTDIR | AUTOPUSH
        c.pinctrl   = (uint)pin << 15;                              // IN_BASE
        pio_sm_init(pio0, 0, rx_ctx.offset, &c);
    }
    // RP2350 SHIFTCTRL.IN_COUNT = 2: expose only SDCKA/SDCKB to IN PINS (raw decomp:
    // puVar2[0x34] = (SHIFTCTRL & ~0x1f) + 2 — reg 0xD0 is SHIFTCTRL, not PINCTRL).
    pio0->sm[0].shiftctrl = (pio0->sm[0].shiftctrl & ~0x1fu) + 2;
    hw_set_bits(&pio0->ctrl, 1u << 0);

    tx_ctx.offset = pio_add_program(pio1, &maple_tx_program);
    pio_sm_set_consecutive_pindirs(pio1, 0, pin, 2, false);
    gpio_set_function(pin, 7);             // both pins muxed to PIO1 (TX) permanently
    gpio_set_function(pin + 1, 7);
    {
        pio_sm_config c = {0};
        c.clkdiv    = 0x0008e700;                                   // ≈8.902
        c.execctrl  = ((tx_ctx.offset << 7) | ((tx_ctx.offset + 29) << 12)) & 0xe0ffffff
                      | ((uint)pin << 24);  // TODO(verify): low 5 bits of EXECCTRL hi-byte
        c.shiftctrl = 0x50060000;  // FJOIN_TX | PULL_THRESH=8 | AUTOPULL | shiftdir
        c.pinctrl   = ((uint)(pin + 1) << 10) /*side base (unused)*/ |
                      ((uint)pin << 5) /*SET_BASE*/ | pin /*OUT_BASE*/ |
                      (2u << 26) /*SET_COUNT*/ | (2u << 20) /*OUT_COUNT*/;
        pio_sm_init(pio1, 0, tx_ctx.offset, &c);
    }
    hw_set_bits(&pio1->ctrl, 1u << 0);
    hw_clear_bits(&pio1->ctrl, 1u << 0);   // enable+disable: TX armed but idle

    memset(g_rx_buf, 0, 0x400);
    static uint8_t g_storage_announce;     // @DAT_10001bb0
    g_storage_announce = 1;
    // Scope trigger (bench): GPIO20 is driven HIGH on an RX resync and LOW on regained sync,
    // so Ch3's rising edge marks the exact moment we lose frame sync. GPIO20 is unused in the
    // standard bench layout. Pure diagnostic — remove for release builds.
    gpio_init(SCOPE_TRIG_GPIO);
    gpio_set_dir(SCOPE_TRIG_GPIO, GPIO_OUT);
    gpio_put(SCOPE_TRIG_GPIO, 0);
    printf("[core1] Maple PIO up on GPIO%u/%u (scope trig GPIO%u)\n", pin, pin+1, SCOPE_TRIG_GPIO);
    maple_loopback_test(&rx_ctx, &tx_ctx);       // hear our own TX: validates RX+TX end-to-end
    maple_line_probe(6000);                       // raw waveform of first console frame (6s window)
    puts("[core1] entering protocol loop (waiting for Dreamcast)");
    s_rearm_rx_ctx = &rx_ctx;       // enable the TX-end RX re-arm from here on
    maple_rx_rearm(&rx_ctx);        // initial arm (maple_rx_frame no longer restarts at entry)
    g_core1_ready = 1;              // signal core0 that the Maple engine is up

    // ---- Protocol loop ----
    uint32_t frames_lo = 0, frames_hi = 0;
    uint64_t bank_debounce_deadline = 0, autosave_deadline = 0;
    bool autosave_armed = false;

    for (;;) {
        g_core1_phase = 1;               // housekeeping (slot2/SD service, devinfo rebuild)
        // (a) pending VMU bank switch, as the original: once the bus has been idle 100 frames,
        //     take slot 1's VMU off the bus so the console sees the card removed and drops its
        //     cached directory, wait DAT_1000217c (300 ms), switch, then put the card back.
        //     The original also saved the bank to the settings blob and restored it at boot;
        //     this tree restores nothing, so it saves nothing.
        if (g_bank_switch_req == 0) {
            // (b) SD flush tick: after >99 frames idle-ish, flush dirty VMU blocks
            //     (raw: if (*DAT_10001bc0 && frames>99) { vmu_flush_dirty(); hotplug_tick(); })
        } else if (bank_debounce_deadline == 0) {
            if (frames_lo > 99) {
                g_subperiph_mask &= ~P2M_SUBPERIPH_VMU;
                bank_debounce_deadline = time_us_64() + 300000;
            }
        } else if (time_us_64() >= bank_debounce_deadline) {
            vmu_bank_cycle(vmu_buf, g_bank_switch_req == 1, 0, 0);
            bank_debounce_deadline = 0;
            g_bank_switch_req = 0;
#ifndef P2M_BARE_CONTROLLER
            g_subperiph_mask |= P2M_SUBPERIPH_VMU;
#endif
        }
        // (a2) slot 2's backing, SD or the Pulsar's VMU, and its bit. Here, ahead of the receive,
        //      so the SD read that ends a switch never delays a reply to a frame already in.
        slot2_service(vmu_buf, vmu_buf2, frames_lo);

        // (c) layout switched? → rebuild controller device-info after a short delay
        extern volatile int16_t g_active_layout, g_devinfo_rebuild;
        if (g_devinfo_rebuild) {
            // g_devinfo_rebuild is only a "rebuild needed" signal (it carries the layout id).
            // The builder's func argument must be a Maple function code; it reads the active
            // layout internally. Passing the layout here produced a function-less device info,
            // so any re-enumeration after boot (console power cycle, reconnect) ignored us.
            maple_build_device_info_blocks(NULL, g_devinfo_payload, MAPLE_FUNC_CONTROLLER);
            memcpy(s_allstat, g_devinfo_payload, 112);
            memset(s_allstat + 112, 0, 80);
            g_devinfo_rebuild = 0;
        }

        // (d) receive one frame; on checksum error send NOTHING. The original TXes some
        //     header here (FUN_10001660 with DAT_10001ee8, likely a 0xFC retransmit request —
        //     TODO(verify @0x10001c06)), but our placeholder was header 0: an all-zero cmd=0
        //     frame. Under GTA3's resync bursts that malformed TX can collide with the
        //     console's next poll (it has already timed out) and corrupt its RX mid-DMA —
        //     crashed/froze the DC on bench 2026-12-12. Silence = console timeout + retry.
        g_core1_ticks++;                 // aliveness (hb c1=): a wedged core1 reads static
        g_core1_phase = 2;
        int rxr = maple_rx_frame(&rx_ctx);
        if (rxr == -2) {                 // 250ms of bus silence: re-arm the receiver so a
            maple_rx_rearm(&rx_ctx);     // dead/deaf RX SM recovers, then keep looping
            continue;
        }
        if (rxr == -1)
            continue;
        g_core1_phase = 3;
        frames_lo++;
        g_maple_frames++;
        g_rx_frame_us = time_us_64();
        g_maple_cmd_hist[g_rx_buf[3]]++;    // per-command RX histogram (dumped via CLI)

        const uint8_t *f = g_rx_buf;     // [len][src][dst][cmd]
        uint8_t len = f[0], dst = f[2], cmd = f[3];
        uint32_t func = *(const uint32_t *)(f + 4);   // first payload word (host order)
        // Slot 2 answers as what it holds, and only while its bit is up (slot2_service).
        bool slot2_up  = (dst & 2) && (g_subperiph_mask & P2M_SUBPERIPH_RUMBLE);
        bool to_pulsar = slot2_up && s_slot2 == SLOT2_PULSAR;
        bool to_vmu    = (dst & 1) && (g_subperiph_mask & P2M_SUBPERIPH_VMU);
        bool to_vmu2   = slot2_up && s_slot2 == SLOT2_SD;
        bool to_rumble = (dst & 2) && !g_dual_vmu && !to_pulsar && (g_subperiph_mask & P2M_SUBPERIPH_RUMBLE);
        // Selected VMU instance for this frame (slot 1 internal, or slot 2 SD) + its src-AP
        // nibble for replies. vmu_buf2 is only valid when g_dual_vmu is set.
        uint8_t *vp   = to_vmu ? vmu_buf : (to_vmu2 ? vmu_buf2 : (uint8_t *)0);
        uint8_t  vsrc = (dst & 2) ? 0x02 : 0x01;
        maple_frame_t out = {0};

        if (to_pulsar) {
            if (pulsar_card_handle(f, &out)) {
                out.header = VMU_HDR(out.header, 0x02);
                maple_tx_frame(&tx_ctx, &out);
            }
            // card traffic defers slot 1's flash flush, as the VMU arms below do
            if (cmd == MAPLE_CMD_BLOCK_READ || cmd == MAPLE_CMD_GET_LAST_ERROR) frames_lo = 0;
        } else switch (cmd) {
        case MAPLE_CMD_DEVICE_REQUEST:
            g_maple_dev_req++;
            // capture the port from a main-device request (bit 5, as the original's `<< 0x1a`
            // test); bit 6 alone missed port A and port C, leaving replies addressed to B or D
            if (dst & 0x20) g_maple_port = dst >> 6;
            if (!(dst & 3)) {                           // main device
                out.header = MAPLE_HDR_DEVICE_STATUS_MAIN;   // cmd 5, 28 words (112B devinfo)
                out.payload = g_devinfo_payload;
                maple_tx_frame(&tx_ctx, &out);
                g_maple_devreq_sent++;
                if (!g_txdump_main_len) {               // one-shot wire capture (core0 prints)
                    memcpy(g_txdump_main, g_tx_buf, 117);
                    g_txdump_main_len = 117;
                }
            } else if (vp) {
                // (Timing knowledge, measured 2026-12-12: console batches this probe right
                // behind the main probe — gap ~10-20ms boot / back-to-back in dca3; our
                // disp 5-18us, txdur ~570us. Do NOT printf here: see the rxdump note above.)
                g_last_vmu_devreq_us = time_us_64();  // console sees the VMU: suppress renudge
                out.header = VMU_HDR(MAPLE_HDR_DEVICE_STATUS_VMU, vsrc);  // 0x0500011c, src per slot
                out.payload = vmu_devinfo_body;        // both VMUs share the "Visual Memory" body
                maple_tx_frame(&tx_ctx, &out);
                if (!g_txdump_vmu_len) {                // one-shot wire capture (core0 prints)
                    memcpy(g_txdump_vmu, g_tx_buf, 117);
                    g_txdump_vmu_len = 117;
                }
            } else if (to_rumble) {
                maple_tx_frame(&tx_ctx, /*purupuru devinfo @0x100a2994 TODO*/ &out);
            }
            // unanswered probes show in the hb as devreq received minus sent — no print here
            break;
        case MAPLE_CMD_ALL_STATUS_REQ:
            // Original (case 2 of the dispatch): replies ONLY when addressed to the VMU
            // (dst bit0 + mask bit0); header 0x06000130 has src AP 0x01 = slot 1. The main
            // device does not answer ALL_STATUS. (We previously had this exactly backwards —
            // the console interrogates the VMU with ALL_STATUS and silence drops the port.)
            if (!(dst & 3)) {
                // Controller (main device) all-info: 112B device info + 80B free-device-status
                // version string. The original firmware did NOT answer ALL_STATUS for the main
                // device; real controllers do, and some games need it (MaplePad reference).
                memcpy(s_allstat, g_devinfo_payload, 112);
                memcpy(s_allstat + 112, g_free_device_status, 80);
                out.header = MAPLE_HDR_ALL_STATUS_MAIN;  // 0x06002030, src 0x20
                out.payload = s_allstat;
                maple_tx_frame(&tx_ctx, &out);
            } else if (vp) {
                memcpy(s_allstat, vmu_devinfo_body, 112);
                memset(s_allstat + 112, 0, 80);
                // Memcard-emulator ID handshake: openMenu v1.2+ (Virtual Folder Bundle)
                // reads this ALL_STATUS "free device status" region via vmu_get_allinfo and
                // memcmp()s the first 16 bytes against its device table ("Pico2Maple USBBT",
                // "VM2 by Dreamware", ...) before engaging GameID + VMU LCD art. The original
                // firmware ships the string here; we were zeroing it (bench 2026-12-06).
                // Slot 1 only — gameid frames are only handled on the primary VMU.
                if (vsrc == 0x01)
                    memcpy(s_allstat + 112, "Pico2Maple USBBT", 16);
                out.header = VMU_HDR(MAPLE_HDR_ALL_STATUS, vsrc); out.payload = s_allstat;
                maple_tx_frame(&tx_ctx, &out);
            }
            break;
        case MAPLE_CMD_GET_CONDITION:
            g_maple_get_cond++;
            if (dst & 0x20) {                          // addressed to main device
                if (func == MAPLE_FUNC_CONTROLLER) {
                    out.header = MAPLE_HDR_DATA_COND_CONTROLLER;
                    out.payload = (uint8_t *)&g_dc_controller_cond;
                    maple_tx_frame(&tx_ctx, &out);
                    g_maple_cond_sent++;
                    // Aggregate what the console was actually TOLD since the last heartbeat:
                    // buttons are active-low, so AND accumulates any pressed bit as a 0;
                    // stick extremes catch brief deflections the 2s snapshot misses.
                    g_cond_btn_and &= g_dc_controller_cond.buttons;
                    uint8_t jx = g_dc_controller_cond.joyx, jy = g_dc_controller_cond.joyy;
                    if (jx < g_cond_jx_min) g_cond_jx_min = jx;
                    if (jx > g_cond_jx_max) g_cond_jx_max = jx;
                    if (jy < g_cond_jy_min) g_cond_jy_min = jy;
                    if (jy > g_cond_jy_max) g_cond_jy_max = jy;
                } else if (func == MAPLE_FUNC_MOUSE) {
                    maple_tx_frame(&tx_ctx, /*mouse cond*/ &out);
                    g_dc_mouse_cond.dx = g_dc_mouse_cond.dy = 0x200;
                    g_dc_mouse_cond.wheel = 0x200;
                } else if (func == MAPLE_FUNC_KEYBOARD) {
                    // pull latest kbd report from queue into the condition block (0x100013c0)
                    maple_tx_frame(&tx_ctx, /*kbd cond*/ &out);
                } else
                    goto cond_miss;
            } else if (vp) {
                // Games poll the VMU functions (clock/storage) with GET_CONDITION; unanswered
                // polls make the console drop the whole device. Echo the function with an
                // all-zero condition (MapleSyrup does the same).
                static uint8_t vmu_cond[8];
                memset(vmu_cond, 0, sizeof vmu_cond);
                vmu_cond[3] = (uint8_t)func;
                if (func == MAPLE_FUNC_CLOCK)
                    vmu_cond[4] = 0xff;     // timer buttons are active-low: console reads
                                            // 0xFF000000, all released (as DreamPicoPort)
                out.header = VMU_HDR(MAPLE_HDR_DATA_SHORT_VMU, vsrc);   // 0x08000102 (2 words)
                out.payload = vmu_cond;
                maple_tx_frame(&tx_ctx, &out);
                g_maple_cond_sent++;
            } else {
cond_miss:;
                g_maple_last_miss = ((uint32_t)func << 8) | dst;
                // Unanswered GET_CONDITION — one-shot dump of what the console wanted, so a
                // recv/sent gap in the heartbeat can be attributed to a specific function.
                static uint8_t miss_logged;
                if (miss_logged < 24) {
                    miss_logged++;
                    printf("[cond-miss] dst=%02x func=%08lx len=%u\n",
                           dst, (unsigned long)func, len);
                }
            }
            // Dirty-page flush AFTER the reply, not before: the internal-flash path parks
            // both cores ~60 ms (erase+program), and doing that while the console waited for
            // this very reply made it time out and re-enumerate (GTA3: save -> 32-page flush
            // train -> seconds of bus+BT deafness). Post-reply, a flush costs at most the
            // NEXT poll, and vmu_flush_dirty's flash path now self-paces to 1 page / 250 ms.
            if (frames_lo > 100) {
                vmu_flush_dirty(vmu_buf, frames_lo, 0);
                if (g_dual_vmu) vmu_flush_dirty(vmu_buf2, frames_lo, 0);
            }
            break;
        case MAPLE_CMD_GET_MEDIA_INFO:
            if (vp && func == MAPLE_FUNC_STORAGE) {
                g_maple_minfo_reqs++;
                vmu_media_info_build((void*)vp);
                out.header = VMU_HDR(MAPLE_HDR_DATA_MEDIA_INFO, vsrc);  // 0x08000107 (7 words)
                out.payload = vp + 0x20419;                    // vmu_state_t.media_resp
                maple_tx_frame(&tx_ctx, &out);
            } else if (vp && func == MAPLE_FUNC_LCD) {
                g_maple_lcd_minfo++;
                // func 0x04 + LCD geometry word (48x32 1bpp)  TODO(verify @auStack_33 content)
                static const uint8_t lcd_minfo[8] = { 0,0,0,0x04, 0x00,0x10,0x1f,0x2f };
                out.header = VMU_HDR(MAPLE_HDR_DATA_SHORT_VMU, vsrc);   // 0x08000102 (2 words)
                out.payload = lcd_minfo;
                maple_tx_frame(&tx_ctx, &out);
            } else if (to_rumble && func == MAPLE_FUNC_VIBRATION) {
                maple_tx_frame(&tx_ctx, /*static rumble media info TODO*/ &out);
            }
            break;
        case MAPLE_CMD_BLOCK_READ:
            if (vp && func == MAPLE_FUNC_STORAGE) {
                g_maple_blk_reads++;
                g_maple_last_rspec = *(const uint32_t *)(f + 8);
                if (vmu_block_read((void*)vp, *(const uint32_t *)(f + 8)) == 0) {
                    out.header = VMU_HDR(MAPLE_HDR_DATA_BLOCK_READ, vsrc);  // 0x08000182 (130 words)
                    out.payload = vp + 0x200c0;                // blk_resp_func..data
                } else {
                    g_maple_blk_read_errs++;
                    out.header = VMU_HDR(0xfc000200u, vsrc);   // file error, this slot
                    out.payload = 0;
                }
                maple_tx_frame(&tx_ctx, &out);
                frames_lo = 0;
            } else if (to_rumble && func == MAPLE_FUNC_VIBRATION) {
                if (rumble_get_cond(0, 0)) maple_tx_frame(&tx_ctx, /*err*/ &out);
                maple_tx_frame(&tx_ctx, /*rumble cond*/ &out);
            }
            break;
        case MAPLE_CMD_BLOCK_WRITE:
            if (vp && func == MAPLE_FUNC_STORAGE) {
                g_maple_blk_writes++;
                g_maple_last_wspec = *(const uint32_t *)(f + 8);
                vmu_block_write(vp, *(const uint32_t *)(f + 8), f + 12, len - 2);
                goto ack;
            } else if (vp && func == MAPLE_FUNC_LCD) {
                g_maple_lcd_writes++;
                vmu_lcd_write(vp, *(const uint32_t *)(f + 8), f + 12, len - 2);
                vmu_lcd_render_notify((void*)vp);
                if (vp == vmu_buf) pulsar_lcd_frame(vp + 0x20000);  // vmu_state_t.lcd_fb
                goto ack;
            } else if (to_rumble && func == MAPLE_FUNC_VIBRATION) {
                rumble_set_block(0, 0);
                goto ack;
            }
            break;
        case MAPLE_CMD_GET_LAST_ERROR:                  // write sync
            if (vp && func == MAPLE_FUNC_STORAGE) { frames_lo = 0; goto ack; }
            break;
        case MAPLE_CMD_SET_CONDITION:
            if (vp) {                                   // clock function: buzzer (slot 1 only has it)
                if (vmu_set_condition(vp, f + 8, len)) break;
                goto ack;
            } else if (to_rumble && func == MAPLE_FUNC_VIBRATION) {
                rumble_start(0, 0);
                goto ack;
            }
            break;
        case MAPLE_CMD_GAMEID:                          // OpenMenu/GDEMU GameID (custom)
            if (!to_vmu) break;
            if (vmu_gameid_store(vmu_buf, f + 4, len) != 0)
                goto ack;
            // ack_then_gid: acknowledge, then switch to the per-game VMU bank if gameid mode
            // is on. (Bench 2026-12-06: the success path used to transmit `out` with header
            // still zero — a garbage frame instead of the ACK — so openMenu's GameID
            // handshake died here and it never engaged our VMU.)
            out.header = VMU_HDR(0x07000100u, vsrc);
            out.payload = 0;
            maple_tx_frame(&tx_ctx, &out);
            { static uint8_t gid_logged;
              if (gid_logged < 8) {
                  gid_logged++;
                  const uint8_t *g = vmu_buf + 0x202cd;   // vmu_state_t.gameid (12 chars)
                  printf("[gameid] acked: %.12s\n", (const char *)g);
              } }
            // Original gates the bank switch + settings persist on SD mounted (storage==2);
            // decompile @0x10001c1c case 0x21 (bench 2026-12-06).
            if (g_storage_status == 2) {
                char en = 0;
                if (settings_read_field(8, &en, true) && en) vmu_load_gameid_bank(vmu_buf, 1);
            }
            break;
        ack:
            out.header = VMU_HDR(0x07000100u, vsrc);   // ACK, src matches the addressed slot
            out.payload = 0;
            maple_tx_frame(&tx_ctx, &out);
            break;
        default:
            break;
        }

        // Catch-all trace of ignored frames: anything that fell through the dispatch without
        // a TX (e.g. a BLOCK_WRITE whose func branch didn't match) is otherwise invisible.
        // One-shot budget keeps the UART off the reply-latency path.
        {
            static uint32_t tx_before; static uint8_t unans_logged;
            if (g_maple_tx_count == tx_before && unans_logged < 24) {
                unans_logged++;
                printf("[rx-unanswered] cmd=%02x dst=%02x len=%u func=%08lx\n",
                       cmd, dst, len, (unsigned long)func);
            }
            tx_before = g_maple_tx_count;
        }

        // reset for next frame: clear cmd byte, clear RX FIFO (XOR-alias toggle)
        g_rx_buf[0] = 0;
        hw_xor_bits(&pio0->sm[0].shiftctrl, PIO_SM0_SHIFTCTRL_FJOIN_RX_BITS);
        hw_xor_bits(&pio0->sm[0].shiftctrl, PIO_SM0_SHIFTCTRL_FJOIN_RX_BITS);
    }
}
