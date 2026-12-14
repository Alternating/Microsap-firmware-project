// sd_update.c — SD-card firmware update, boot-time, core0-only.
//
// Flow (runs from main() BEFORE core1/BT launch, so no core-parking or XIP contention):
//   1. Mount SD (sd_ensure_dirs, idempotent) and look for /Microsap/firmware.uf2.
//   2. Validate + stage: parse UF2 blocks (magic, RP2350-arm-s family, 256B payloads,
//      contiguous from flash 0, confined to the app region) and program the payloads into a
//      STAGING region in upper flash, CRC32 as we go. Any violation -> rename to
//      firmware.bad, log, and boot the current firmware untouched.
//   3. Verify the staged bytes (re-read via XIP against the stream CRC).
//   4. Rename firmware.uf2 -> firmware.flashed BEFORE applying: a power cut mid-apply can
//      never boot-loop because the trigger file is already gone.
//   5. Apply from RAM: per 4KB sector, copy staging->RAM buffer (XIP read), then
//      erase+program the app sector. Staging decouples "read the card" from "overwrite the
//      code that reads the card" — the SD/FatFS driver lives in the region being erased, so
//      SD->app directly is impossible. The SDK flash functions already execute from RAM.
//   6. Watchdog reset into the new firmware. It finds no firmware.uf2 and boots normally.
//
// Flash map (4MB part): app 0x000000..0xB9000 (INTERNAL_BANKS_FLASH_OFF), VMU banks 0..10
// end at 0x219000, STAGING at 0x300000..0x3B9000 max, settings/custom-map at 0x3FC000.
#include <string.h>
#include <stdio.h>
#include "pico/stdlib.h"
#include "hardware/flash.h"
#include "hardware/sync.h"
#include "hardware/structs/watchdog.h"
#include "hardware/structs/psm.h"
#include "ff.h"
#include "storage.h"

#define UF2_MAGIC0              0x0A324655u
#define UF2_MAGIC1              0x9E5D5157u
#define UF2_MAGIC_END           0x0AB16F30u
#define UF2_FAMILY_RP2350_ARM_S 0xE48BFF59u   // other families (e.g. 0xE48BFF57 absolute
                                              // end-marker block in SDK UF2s) are skipped

#define APP_MAX_SIZE  0xB9000u                // must stay below the VMU banks
#define STAGING_OFF   0x300000u               // flash offset of the staging region

#define UPDATE_FILE   "/Microsap/firmware.uf2"
#define FLASHED_FILE  "/Microsap/firmware.flashed"
#define BAD_FILE      "/Microsap/firmware.bad"
#define LOG_FILE      "/Microsap/update.log"

extern void oled_init(bool rotated);          // oled.c (normally run by core1; safe here on
extern void oled_show_updating(void);         // core0 pre-launch, core1 re-inits later)
extern void oled_show_update_progress(unsigned done, unsigned total);
extern void oled_service(void);

