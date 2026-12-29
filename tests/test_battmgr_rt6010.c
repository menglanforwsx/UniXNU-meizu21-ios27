/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host C unit tests for MeizuBattmgr and MeizuRt6010. */
#include "../package/MeizuBattmgr.h"
#include "../package/MeizuRt6010.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void test_battmgr(void) {
    MeizuBattmgr b;
    meizu_battmgr_init(&b);
    uint8_t sub[MEIZU_BM_SUB_BYTES];
    assert(meizu_battmgr_subscribe(sub) == 28u);
    assert(get32(sub) == MEIZU_BM_OWNER && get32(sub + 4) == 2u && get32(sub + 8) == 4u);

    assert(meizu_battmgr_begin(&b) == 1);
    assert(meizu_battmgr_begin(&b) == 0); /* refuses concurrent cycle */

    const int32_t vals[MeizuBmFields] = {
        7950, 1, 1, 1, 4227000, 315, -1800000, 3800000, 4700000, 4800000, 12
    };
    for (unsigned i = 0; i < MeizuBmFields; ++i) {
        uint8_t req[24], rsp[24];
        assert(meizu_battmgr_request(&b, req) == 24u);
        memcpy(rsp, req, 12);
        put32(rsp + 12, get32(req + 16)); /* property */
        put32(rsp + 16, (uint32_t)vals[i]);
        put32(rsp + 20, 0u);
        int r = meizu_battmgr_receive(&b, rsp, 24u, 1000u + i);
        assert(r == (i + 1u == MeizuBmFields ? MeizuBmCycleDone : MeizuBmAnswer));
    }

    MeizuBatterySnapshot snap;
    assert(meizu_battmgr_snapshot(&b, 2000u, &snap) == 1);
    assert(snap.present == 1 && snap.external == 1 && snap.charging == 1);
    assert(snap.percent == 80); /* 7950 -> rounded 80% */
    assert(snap.voltage_mv == 4227);
    assert(snap.temp_centi_c == 3150);
    assert(snap.current_ma == 1800); /* charging sign normalized positive */
    assert(snap.raw_mah == 3800 && snap.full_mah == 4700 && snap.design_mah == 4800);
    assert(snap.cycles == 12 && snap.max_cap_pct == 98);
    assert(meizu_battmgr_snapshot(&b, 1000u + MEIZU_BM_FRESH_MS + 1u, &snap) == 0);
}

typedef struct {
    uint8_t regs[256];
    uint8_t fifo[2048];
    unsigned fifo_len;
    unsigned irq_polls;
} MockRt6010;

static int mock_rd(void *ctx, uint8_t reg, uint8_t *v) {
    MockRt6010 *m = (MockRt6010 *)ctx;
    if (reg == 0x67u) { *v = 0x55u; return 0; }
    if (reg == 0x69u) { *v = 0x00u; return 0; }
    if (reg == 0x05u) {
        m->irq_polls++;
        *v = (m->irq_polls == 1u) ? 0x04u : 0x08u; /* fifo low -> done */
        return 0;
    }
    *v = m->regs[reg];
    return 0;
}

static int mock_wb(void *ctx, uint8_t reg, const uint8_t *d, unsigned n) {
    MockRt6010 *m = (MockRt6010 *)ctx;
    if (reg == 0x0bu) {
        assert(m->fifo_len + n <= sizeof(m->fifo));
        memcpy(m->fifo + m->fifo_len, d, n);
        m->fifo_len += n;
    } else {
        m->regs[reg] = d[n - 1u];
    }
    return 0;
}

static void test_rt6010(void) {
    MockRt6010 m;
    memset(&m, 0, sizeof(m));
    m.regs[0x00] = MEIZU_RT6010_CHIP_ID;
    const MeizuRt6010Io io = {&m, mock_rd, mock_wb, NULL};
    MeizuRt6010State st;
    assert(meizu_rt6010_init(&io, &st, NULL, 0) == 0);
    assert(st.ready == 1 && st.chip_id == 0x6bu && st.efuse == 0x55555555u && st.efs == 1u);
    assert(m.regs[0x2a] == 0x0fu && m.regs[0x58] == 0x50u && m.regs[0x20] == 0x60u);

    uint8_t buf[300];
    uint32_t ph = 0;
    unsigned n = 0;
    for (unsigned k = 0; k < 4u; ++k) n += meizu_rt6010_synth_bucket(100u, &ph, buf + n, sizeof(buf) - n);
    assert(n == 248u);
    assert(meizu_rt6010_play_rtp(&io, buf, n, NULL, NULL) == 0);
    assert(m.fifo_len == n);
    assert(m.regs[0x12] == 0x00u);
}

int main(void) {
    test_battmgr();
    test_rt6010();
    puts("PASS: MeizuBattmgr + MeizuRt6010 host unit tests");
    return 0;
}
