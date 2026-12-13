// bp32_platform.c — Bluepad32 platform for pico2maple (Path B, own firmware).
// Converts Bluepad32's uni_controller_t into our normalized p2m_gamepad_t and forwards rumble.
// Built against cluoma's public Bluepad32 fork (Apache-2.0), which already carries his extra
// controller support. Mirrors the original platform callbacks (p2m_bp32_*, 0x100082dc..0x10008b68).
#include <string.h>
#include "uni.h"
#include "hci.h"
#include "pico/time.h"   // time_us_64: undeclared, it was assumed to return int and truncated
#include "bp32_platform.h"
#include "pulsar_link.h"

#ifndef CONFIG_BLUEPAD32_MAX_DEVICES
#define CONFIG_BLUEPAD32_MAX_DEVICES 4
#endif

static p2m_gamepad_t s_gamepad;
static bool          s_connected;
static uni_hid_device_t *s_active;      // the controller we forward rumble to

static void gp_neutral(p2m_gamepad_t *gp)
{
    memset(gp->g, 0, sizeof gp->g);
    gp->g[0x11] = gp->g[0x12] = gp->g[0x13] = gp->g[0x14] = 0x80;
}

// Bluepad32 sticks are signed ~[-512,511]; triggers [0,1023]. Scale to 0..255 (center 0x80).
static inline uint8_t axis_to_u8(int32_t v)
{
    v = (v + 512) >> 2;
    return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
}
static inline uint8_t trig_to_u8(int32_t v)
{
    v >>= 2;
    return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
}

static void gamepad_to_p2m(const uni_gamepad_t *gp, p2m_gamepad_t *out)
{
    gp_neutral(out);
    out->g[0x11] = axis_to_u8(gp->axis_x);
    out->g[0x12] = axis_to_u8(gp->axis_y);
    out->g[0x13] = axis_to_u8(gp->axis_rx);
    out->g[0x14] = axis_to_u8(gp->axis_ry);
    out->g[0x0e] = trig_to_u8(gp->brake);     // L2 -> LT
    out->g[0x0d] = trig_to_u8(gp->throttle);  // R2 -> RT

    if (gp->dpad & DPAD_UP)    out->g[0x9] = 0xff;
    if (gp->dpad & DPAD_DOWN)  out->g[0xa] = 0xff;
    if (gp->dpad & DPAD_LEFT)  out->g[0xb] = 0xff;
    if (gp->dpad & DPAD_RIGHT) out->g[0xc] = 0xff;

    if (gp->buttons & BUTTON_A)          out->g[0x0]  = 0xff;
    if (gp->buttons & BUTTON_B)          out->g[0x1]  = 0xff;
    if (gp->buttons & BUTTON_X)          out->g[0x4]  = 0xff;
    if (gp->buttons & BUTTON_Y)          out->g[0x5]  = 0xff;
    if (gp->buttons & BUTTON_SHOULDER_L) out->g[0x10] = 0xff;  // LB
    if (gp->buttons & BUTTON_SHOULDER_R) out->g[0x0f] = 0xff;  // RB
    if (gp->buttons & BUTTON_TRIGGER_L)  out->g[0x0e] = 0xff;  // digital L2 fallback
    if (gp->buttons & BUTTON_TRIGGER_R)  out->g[0x0d] = 0xff;  // digital R2 fallback

    if (gp->misc_buttons & MISC_BUTTON_START)   out->g[0x07] = 0xff;
    if (gp->misc_buttons & MISC_BUTTON_SELECT)  out->g[P2M_MISC] |= P2M_MISC_SELECT;  // hotkey mod
    if (gp->misc_buttons & MISC_BUTTON_SYSTEM)  out->g[P2M_MISC] |= P2M_MISC_SYSTEM;
    if (gp->misc_buttons & MISC_BUTTON_CAPTURE) out->g[P2M_MISC] |= P2M_MISC_CAPTURE;
}

// --- uni_platform callbacks (match p2m_bp32_* in the original) ---
static void p2m_init(int argc, const char **argv) { (void)argc; (void)argv; gp_neutral(&s_gamepad); }

// Stall/disconnect diagnostics (v1.02 open item). The iv_watchdog below runs in the report
// callback, so during a report stall it is blind; this timer runs in BT context regardless
// and prints the live LE interval while the stream is stale. The HCI listener captures the
// reason code of spontaneous disconnects and every mid-game connection-parameter change.
extern volatile uint32_t g_bp32_reports;
extern volatile uint64_t g_bp32_last_report_us;
static btstack_timer_source_t s_stall_timer;
static btstack_packet_callback_registration_t s_hci_cb;

