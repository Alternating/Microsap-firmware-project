// sdcard.c — SD/FatFs path layer + button helper. Reconstructed from pico2maple flipped-bt;
// draft by local coder, corrected against the decompilation.
#include <string.h>
#include <stdio.h>
#include "pico/stdlib.h"
#include "pico/util/queue.h"
#include "pico/mutex.h"
#include "hardware/gpio.h"
#include "ff.h"
#include "storage.h"
#include "maple/vmu.h"                // sd_write_msg_t

queue_t g_sd_write_queue;
uint8_t g_storage_status;      // 1 = no SD, 2 = SD mounted  (@0x2000fd6b)
volatile uint32_t g_sd_write_fails;   // queued page writes that failed: read by core1's slot-2 switch
static FATFS g_fs;

// FatFs is built without FF_FS_REENTRANT, and after boot both cores reach it: core0 writes
// queued VMU pages and loads settings, core1 reads the settings file on a GameID command.
// Every file-level helper below holds this for the whole open..close.
auto_init_mutex(g_sd_mutex);

// Debounce/press thresholds (values dumped from the binary literal pools).
#define BTN_DEBOUNCE_US   30001u      // 0x7531
#define BTN_SHORT_MAX_US  0x1e8868u   // 2,000,0?? µs ≈ 2.0 s (@0x10003e34)
#define BTN_LONG_HOLD_US  0x2dc6bfu   // ≈ 3.0 s (@0x10003e38)

// from 0x100039d0
// Idempotent since the SD-update feature: sd_update_check() mounts on core0 before core1
// launches, and core1's own call at engine start then becomes a no-op (one queue init, one
// spinlock claim, one mount).
int sd_ensure_dirs(void)
{
    static int s_done;                 // 1 = mounted ok; a failure does NOT latch — the next
    if (s_done) return 0;              // caller retries the mount (boot-time updater call can
    static bool s_hw_init;             // hit a card still powering up on console 5V; core1's
    if (!s_hw_init) {                  // later call must then get a real retry, not the old
        s_hw_init = true;              // latched -1 that left SD dead for the whole session)
        queue_init_with_spinlock(&g_sd_write_queue, 0x1014, 16,
                                 spin_lock_claim_unused(true));
    }
    // Bus conditioning for cranky cards: SD spec wants DAT1/DAT2 (GPIO13/14 on the bench
    // board's slot) and DO/MISO (GPIO12) held high during SPI-mode init; floating they can
    // keep some cards from ever leaving SD mode. Harmless on hardware that doesn't route them.
    gpio_pull_up(12); gpio_pull_up(13); gpio_pull_up(14);
    printf("[sd] pre-init line levels: MISO(12)=%d D1(13)=%d D2(14)=%d CS(%d)\n",
           gpio_get(12), gpio_get(13), gpio_get(14), (int)
#ifdef SD_CS_GPIO
           SD_CS_GPIO
#else
           13
#endif
           );
    FRESULT r = FR_NOT_READY;
    for (int try = 0; try < 6 && r != FR_OK; try++) {   // ~750ms worst case: a card on console
                                                        // 5V can need longer than USB bench power
        if (try) sleep_ms(150);
        r = f_mount(&g_fs, "", 1);
        if (r != FR_OK) printf("[sd] f_mount try %d failed: FRESULT=%d\n", try + 1, r);
    }
    bool ok = r == FR_OK;
    // original accepts FR_OK or FR_EXIST on each mkdir ((res & 0xf7) == 0, FR_EXIST == 8)
    if (ok && ((r = f_mkdir("/Microsap")) & 0xf7) != 0)          { ok = false; printf("[sd] mkdir /Microsap: %d\n", r); }
    if (ok && ((r = f_mkdir("/Microsap/internal")) & 0xf7) != 0) { ok = false; printf("[sd] mkdir internal: %d\n", r); }
    if (ok && ((r = f_mkdir("/Microsap/gameid")) & 0xf7) != 0)   { ok = false; printf("[sd] mkdir gameid: %d\n", r); }
    if (ok && (r = f_chdir("/Microsap")) != FR_OK)               { ok = false; printf("[sd] chdir: %d\n", r); }
    g_storage_status = ok ? 2 : 1;
    s_done = ok ? 1 : 0;               // failure stays retryable
    return ok ? 0 : -1;
}