// Bitwise CRC32 (IEEE, reflected). ~200ms for a full image at boot — fine, and no table.
static uint32_t crc32_update(uint32_t crc, const uint8_t *p, size_t n)
{
    while (n--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return crc;
}

static void update_log(const char *line)
{
    FIL lf;
    if (f_open(&lf, LOG_FILE, FA_WRITE | FA_OPEN_APPEND) != FR_OK) return;
    f_printf(&lf, "%s\n", line);
    f_close(&lf);
}

// Stage one 256-byte UF2 payload at app offset `off` (payload buffer is in RAM, as
// flash_range_program requires). Erases each 4KB staging sector on first touch; blocks are
// contiguous ascending, so "first touch" is simply off % 4096 == 0.
static void stage_payload(uint32_t off, const uint8_t *payload)
{
    uint32_t ints = save_and_disable_interrupts();
    if ((off & 0xFFFu) == 0)
        flash_range_erase(STAGING_OFF + off, 4096);
    flash_range_program(STAGING_OFF + off, payload, 256);
    restore_interrupts(ints);
}

// Copy the staged image over the app region and reset. Everything this touches executes
// from RAM: this function (__not_in_flash_func), the SDK flash calls (RAM-resident by
// design), a hand-rolled word copy (no memcpy — it may live in flash), and a raw watchdog
// register write for the reset. XIP reads of the staging region happen BETWEEN flash ops,
// when the flash is back in execute/read mode.
// no_inline is load-bearing: plain __not_in_flash_func got INLINED into flash-resident
// sd_update_check, so the "RAM" loop ran from XIP and erased its own code at the 0x4000
// sector (hung both test devices mid-apply, bench UART went silent right after APPLYING).
static void __no_inline_not_in_flash_func(apply_and_reboot)(uint32_t size)
{
    static uint32_t sector[4096 / 4];          // .bss: RAM-resident bounce buffer
    save_and_disable_interrupts();             // never restored: we reset at the end
    for (uint32_t off = 0; off < size; off += 4096) {
        const volatile uint32_t *src = (const volatile uint32_t *)(XIP_BASE + STAGING_OFF + off);
        for (uint32_t i = 0; i < 4096 / 4; i++) sector[i] = src[i];
        flash_range_erase(off, 4096);
        flash_range_program(off, (const uint8_t *)sector, 4096);
    }
    // WDSEL selects which power domains a watchdog reset actually resets; its reset value is
    // 0, so a bare TRIGGER resets NOTHING (v1.02 field bug: update applied, then hung white
    // forever). Mirror the SDK's watchdog_reboot(): everything except ROSC/XOSC.
    psm_hw->wdsel = PSM_WDSEL_BITS & ~(PSM_WDSEL_ROSC_BITS | PSM_WDSEL_XOSC_BITS);
    watchdog_hw->ctrl = WATCHDOG_CTRL_TRIGGER_BITS;   // immediate reset, plain register write
    while (true) { __asm volatile("nop"); }
}

void sd_update_check(void)
{
    if (sd_ensure_dirs() != 0) return;         // no card: normal boot
    FIL f;
    if (f_open(&f, UPDATE_FILE, FA_READ) != FR_OK) return;   // no update file: normal boot

    printf("[update] %s found (%lu bytes) — validating\n", UPDATE_FILE, (unsigned long)f_size(&f));
    oled_init(true);                           // show "something is happening": full-lit panel
    oled_show_updating();                      // (no font in this firmware; white screen is
    for (int i = 0; i < 15; i++) {             //  unambiguous + update.log carries the detail)
        oled_service();
        sleep_ms(10);
    }

    uint8_t blk[512];
    uint32_t seen = 0, declared = 0, crc = 0xFFFFFFFFu;
    const char *err = NULL;

    for (;;) {
        UINT rd = 0;
        if (f_read(&f, blk, 512, &rd) != FR_OK) { err = "SD read error"; break; }
        if (rd == 0) break;                    // clean EOF
        if (rd != 512) { err = "truncated UF2 block"; break; }

        uint32_t m0, m1, addr, psz, nblk, fam, mend;
        memcpy(&m0,   blk + 0,   4);
        memcpy(&m1,   blk + 4,   4);
        memcpy(&addr, blk + 12,  4);
        memcpy(&psz,  blk + 16,  4);
        memcpy(&nblk, blk + 24,  4);
        memcpy(&fam,  blk + 28,  4);
        memcpy(&mend, blk + 508, 4);
        if (m0 != UF2_MAGIC0 || m1 != UF2_MAGIC1 || mend != UF2_MAGIC_END) { err = "bad UF2 magic"; break; }
        if (fam != UF2_FAMILY_RP2350_ARM_S) continue;        // skip marker/other-family blocks
        if (psz != 256)                     { err = "payload size != 256"; break; }
        if (addr != XIP_BASE + seen * 256u) { err = "non-contiguous image"; break; }
        if ((seen + 1) * 256u > APP_MAX_SIZE) { err = "image exceeds app region"; break; }

        declared = nblk;
        stage_payload(seen * 256u, blk + 32);
        crc = crc32_update(crc, blk + 32, 256);
        seen++;
        if (declared && (seen & 63) == 0) {    // progress bar every 16KB staged (~12ms frame
            oled_show_update_progress(seen, declared);   //  on the wire; kicks are coalesced)
            oled_service();
        }
    }
    f_close(&f);

    if (!err && seen == 0)        err = "no RP2350-arm-s blocks";
    if (!err && seen != declared) err = "block count mismatch";
    if (!err) {                                // verify what actually landed in staging flash
        uint32_t crc2 = crc32_update(0xFFFFFFFFu,
                                     (const uint8_t *)(XIP_BASE + STAGING_OFF), seen * 256u);
        if (crc2 != crc) err = "staging flash verify failed";
    }

    char line[96];
    if (err) {
        printf("[update] REJECTED: %s (blocks=%lu)\n", err, (unsigned long)seen);
        f_unlink(BAD_FILE);
        f_rename(UPDATE_FILE, BAD_FILE);       // corrupt file won't be retried every boot
        snprintf(line, sizeof line, "REJECTED: %s (blocks=%lu) -> firmware.bad", err, (unsigned long)seen);
        update_log(line);
        return;                                // current firmware boots untouched
    }

    // Rename FIRST: once the trigger file is gone, even a power cut during apply cannot
    // create an update loop (worst case: recover via BOOTSEL, which lives in ROM).
    f_unlink(FLASHED_FILE);
    if (f_rename(UPDATE_FILE, FLASHED_FILE) != FR_OK) {
        printf("[update] cannot rename trigger file; NOT applying\n");
        update_log("ERROR: rename failed; update not applied");
        return;
    }
    uint32_t size = (seen * 256u + 4095u) & ~4095u;          // whole sectors; cap is 4K-aligned
    snprintf(line, sizeof line, "APPLYING: %lu blocks (%lu bytes) crc=%08lx",
             (unsigned long)seen, (unsigned long)(seen * 256u), (unsigned long)~crc);
    update_log(line);
    printf("[update] %s\n", line);
    oled_show_update_progress(1, 1);           // full bar = staging done, applying now
    for (int i = 0; i < 15; i++) {             // let the frame reach the panel before IRQs go
        oled_service();                        // off for good in apply_and_reboot
        sleep_ms(10);
    }

    apply_and_reboot(size);                    // does not return
}