// Classic-path history: the Xbox pad is a single BR/EDR ACL that parks itself in sniff
// (7.5 ms interval) when input is idle. We used to force it back to active on every entry;
// that caused a mode-change war whose blocking printfs starved core0 (GTA3 bench
// 2026-12-12), and the sniff interval itself is harmless for HID. Count events instead.
volatile uint32_t g_bt_mode_changes;

static void stall_tick(btstack_timer_source_t *ts)
{
    // NOTE(2026-12-12): the exit-sniff sweep is gone — see the MODE_CHANGE handler. On
    // classic HID an idle pad is legitimately silent (report-on-change), so a growing report
    // age is NOT by itself a stall; keep the connection dump but print it rarely.
    if (s_connected) {
        uint32_t age_ms = (uint32_t)((time_us_64() - g_bp32_last_report_us) / 1000);
        static uint64_t s_next_stall_print_us;
        if (age_ms > 500 && time_us_64() >= s_next_stall_print_us) {
            s_next_stall_print_us = time_us_64() + 10000000;
            btstack_linked_list_iterator_t it;
            hci_connections_get_iterator(&it);
            while (btstack_linked_list_iterator_has_next(&it)) {
                hci_connection_t *c = (hci_connection_t *)btstack_linked_list_iterator_next(&it);
                printf("[ble] STALL age=%lums handle=0x%04x type=%d iv=%u*1.25ms\n",
                       (unsigned long)age_ms, c->con_handle,
                       (int)gap_get_connection_type(c->con_handle),
                       gap_le_connection_interval(c->con_handle));
            }
        }
    }
    btstack_run_loop_set_timer(ts, 1000);
    btstack_run_loop_add_timer(ts);
}

static void hci_diag_handler(uint8_t packet_type, uint16_t channel, uint8_t *packet, uint16_t size)
{
    (void)channel; (void)size;
    if (packet_type != HCI_EVENT_PACKET) return;
    switch (hci_event_packet_get_type(packet)) {
    case HCI_EVENT_DISCONNECTION_COMPLETE:
        printf("[bt] DISCONNECT handle=0x%04x reason=0x%02x\n",
               hci_event_disconnection_complete_get_connection_handle(packet),
               hci_event_disconnection_complete_get_reason(packet));
        break;
    case HCI_EVENT_MODE_CHANGE: {
        // status[2] handle[3..4] mode[5] interval[6..7] — 0=active, 2=sniff. The Xbox pad
        // parks itself in sniff (7.5 ms interval) whenever input is idle; that interval is
        // fine for HID, and exiting sniff on every entry started a mode-change war (~70
        // events/s) whose blocking printfs starved core0/btstack (GTA3 bench 2026-12-12).
        // Let the pad sniff; only log, rate-limited, with a running count.
        g_bt_mode_changes++;
        static uint64_t s_next_mc_print_us;
        uint64_t now = time_us_64();
        if (now >= s_next_mc_print_us) {
            s_next_mc_print_us = now + 10000000;
            printf("[bt] MODE_CHANGE #%lu handle=0x%04x mode=%u interval=%u*0.625ms status=0x%02x\n",
                   (unsigned long)g_bt_mode_changes,
                   little_endian_read_16(packet, 3), packet[5],
                   little_endian_read_16(packet, 6), packet[2]);
        }
        break;
    }
    case HCI_EVENT_LE_META:
        if (hci_event_le_meta_get_subevent_code(packet) == HCI_SUBEVENT_LE_CONNECTION_UPDATE_COMPLETE)
            printf("[ble] conn update: status=0x%02x iv=%u*1.25ms latency=%u timeout=%u*10ms\n",
                   hci_subevent_le_connection_update_complete_get_status(packet),
                   hci_subevent_le_connection_update_complete_get_conn_interval(packet),
                   hci_subevent_le_connection_update_complete_get_conn_latency(packet),
                   hci_subevent_le_connection_update_complete_get_supervision_timeout(packet));
        break;
    default: break;
    }
}

static void p2m_on_init_complete(void)
{
    uni_bt_enable_new_connections_unsafe(true);   // accept pairings
    // optional: uni_bt_del_keys_unsafe() to clear old bonds
    // NOTE(bench 2026-12-11): denying sniff here (policy = ROLE_SWITCH only) made BR/EDR
    // Xbox pads fail setup entirely — bluepad32 timed out and dropped the link itself
    // (DISCONNECT reason=0x16, "uni_hid_device_disconnect: Unknown GAP connection type: 0").
    // Xbox classic links RUN in sniff by design, so sniff must stay allowed; the stall hunt
    // continues via the MODE_CHANGE log below (sniff intervals are now visible on serial).
#if defined(P2M_BLE_ONLY) && P2M_BLE_ONLY
    // Option B completion: disabling bluepad32's BR/EDR handling alone still let the pad PAGE us
    // over classic (L2CAP opened -> "could not find device" -> reject -> pad retried classic
    // forever, never falling back to BLE). Refuse incoming classic pages at the link level so a
    // dual-mode pad has no classic path and must advertise/connect BLE.
    gap_connectable_control(0);     // no page scan: refuse incoming BR/EDR connections
    gap_discoverable_control(0);    // no inquiry scan
    printf("[bt] classic page/inquiry scan OFF (BLE-only, option B)\n");
#endif
    s_hci_cb.callback = hci_diag_handler;
    hci_add_event_handler(&s_hci_cb);
    btstack_run_loop_set_timer_handler(&s_stall_timer, stall_tick);
    btstack_run_loop_set_timer(&s_stall_timer, 1000);
    btstack_run_loop_add_timer(&s_stall_timer);
}

