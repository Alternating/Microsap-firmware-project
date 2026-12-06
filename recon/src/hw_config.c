// hw_config.c — SD card wiring for no-OS-FatFS-SD. Matches pico2maple's layout:
// microSD on SPI1, SCK=GPIO10, TX(MOSI)=GPIO11, RX(MISO)=GPIO12, CS=GPIO13.
// (Standard and alternate layouts share GPIO10-13; only Maple/CYW/buzzer differ.)
//
// SD_CS_GPIO overrides the chip-select at build time: the bench dev board ("TAP TAP"
// RP2350, onboard microSD) wires CS/D3 to GPIO15 instead — build with -DSD_CS_GPIO=15.
// (On that board GPIO15 idles high through the slot, so the boot-time alternate-layout
// sense still correctly reads "standard".)
#include "hw_config.h"

#ifndef SD_CS_GPIO
#define SD_CS_GPIO 13
#endif

static spi_t spi = {
    .hw_inst   = spi1,
    .sck_gpio  = 10,
    .mosi_gpio = 11,
    .miso_gpio = 12,
    .baud_rate = 12 * 1000 * 1000,
};

static sd_spi_if_t spi_if = {
    .spi    = &spi,
    .ss_gpio = SD_CS_GPIO,
};

static sd_card_t sd_card = {
    .type     = SD_IF_SPI,
    .spi_if_p = &spi_if,
};

size_t sd_get_num(void) { return 1; }

sd_card_t *sd_get_by_num(size_t num) { return (num == 0) ? &sd_card : NULL; }