// from 0x10003a50 — strict-size read; mode 0x13 creates missing files (size check then
// fails and the caller reformats/regenerates).
int sd_read_file(const char *name, void *buf, size_t exact_len)
{
    FIL f;
    mutex_enter_blocking(&g_sd_mutex);
    if (f_open(&f, name, FA_READ | FA_WRITE | FA_OPEN_ALWAYS) != FR_OK) {
        mutex_exit(&g_sd_mutex);
        return -1;
    }
    int rc = -1;
    UINT br = 0;
    if (f_lseek(&f, exact_len) == FR_OK && f_size(&f) == exact_len &&
        f_lseek(&f, 0) == FR_OK &&
        f_read(&f, buf, exact_len, &br) == FR_OK && br == exact_len)
        rc = 0;
    f_close(&f);
    mutex_exit(&g_sd_mutex);
    return rc;
}

// from 0x10003b60 — grow the file to at least offset+len (f_lseek past the end expands it
// in write mode), then write len bytes at offset. Requiring size == len, as reconstructed
// first, refused every partial write: a 4KB VMU page or the 0x400 root block at 0x1FC00
// into a 128KB vmuNN.bin.
int sd_write_file(const char *name, const void *buf, size_t len, uint32_t offset)
{
    // Static, so a handle whose close failed is closed again on the next call: with
    // FF_FS_LOCK, f_close keeps the file's share entry until its sync succeeds, and every
    // reopen would return FR_LOCKED, so the VMU write queue would never drain.
    static FIL f;
    mutex_enter_blocking(&g_sd_mutex);
    if ((f.obj.fs && f_close(&f) != FR_OK) ||
        f_open(&f, name, FA_READ | FA_WRITE | FA_OPEN_ALWAYS) != FR_OK) {
        mutex_exit(&g_sd_mutex);
        return -1;
    }
    int rc = -1;
    UINT bw = 0;
    FSIZE_t end = (FSIZE_t)offset + len;
    if (f_lseek(&f, end) == FR_OK && f_size(&f) >= end &&
        f_lseek(&f, offset) == FR_OK &&
        f_write(&f, buf, len, &bw) == FR_OK && bw == len)
        rc = 0;
    if (f_close(&f) != FR_OK)            // close commits the size and any cached sector
        rc = -1;
    mutex_exit(&g_sd_mutex);
    return rc;
}

// Core0, once per main-loop pass: write one VMU page core1 queued, so BTstack and USB never
// wait on more than one 4KB SD write. The page is peeked, written, and only then removed:
// its dirty bit is already clear, so the queue holds the only copy. A failed write stays
// queued and is retried a second later rather than every pass, so a dead card cannot
// starve core0. Returns 1 if a page was attempted, 0 if there was nothing to do.
int sd_write_queue_service(void)
{
    static sd_write_msg_t m;             // 0x1014 bytes: too big for core0's stack
    static uint64_t retry_at;
    if (g_storage_status != 2 || time_us_64() < retry_at ||
        !queue_try_peek(&g_sd_write_queue, &m))
        return 0;
    int rc = m.gameid_valid
        ? gameid_vmu_write(m.gameid, 0, m.offset, m.data, sizeof m.data)
        : vmu_bank_file_write(m.bank, m.offset, m.data, sizeof m.data);
    if (rc) {
        g_sd_write_fails++;
        printf("[sd] page write failed: bank %u offset 0x%05lx, retrying\n",
               m.bank, (unsigned long)m.offset);
        retry_at = time_us_64() + 1000000;
        return 1;
    }
    queue_try_remove(&g_sd_write_queue, NULL);
    return 1;
}

// from 0x10003abc
int vmu_bank_file_read(uint8_t bank, void *buf)
{
    char p[16];
    snprintf(p, sizeof p, "vmu%02d.bin", bank);
    return sd_read_file(p, buf, 0x20000);
}

// from 0x10003bc8
int vmu_bank_file_write(uint8_t bank, uint32_t offset, const void *buf, size_t len)
{
    char p[16];
    snprintf(p, sizeof p, "vmu%02d.bin", bank);
    return sd_write_file(p, buf, len, offset);
}

static void gameid_trim(const char gameid[12], char out[13])
{
    memcpy(out, gameid, 12);
    out[12] = '\0';
    for (int i = 11; i >= 0 && (out[i] == '\0' || out[i] == ' '); i--)
        out[i] = '\0';
}

// from 0x10003ae0
int gameid_vmu_read(const char gameid[12], uint32_t bank_index, void *buf)
{
    char id[13], dir[24], path[48];
    gameid_trim(gameid, id);
    snprintf(dir, sizeof dir, "gameid/%s", id);
    mutex_enter_blocking(&g_sd_mutex);
    FRESULT mk = f_mkdir(dir);
    mutex_exit(&g_sd_mutex);
    if ((mk & 0xf7) != 0) {
        g_storage_status = 1;
        return -1;
    }
    snprintf(path, sizeof path, "%s/%s-%u.bin", dir, id, (unsigned)bank_index);
    return sd_read_file(path, buf, 0x20000);
}