static uni_error_t p2m_on_device_discovered(bd_addr_t addr, const char *name,
                                            uint16_t cod, uint8_t rssi)
{
    (void)addr; (void)name; (void)rssi;
    // Accept gamepad/joystick/keyboard Class-of-Device peripherals. The original (0x100082e0)
    // used 0x48 (gamepad 0x08 | keyboard 0x40) which REJECTED joystick-class (0x04) controllers
    // — e.g. the CECHZC2U-type BLE gamepad advertises CoD minor 0x04 (joystick) and was
    // discovered every inquiry but never connected. Add the joystick bit so these pads connect.
    const uint32_t MASK = 0x4c;   // gamepad 0x08 | joystick 0x04 | keyboard 0x40
    return (cod & MASK) ? UNI_ERROR_SUCCESS : UNI_ERROR_IGNORE_DEVICE;
}

static void p2m_on_device_connected(uni_hid_device_t *d) { s_active = d; }

static void p2m_on_device_disconnected(uni_hid_device_t *d)
{
    pulsar_link_detach(d);
    if (d == s_active) { s_active = NULL; s_connected = false; gp_neutral(&s_gamepad); }
    uni_bt_enable_new_connections_unsafe(true);   // resume scanning for reconnects
    printf("[bt] pad disconnected, scanning resumed\n");
}

static uni_error_t p2m_on_device_ready(uni_hid_device_t *d)
{
    s_active = d; s_connected = true;
    // Stop scanning while a pad is connected: the radio otherwise runs discovery nonstop
    // alongside the game traffic (hundreds of advertising reports/min), contending with the
    // connection on the shared CYW43 radio - suspected cause of spontaneous mid-game drops.
    // Re-enabled on disconnect below.
    uni_bt_enable_new_connections_unsafe(false);
    printf("[bt] scanning paused while pad connected\n");
    // BR/EDR lazy-descriptor diagnostic: the intermittent "X/Y and shoulders dead until
    // reconnect" on dual-mode pads is suspected to be a pad going ready without its HID
    // descriptor on the classic path. desc_len=0 here on a bad connection is the proof.
    printf("[bt] ready: %s vid=%04x pid=%04x ctype=%d transport=%s desc_len=%d\n",
           d->name, d->vendor_id, d->product_id, (int)d->controller_type,
           d->hids_cid ? "BLE" : "BR/EDR", (int)d->hid_descriptor_len);
    // Deny sniff per-connection now that setup is complete. The Xbox pad parks itself in
    // sniff right after connect and its report stream then trickles/freezes (buttons lost,
    // bench 2026-12-12). Denying sniff in the DEFAULT policy broke pairing setup
    // (DISCONNECT 0x16), but rewriting this connection's policy post-setup is safe: the
    // controller silently rejects the pad's sniff requests from here on. 0x0001 = role
    // switch only. Also exit any sniff it already entered during setup.
    {
        btstack_linked_list_iterator_t it;
        hci_connections_get_iterator(&it);
        while (btstack_linked_list_iterator_has_next(&it)) {
            hci_connection_t *c = (hci_connection_t *)btstack_linked_list_iterator_next(&it);
            if (gap_get_connection_type(c->con_handle) == GAP_CONNECTION_ACL) {
                hci_send_cmd(&hci_write_link_policy_settings, c->con_handle, 0x0001);
                gap_sniff_mode_exit(c->con_handle);
                // Cap sniff subrating too: the pad can enter sniff during setup (before the
                // policy write lands) and then subrate the 7.5ms base interval up to seconds
                // — reports then arrive in ~3s bursts (menu latency, bench 2026-12-13).
                // 16 slots = 10ms keeps even a sniffed link responsive.
                gap_sniff_subrating_configure(c->con_handle, 16, 16, 16);
                printf("[bt] sniff denied on handle 0x%04x (link policy -> role switch only)\n",
                       c->con_handle);
            }
        }
    }
    // BENCH 2026-12-06: Pulsar GATT discovery temporarily disabled for the latency hunt —
    // its service query times out after 30 s on Xbox BLE pads (ATT 0x7f) and a pending GATT
    // transaction can throttle HID notifications. Re-enable once discovery is made fast-fail.
    // pulsar_link_attach(d);
    return UNI_ERROR_SUCCESS;
}

