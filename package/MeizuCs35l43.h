/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Minimal pure-C Cirrus Logic CS35L43 dual stereo amplifier driver for Meizu 21 (SM8650).
 * Hardware facts verified against live Meizu 21 DTS + a934734/meizu21-kernel cs35l43.c:
 *   - I2C bus: QUP2 SE2 @ 0x00888000 (GPIO 8/9 func 1)
 *   - 0x40 (RCV, top/earpiece speaker): reset GPIO 175 (active-low), I2S Left (ASPRX1 slot 0)
 *   - 0x41 (SPK, bottom speaker):       reset GPIO 164 (active-low), I2S Right (ASPRX2 slot 1)
 *   - Shared audio bus: SEC_MI2S (48 kHz, 16-bit, 2 ch, BCLK = 1.536 MHz, slave to ADSP)
 *   - Supplies: VA = ldob15 (1.80 V), VP = audio_vsys (always-on); bst-ipk-ma = 4000 (0x40).
 */
#ifndef MEIZU_CS35L43_H
#define MEIZU_CS35L43_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MEIZU_CS35L43_COUNT 2u
#define MEIZU_CS35L43_ADDR_RCV 0x40u
#define MEIZU_CS35L43_ADDR_SPK 0x41u
#define MEIZU_CS35L43_RST_GPIO_RCV 175u
#define MEIZU_CS35L43_RST_GPIO_SPK 164u
#define MEIZU_CS35L43_CHIP_ID 0x00035A43u

enum {
    MEIZU_CS35L43_ROUTE_OFF = 0u,
    MEIZU_CS35L43_ROUTE_SPEAKER_STEREO = 1u,
    MEIZU_CS35L43_ROUTE_RECEIVER = 2u,
};

typedef struct MeizuCs35l43Bus {
    int (*xfer)(void *ctx, uint8_t addr, const uint8_t *tx, uint32_t tx_len, uint8_t *rx, uint32_t rx_len);
    int (*gpio_set)(void *ctx, uint32_t gpio, bool high);
    void (*delay_ms)(void *ctx, uint32_t ms);
    void *ctx;
} MeizuCs35l43Bus;

typedef struct MeizuCs35l43Ctrl {
    MeizuCs35l43Bus bus;
    uint8_t addrs[MEIZU_CS35L43_COUNT];
    uint32_t reset_gpios[MEIZU_CS35L43_COUNT];
    uint32_t devid[MEIZU_CS35L43_COUNT];
    uint32_t revid[MEIZU_CS35L43_COUNT];
    uint8_t present_mask;
    uint32_t active_route;
} MeizuCs35l43Ctrl;

int meizu_cs35l43_reg_write(const MeizuCs35l43Bus *bus, uint8_t addr, uint32_t reg, uint32_t val);
int meizu_cs35l43_reg_read(const MeizuCs35l43Bus *bus, uint8_t addr, uint32_t reg, uint32_t *val);
int meizu_cs35l43_reg_update(const MeizuCs35l43Bus *bus, uint8_t addr, uint32_t reg, uint32_t mask, uint32_t val);

int meizu_cs35l43_init(MeizuCs35l43Ctrl *ctrl, const MeizuCs35l43Bus *bus);
int meizu_cs35l43_set_route(MeizuCs35l43Ctrl *ctrl, uint32_t route);
int meizu_cs35l43_read_status(const MeizuCs35l43Ctrl *ctrl, unsigned idx, uint32_t *eint1, uint32_t *eint2);

#ifdef __cplusplus
}
#endif

#endif /* MEIZU_CS35L43_H */