// from 0x10003bf4
int gameid_vmu_write(const char gameid[12], uint32_t bank_index, uint32_t offset,
                     const void *buf, size_t len)
{
    char id[13], path[48];
    gameid_trim(gameid, id);
    snprintf(path, sizeof path, "gameid/%s/%s-%u.bin", id, id, (unsigned)bank_index);
    return sd_write_file(path, buf, len, offset);
}

// from 0x10003c50 — line reader for the controller-map cfg; strips \r, delivers non-empty
// lines (truncated at maxlen) to cb.  FR_NO_FILE → -2.  sd_read_lines below takes the lock;
// cb runs under it, so it must not call back into this file.
static int read_lines(const char *name, char *linebuf, size_t maxlen,
                      void (*cb)(char *line, void *arg), void *arg)
{
    FIL f;
    FRESULT r = f_open(&f, name, FA_READ);
    if (r == FR_NO_FILE) return -2;
    if (r != FR_OK) return -1;

    size_t len = 0;
    for (;;) {
        char c;
        UINT br;
        if (f_read(&f, &c, 1, &br) != FR_OK) { f_close(&f); return -1; }
        if (br == 0) {                       // EOF
            linebuf[len] = '\0';
            if (len) cb(linebuf, arg);
            f_close(&f);
            return 0;
        }
        if (c == '\r') continue;
        if (c == '\n') {
            linebuf[len] = '\0';
            if (len) cb(linebuf, arg);
            len = 0;
            continue;
        }
        if (len < maxlen) {
            linebuf[len++] = c;
        } else {                             // overflow: drain to newline, deliver truncated
            do {
                if (f_read(&f, &c, 1, &br) != FR_OK) { f_close(&f); return -1; }
            } while (br == 1 && c != '\n');
            linebuf[len] = '\0';
            cb(linebuf, arg);
            len = 0;
            if (br == 0) { f_close(&f); return 0; }
        }
    }
}

int sd_read_lines(const char *name, char *linebuf, size_t maxlen,
                  void (*cb)(char *line, void *arg), void *arg)
{
    mutex_enter_blocking(&g_sd_mutex);
    int rc = read_lines(name, linebuf, maxlen, cb, arg);
    mutex_exit(&g_sd_mutex);
    return rc;
}

// from 0x10003d14
int sd_file_exists(const char *name)
{
    FIL f;
    mutex_enter_blocking(&g_sd_mutex);
    FRESULT r = f_open(&f, name, FA_READ);
    if (r == FR_OK) f_close(&f);
    mutex_exit(&g_sd_mutex);
    if (r == FR_OK) return 0;
    return (r == FR_NO_FILE) ? -2 : -1;
}

// from 0x10003d50 — original also clears the SIO output-enable via the GPIO coprocessor
void button_init(p2m_button_t *b, uint32_t pin)
{
    gpio_init(pin);
    gpio_set_dir(pin, GPIO_IN);
    gpio_set_pulls(pin, true, false);
    b->pin = pin;
    b->state = 0;
    b->long_fired = 0;
    b->last_level = 1;
}

// from 0x10003d78 — returns 0 none, 1 short press (on release), 2 long hold (once)
int button_poll(p2m_button_t *b)
{
    uint32_t level = gpio_get(b->pin);       // active low
    int ev = 0;
    switch (b->state) {
    case 0:
        if (level == 0 && b->last_level != 0) {
            b->state = 1;
            b->t_debounce = time_us_64();
        }
        break;
    case 1:
        if (time_us_64() - b->t_debounce >= BTN_DEBOUNCE_US) {
            if (level == 0) { b->state = 2; b->t_hold = time_us_64(); }
            else b->state = 0;
        }
        break;
    case 2: {
        uint64_t held = time_us_64() - b->t_hold;
        if (level != 0 && !b->long_fired) {
            b->state = 0;
            ev = (held < BTN_SHORT_MAX_US) ? 1 : 0;
        } else if (level != 0) {
            b->state = 0;
            b->long_fired = 0;
        } else if (held > BTN_LONG_HOLD_US && !b->long_fired) {
            b->long_fired = 1;
            ev = 2;
        }
        break;
    }
    }
    b->last_level = (uint8_t)(level != 0);
    return ev;
}

// from 0x10003e3c
int axis_deadzone_scale(int value, float dz_frac, int range)
{
    float r = (float)range;
    float dz = r * dz_frac;
    float v = (float)value;
    if (-dz <= v && v <= dz) return 0;
    v += (value < 1) ? dz : -dz;
    return (int16_t)((v / (r - dz)) * r);
}
