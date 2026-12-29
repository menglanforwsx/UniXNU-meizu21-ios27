/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure-C ICS RT6010 linear resonant actuator driver for Meizu 21 (I2C 0x5f).
 * Supports both stock haptic_config.bin (when supplied in NGPUADD2) and a
 * zero-blob synthesized 170 Hz resonant RTP stream driven by NativeIOA2ActuatorOps. */
#ifndef MEIZU_RT6010_H
#define MEIZU_RT6010_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MEIZU_RT6010_I2C_ADDR     0x5fu
#define MEIZU_RT6010_CHIP_ID      0x6bu
#define MEIZU_RT6010_CONFIG_BYTES 414u
#define MEIZU_RT6010_GPIO_EN      6u
#define MEIZU_RT6010_GPIO_SDA     56u
#define MEIZU_RT6010_GPIO_SCL     57u

typedef struct {
    void *ctx;
    int (*read_reg)(void *ctx, uint8_t reg, uint8_t *val);
    int (*write_bulk)(void *ctx, uint8_t reg, const uint8_t *data, unsigned len);
    void (*delay_us)(void *ctx, unsigned us);
} MeizuRt6010Io;

typedef struct {
    uint8_t chip_id;
    uint32_t efuse;
    uint8_t efs;
    uint8_t ready;
    uint8_t has_oem_cfg;
} MeizuRt6010State;

int meizu_rt6010_init(const MeizuRt6010Io *io, MeizuRt6010State *st,
                      const uint8_t *oem_cfg, size_t oem_cfg_len);
int meizu_rt6010_play_rtp(const MeizuRt6010Io *io, const uint8_t *samples, unsigned len,
                          int (*should_stop)(void *), void *stop_ctx);
int meizu_rt6010_stop(const MeizuRt6010Io *io);

/* Synthesize signed 8-bit RTP samples (~170 Hz carrier) for a 7-bit envelope bucket (0..127).
 * Returns number of bytes written (up to cap). */
unsigned meizu_rt6010_synth_bucket(uint8_t amp_7bit, uint32_t *phase_io, uint8_t *out, unsigned cap);

#ifdef __cplusplus
}
#endif

#endif /* MEIZU_RT6010_H */
