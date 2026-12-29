/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure-C ICS RT6010 bring-up, efuse trim, and RTP streaming core for Meizu 21. */
#include "MeizuRt6010.h"
#include <string.h>

static int w8(const MeizuRt6010Io *io, uint8_t reg, uint8_t val) {
    return io->write_bulk(io->ctx, reg, &val, 1u);
}

static uint32_t le32(const uint8_t *p, unsigned off) {
    return (uint32_t)p[off] | ((uint32_t)p[off + 1] << 8) |
           ((uint32_t)p[off + 2] << 16) | ((uint32_t)p[off + 3] << 24);
}

static int load_ram(const MeizuRt6010Io *io, unsigned addr, const uint8_t *d, unsigned n) {
    if (addr + n > 0x600u) return -9;
    int e = w8(io, 0x09u, (uint8_t)(addr >> 8));
    if (e) return e;
    e = w8(io, 0x08u, (uint8_t)(addr & 0xffu));
    if (e) return e;
    for (unsigned i = 0; i < n; i += 64u) {
        const unsigned c = (n - i < 64u) ? (n - i) : 64u;
        e = io->write_bulk(io->ctx, 0x0au, d + i, c);
        if (e) return e;
    }
    return 0;
}

int meizu_rt6010_init(const MeizuRt6010Io *io, MeizuRt6010State *st,
                      const uint8_t *oem_cfg, size_t oem_cfg_len) {
    if (!io || !st || !io->read_reg || !io->write_bulk) return -1;
    memset(st, 0, sizeof(*st));

    uint8_t v = 0;
    int e = io->read_reg(io->ctx, 0x00u, &v);
    if (e) return e;
    st->chip_id = v;
    if (v != MEIZU_RT6010_CHIP_ID) return -20;

    if ((e = w8(io, 0x28u, 0x03u)) || (e = w8(io, 0x29u, 0x1fu)) || (e = w8(io, 0x02u, 0x01u)))
        return e;

    /* Read 32-bit factory efuse word and apply trim registers 0x5e..0x60. */
    uint32_t ef = 0;
    for (unsigned i = 0; i < 4u; ++i) {
        if ((e = w8(io, 0x68u, (uint8_t)i)) || (e = w8(io, 0x69u, 0x02u))) return e;
        for (unsigned n = 0; n < 100u; ++n) {
            if (io->delay_us) io->delay_us(io->ctx, 20u);
            if ((e = io->read_reg(io->ctx, 0x69u, &v))) return e;
            if (!(v & 2u)) break;
        }
        if ((e = io->read_reg(io->ctx, 0x67u, &v))) return e;
        ef |= (uint32_t)v << (8u * i);
    }
    st->efuse = ef;
    st->efs = (uint8_t)(ef >> 30);

    if ((e = io->read_reg(io->ctx, 0x5eu, &v))) return e;
    if ((e = w8(io, 0x5eu, (uint8_t)((v & 0x4fu) | ((ef >> 2) & 0x80u) | ((ef >> 4) & 0x10u))))) return e;
    if ((e = w8(io, 0x5fu, (uint8_t)(((ef >> 4) & 0x0fu) | ((ef & 0x0fu) << 4))))) return e;
    if ((e = w8(io, 0x60u, (uint8_t)(((ef >> 10) & 0xffu) ^ 0x80u)))) return e;

    /* Analog / boost setup (verified Meizu 21 RT6010 sequence). */
    static const uint8_t kBase[][2] = {
        {0x51u, 0x03u}, {0x51u, 0x01u}, {0x55u, 0x01u}, {0x56u, 0x05u}, {0x57u, 0x0au},
    };
    for (unsigned i = 0; i < sizeof(kBase) / sizeof(kBase[0]); ++i) {
        if ((e = w8(io, kBase[i][0], kBase[i][1]))) return e;
    }
    if (st->efs == 1u) {
        if ((e = w8(io, 0x2au, 0x0fu)) || (e = w8(io, 0x50u, 0x00u)) || (e = w8(io, 0x58u, 0x50u))) return e;
    } else {
        if ((e = w8(io, 0x2au, 0x0bu)) || (e = w8(io, 0x50u, 0x06u)) || (e = w8(io, 0x58u, 0x58u))) return e;
    }
    if ((e = w8(io, 0x59u, 0x1cu)) || (e = w8(io, 0x5au, 0x2cu)) ||
        (e = w8(io, 0x5bu, 0x03u)) || (e = w8(io, 0x5du, 0x1cu)) || (e = w8(io, 0x07u, 0x08u)))
        return e;

    if (oem_cfg && oem_cfg_len >= MEIZU_RT6010_CONFIG_BYTES && oem_cfg[0] == MEIZU_RT6010_CHIP_ID) {
        if ((e = w8(io, 0x1fu, oem_cfg[0x11])) || (e = w8(io, 0x1eu, oem_cfg[0x10])) ||
            (e = w8(io, 0x1du, oem_cfg[0x15])) || (e = w8(io, 0x1cu, oem_cfg[0x14])) ||
            (e = w8(io, 0x0du, oem_cfg[0x19])) || (e = w8(io, 0x0cu, oem_cfg[0x18])) ||
            (e = w8(io, 0x0fu, oem_cfg[0x1d])) || (e = w8(io, 0x0eu, oem_cfg[0x1c])))
            return e;
        if ((e = io->read_reg(io->ctx, 0x57u, &v))) return e;
        if ((e = w8(io, 0x57u, (uint8_t)((v & 0xf0u) | (oem_cfg[0x28] & 0x0fu))))) return e;
        if ((e = w8(io, 0x20u, oem_cfg[0x24]))) return e;
        const uint32_t f0 = le32(oem_cfg, 0x0cu);
        if ((e = w8(io, 0x2eu, (uint8_t)((f0 >> 8) & 0x3fu))) || (e = w8(io, 0x2du, (uint8_t)(f0 & 0xffu))))
            return e;
        const uint32_t ram_addr = le32(oem_cfg, 0x14u);
        const uint32_t ram_len = le32(oem_cfg, 0x2cu);
        if (ram_len > 0 && 0x30u + ram_len <= oem_cfg_len) {
            if ((e = load_ram(io, ram_addr, oem_cfg + 0x30u, ram_len))) return e;
        }
        st->has_oem_cfg = 1;
    } else {
        /* Safe zero-blob fallback: RTP-only gain 0x60 (~75% max), conservative 6.5 V boost, 170 Hz F0. */
        if ((e = w8(io, 0x20u, 0x60u)) || (e = w8(io, 0x0cu, 0x80u)) || (e = w8(io, 0x0du, 0x00u)))
            return e;
    }

    /* Clear protection flags (read 0x26/0x27, pulse bit 1 of 0x51). */
    if ((e = io->read_reg(io->ctx, 0x26u, &v)) || (e = io->read_reg(io->ctx, 0x27u, &v)) ||
        (e = io->read_reg(io->ctx, 0x51u, &v)) || (e = w8(io, 0x51u, (uint8_t)(v | 2u))) ||
        (e = io->read_reg(io->ctx, 0x51u, &v)) || (e = w8(io, 0x51u, (uint8_t)(v & 0xfdu))))
        return e;

    st->ready = 1;
    return 0;
}

