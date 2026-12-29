/* Host unit test for Meizu 21 dual Cirrus CS35L43 driver (32-bit BE I2C, reset GPIOs, routing). */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../package/MeizuCs35l43.h"

typedef struct {
    uint32_t reg;
    uint32_t val;
} RegSlot;

typedef struct {
    RegSlot slots[2][64];
    unsigned count[2];
    uint32_t gpio_events[8];
    unsigned gpio_n;
    unsigned delays;
} MockBus;

static int chip_idx(uint8_t addr)
{
    if (addr == MEIZU_CS35L43_ADDR_RCV) return 0;
    if (addr == MEIZU_CS35L43_ADDR_SPK) return 1;
    return -1;
}

static uint32_t mock_get(const MockBus *m, int c, uint32_t reg)
{
    for (unsigned i = 0; i < m->count[c]; ++i)
        if (m->slots[c][i].reg == reg) return m->slots[c][i].val;
    return 0u;
}

static void mock_set(MockBus *m, int c, uint32_t reg, uint32_t val)
{
    for (unsigned i = 0; i < m->count[c]; ++i) {
        if (m->slots[c][i].reg == reg) { m->slots[c][i].val = val; return; }
    }
    assert(m->count[c] < 64u);
    m->slots[c][m->count[c]++] = (RegSlot){reg, val};
}

static int mock_xfer(void *ctx, uint8_t addr, const uint8_t *tx, uint32_t tx_len, uint8_t *rx, uint32_t rx_len)
{
    MockBus *m = (MockBus *)ctx;
    int c = chip_idx(addr);
    if (c < 0 || tx_len < 4u) return -1;
    uint32_t reg = ((uint32_t)tx[0] << 24) | ((uint32_t)tx[1] << 16) | ((uint32_t)tx[2] << 8) | tx[3];
    if (rx && rx_len == 4u) {
        uint32_t v = mock_get(m, c, reg);
        rx[0] = (uint8_t)(v >> 24);
        rx[1] = (uint8_t)(v >> 16);
        rx[2] = (uint8_t)(v >> 8);
        rx[3] = (uint8_t)v;
        return 0;
    }
    if (tx_len == 8u && rx_len == 0u) {
        uint32_t v = ((uint32_t)tx[4] << 24) | ((uint32_t)tx[5] << 16) | ((uint32_t)tx[6] << 8) | tx[7];
        mock_set(m, c, reg, v);
        return 0;
    }
    return -1;
}

static int mock_gpio(void *ctx, uint32_t gpio, bool high)
{
    MockBus *m = (MockBus *)ctx;
    assert(m->gpio_n < 8u);
    m->gpio_events[m->gpio_n++] = (gpio << 1) | (high ? 1u : 0u);
    return 0;
}

static void mock_delay(void *ctx, uint32_t ms)
{
    ((MockBus *)ctx)->delays += ms;
}

int main(void)
{
    MockBus m;
    memset(&m, 0, sizeof(m));
    mock_set(&m, 0, 0x00000000u, MEIZU_CS35L43_CHIP_ID);
    mock_set(&m, 0, 0x00000004u, 0xB2u);
    mock_set(&m, 1, 0x00000000u, MEIZU_CS35L43_CHIP_ID);
    mock_set(&m, 1, 0x00000004u, 0xB2u);
    mock_set(&m, 0, 0x00010014u, 0x01u); /* PLL lock bit */

    MeizuCs35l43Bus bus = {mock_xfer, mock_gpio, mock_delay, &m};
    MeizuCs35l43Ctrl ctrl;
    assert(meizu_cs35l43_init(&ctrl, &bus) == 0);
    assert(ctrl.present_mask == 0x03u);
    assert(m.gpio_n == 4u);
    assert(m.gpio_events[0] == ((175u << 1) | 0u));
    assert(m.gpio_events[1] == ((164u << 1) | 0u));
    assert(m.gpio_events[2] == ((175u << 1) | 1u));
    assert(m.gpio_events[3] == ((164u << 1) | 1u));
    /* Left/Right PCM routing & 1.536 MHz PLL */
    assert((mock_get(&m, 0, 0x4C00u) & 0x3Fu) == 0x08u);
    assert((mock_get(&m, 1, 0x4C00u) & 0x3Fu) == 0x09u);
    assert(((mock_get(&m, 0, 0x2C04u) >> 5) & 0x3Fu) == 0x1Bu);
    assert((mock_get(&m, 0, 0x2C04u) & 0x10u) == 0x10u);
    assert((mock_get(&m, 0, 0x3808u) & 0x7Fu) == 0x40u);

    assert(meizu_cs35l43_set_route(&ctrl, MEIZU_CS35L43_ROUTE_SPEAKER_STEREO) == 0);
    assert(mock_get(&m, 0, 0x2014u) == 1u && (mock_get(&m, 0, 0x2018u) & 1u) == 1u);
    assert(mock_get(&m, 1, 0x2014u) == 1u && (mock_get(&m, 1, 0x2018u) & 1u) == 1u);

    assert(meizu_cs35l43_set_route(&ctrl, MEIZU_CS35L43_ROUTE_RECEIVER) == 0);
    assert(mock_get(&m, 0, 0x2014u) == 1u && (mock_get(&m, 0, 0x2018u) & 1u) == 1u);
    assert(mock_get(&m, 1, 0x2014u) == 0u && (mock_get(&m, 1, 0x2018u) & 1u) == 0u);

    uint32_t e1 = 0, e2 = 0;
    assert(meizu_cs35l43_read_status(&ctrl, 0, &e1, &e2) == 0 && e2 == 0x01u);

    assert(meizu_cs35l43_set_route(&ctrl, MEIZU_CS35L43_ROUTE_OFF) == 0);
    assert(mock_get(&m, 0, 0x2014u) == 0u && mock_get(&m, 1, 0x2014u) == 0u);

    printf("PASS: MeizuCs35l43 dual-amp init, PLL, L/R routing, and standby verified\n");
    return 0;
}