// latency telemetry: report count + timestamp of the freshest pad data (read by the heartbeat)
volatile uint32_t g_bp32_reports;
volatile uint64_t g_bp32_last_report_us;

// Fast-interval watchdog, driven from the report callback (guaranteed execution in BT
// context; btstack's LE-meta/GAP connection events never reach app handlers on this stack,
// so event-based pinning was invisible). Once a second: read the live connection interval
// and re-pin 7.5-15 ms if a resume/renegotiation dragged it slower.
static void iv_watchdog(uni_hid_device_t *d)
{
    (void)d;    // device-struct handles proved stale; walk btstack's own connection list
    static uint64_t next_us;
    uint64_t now = time_us_64();
    if (now < next_us) return;
    next_us = now + 1000000;
    btstack_linked_list_iterator_t it;
    hci_connections_get_iterator(&it);
    while (btstack_linked_list_iterator_has_next(&it)) {
        hci_connection_t *c = (hci_connection_t *)btstack_linked_list_iterator_next(&it);
        uint16_t iv = gap_le_connection_interval(c->con_handle);
        if (iv == 0) {                              // not LE: a classic (BR/EDR) link.
            // The Xbox pad connects classic while bluepad32 labels it BLE, so the one-shot
            // sniff exit at ready can race the pad re-entering sniff; parked + subrated it
            // delivers reports in ~3s bursts. Re-kick it from here (1 Hz gate above) until
            // the link-policy write makes active mode stick.
            if (c->connection_mode != ACL_CONNECTION_MODE_ACTIVE)
                gap_sniff_mode_exit(c->con_handle);
            continue;
        }
        static uint16_t last_iv;
        if (iv != last_iv) { last_iv = iv; printf("[ble] interval now %u*1.25ms (handle 0x%04x)\n", iv, c->con_handle); }
        if (iv > 12) {
            uint8_t st = gap_update_connection_parameters(c->con_handle, 6, 12, 0, 200);
            printf("[ble] re-pin fast interval -> 0x%02x\n", st);
        }
    }
}

static void p2m_on_controller_data(uni_hid_device_t *d, uni_controller_t *ctl)
{
    g_bp32_reports++;
    g_bp32_last_report_us = time_us_64();
    if (d->hids_cid) iv_watchdog(d);     // BLE pads only
    s_active = d;
    switch (ctl->klass) {
    case UNI_CONTROLLER_CLASS_GAMEPAD:
        gamepad_to_p2m(&ctl->gamepad, &s_gamepad);
        s_connected = true;
        break;
    case UNI_CONTROLLER_CLASS_KEYBOARD:
    case UNI_CONTROLLER_CLASS_MOUSE:
        // TODO: route BT keyboard/mouse into the same kbd/mouse paths as USB.
        break;
    default: break;
    }
}

static const uni_property_t *p2m_get_property(uni_property_idx_t idx) { (void)idx; return NULL; }

static void p2m_on_oob_event(uni_platform_oob_event_t event, void *data)
{
    (void)event; (void)data;   // system (PS/Home) button long-press etc. — unused here
}

static struct uni_platform s_platform = {
    .name                   = "BP32 Pico2Maple Platform",
    .init                   = p2m_init,
    .on_init_complete       = p2m_on_init_complete,
    .on_device_discovered   = p2m_on_device_discovered,
    .on_device_connected    = p2m_on_device_connected,
    .on_device_disconnected = p2m_on_device_disconnected,
    .on_device_ready        = p2m_on_device_ready,
    .on_controller_data     = p2m_on_controller_data,
    .get_property           = p2m_get_property,
    .on_oob_event           = p2m_on_oob_event,
};

void bp32_platform_register(void) { uni_platform_set_custom(&s_platform); }

// NOTE(2026-12-12): the 400ms stale-input neutralize is GONE. Classic HID is report-on-
// change: a HELD button sends exactly one report, so any silence timeout re-releases held
// inputs (bench: menu scrolling went on/off/on/off). The guard existed for sniff-era silent
// link freezes; with sniff denied a live link either flows or disconnects, and
// p2m_on_device_disconnected() already neutralizes on disconnect (supervision timeout a few
// seconds after a pad powers off mid-game — acceptable).
const p2m_gamepad_t *bp32_get_gamepad(void)
{
    if (!s_connected) return NULL;
    return &s_gamepad;
}
bool bp32_pad_connected(void) { return s_connected; }

void bp32_set_rumble(uint8_t strength, uint16_t duration_ms)
{
    if (s_active && s_active->report_parser.play_dual_rumble)
        s_active->report_parser.play_dual_rumble(s_active, 0 /*delay*/, duration_ms,
                                                  strength, strength);
}