int meizu_rt6010_stop(const MeizuRt6010Io *io) {
    if (!io || !io->write_bulk) return -1;
    return w8(io, 0x12u, 0x00u);
}

int meizu_rt6010_play_rtp(const MeizuRt6010Io *io, const uint8_t *samples, unsigned len,
                          int (*should_stop)(void *), void *stop_ctx) {
    if (!io || !samples || !len) return -1;
    int e;
    if ((e = w8(io, 0x12u, 0x00u)) || (e = w8(io, 0x07u, 0x01u)) || (e = w8(io, 0x11u, 0x02u)))
        return e;

    unsigned first = (len < 0x100u) ? len : 0x100u;
    for (unsigned i = 0; i < first; i += 64u) {
        const unsigned c = (first - i < 64u) ? (first - i) : 64u;
        if ((e = io->write_bulk(io->ctx, 0x0bu, samples + i, c))) return e;
    }
    unsigned off = first;
    if ((e = w8(io, 0x12u, 0x01u))) return e;

    for (unsigned ticks = 0; ticks < 2500u; ++ticks) {
        uint8_t irq = 0;
        if ((e = io->read_reg(io->ctx, 0x05u, &irq))) {
            (void)w8(io, 0x12u, 0x00u);
            return e;
        }
        if (should_stop && should_stop(stop_ctx)) {
            (void)w8(io, 0x12u, 0x00u);
            return 0;
        }
        if (irq & 1u) {
            (void)w8(io, 0x12u, 0x00u);
            return -30;
        }
        if (off < len && (irq & 4u)) {
            const unsigned c = (len - off < 0x100u) ? (len - off) : 0x100u;
            for (unsigned i = 0; i < c; i += 64u) {
                const unsigned k = (c - i < 64u) ? (c - i) : 64u;
                if ((e = io->write_bulk(io->ctx, 0x0bu, samples + off + i, k))) {
                    (void)w8(io, 0x12u, 0x00u);
                    return e;
                }
            }
            off += c;
            continue;
        }
        if (off >= len && (irq & 8u)) break;
        if (io->delay_us) io->delay_us(io->ctx, 1000u);
    }
    (void)w8(io, 0x12u, 0x00u);
    return 0;
}

/* 16-entry signed quarter/full sine table scaled to +-127 for ~170 Hz @ 8 kHz (47 samples/cycle -> step 3). */
static const int8_t kSine32[32] = {
       0,   25,   49,   71,   90,  106,  117,  125,
     127,  125,  117,  106,   90,   71,   49,   25,
       0,  -25,  -49,  -71,  -90, -106, -117, -125,
    -127, -125, -117, -106,  -90,  -71,  -49,  -25
};

unsigned meizu_rt6010_synth_bucket(uint8_t amp_7bit, uint32_t *phase_io, uint8_t *out, unsigned cap) {
    if (!out || !cap) return 0;
    /* One NativeIOA2Actuator bucket = ~7.6875 ms -> ~62 samples @ 8 kHz (~1.3 cycles of 170 Hz LRA). */
    const unsigned count = (cap < 62u) ? cap : 62u;
    uint32_t ph = phase_io ? *phase_io : 0u;
    const int amp = (amp_7bit > 127u) ? 127 : (int)amp_7bit;
    for (unsigned i = 0; i < count; ++i) {
        const unsigned idx = (ph >> 8) & 31u;
        const int s = ((int)kSine32[idx] * amp) / 127;
        out[i] = (uint8_t)(int8_t)s;
        ph += 174u; /* 174 / 256 * (8000 / 32) ~= 170 Hz LRA resonance */
    }
    if (phase_io) *phase_io = ph;
    return count;
}
