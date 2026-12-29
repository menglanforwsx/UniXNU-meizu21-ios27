/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "MeizuCs35l43.h"

/* Register offsets from a934734/meizu21-kernel cs35l43.h (32-bit big-endian I2C). */
#define REG_DEVID               0x00000000u
#define REG_REVID               0x00000004u
#define REG_TEST_KEY_CTRL       0x00000040u
#define REG_GLOBAL_ENABLES      0x00002014u
#define REG_BLOCK_ENABLES       0x00002018u
#define REG_TST_OSC             0x00002084u
#define REG_REFCLK_INPUT        0x00002C04u
#define REG_GLOBAL_SAMPLE_RATE  0x00002C0Cu
#define REG_FS_MON_0            0x00002D10u
#define REG_BST_IPK_CTL         0x00003808u
#define REG_BST_RSVD_1          0x00003850u
#define REG_ASP_ENABLES1        0x00004800u
#define REG_ASP_CONTROL2        0x00004808u
#define REG_ASP_CONTROL3        0x0000480Cu
#define REG_ASP_FRAME_CONTROL5  0x00004820u
#define REG_ASP_DATA_CONTROL5   0x00004840u
#define REG_DACPCM1_INPUT       0x00004C00u
#define REG_AMP_CTRL            0x00006000u
#define REG_AMP_GAIN            0x00006C04u
#define REG_TST_DAC_MSM_CONFIG  0x00007404u
#define REG_IRQ1_EINT_1         0x00010010u
#define REG_IRQ1_EINT_2         0x00010014u
#define REG_IRQ1_MASK_1         0x00010110u
#define REG_IRQ1_MASK_2         0x00010114u

#define PLL_OPEN_LOOP_MASK      0x00000800u
#define PLL_REFCLK_FREQ_MASK    0x000007E0u
#define PLL_REFCLK_FREQ_SHIFT   5u
#define PLL_REFCLK_EN_MASK      0x00000010u
#define PLL_REFCLK_SEL_MASK     0x00000007u
#define PLL_FREQ_1536KHZ        0x1Bu   /* 48 kHz * 16 bit * 2 ch BCLK */

#define BLOCK_AMP_EN_MASK       0x00000001u
#define BLOCK_BST_EN_AUTO       (2u << 4)

#define INPUT_SRC_ASPRX1        0x08u   /* Left channel (slot 0) -> 0x40 RCV */
#define INPUT_SRC_ASPRX2        0x09u   /* Right channel (slot 1) -> 0x41 SPK */

/* Moderate safe analog gains (zero-crossing enabled) when running without Halo DSP protection:
 * 10 => ~15 dB for speaker stereo, 6 => ~13 dB for handset earpiece.
 * shortcut: fixed safe analog gain without Halo DSP calibration, upgrade if firmware tuning is ported. */
#define GAIN_SPEAKER_VAL        (0x00000400u | (10u << 5))
#define GAIN_RECEIVER_VAL       (0x00000400u | (6u << 5))

static void put_be32(uint8_t *dst, uint32_t v)
{
    dst[0] = (uint8_t)(v >> 24);
    dst[1] = (uint8_t)(v >> 16);
    dst[2] = (uint8_t)(v >> 8);
    dst[3] = (uint8_t)v;
}

static uint32_t get_be32(const uint8_t *src)
{
    return ((uint32_t)src[0] << 24) | ((uint32_t)src[1] << 16) |
           ((uint32_t)src[2] << 8) | (uint32_t)src[3];
}

int meizu_cs35l43_reg_write(const MeizuCs35l43Bus *bus, uint8_t addr, uint32_t reg, uint32_t val)
{
    uint8_t tx[8];
    if (!bus || !bus->xfer) return -1;
    put_be32(tx, reg);
    put_be32(tx + 4, val);
    return bus->xfer(bus->ctx, addr, tx, sizeof(tx), 0, 0);
}

int meizu_cs35l43_reg_read(const MeizuCs35l43Bus *bus, uint8_t addr, uint32_t reg, uint32_t *val)
{
    uint8_t tx[4], rx[4] = {0, 0, 0, 0};
    if (!bus || !bus->xfer || !val) return -1;
    put_be32(tx, reg);
    int rc = bus->xfer(bus->ctx, addr, tx, sizeof(tx), rx, sizeof(rx));
    if (rc == 0) *val = get_be32(rx);
    return rc;
}

int meizu_cs35l43_reg_update(const MeizuCs35l43Bus *bus, uint8_t addr, uint32_t reg, uint32_t mask, uint32_t val)
{
    uint32_t cur = 0;
    int rc = meizu_cs35l43_reg_read(bus, addr, reg, &cur);
    if (rc != 0) return rc;
    uint32_t next = (cur & ~mask) | (val & mask);
    if (next == cur) return 0;
    return meizu_cs35l43_reg_write(bus, addr, reg, next);
}

static int apply_osc_patch(const MeizuCs35l43Bus *bus, uint8_t addr, uint32_t osc_val)
{
    if (meizu_cs35l43_reg_write(bus, addr, REG_TEST_KEY_CTRL, 0x00000055u) != 0) return -1;
    if (meizu_cs35l43_reg_write(bus, addr, REG_TEST_KEY_CTRL, 0x000000AAu) != 0) return -1;
    if (meizu_cs35l43_reg_write(bus, addr, REG_TST_OSC, osc_val) != 0) return -1;
    if (meizu_cs35l43_reg_write(bus, addr, REG_TEST_KEY_CTRL, 0x000000CCu) != 0) return -1;
    return meizu_cs35l43_reg_write(bus, addr, REG_TEST_KEY_CTRL, 0x00000033u);
}

static int configure_one(const MeizuCs35l43Bus *bus, uint8_t addr, unsigned idx)
{
    /* Meizu 21 kernel cs35l43_errata_patch[] */
    if (meizu_cs35l43_reg_write(bus, addr, REG_TST_DAC_MSM_CONFIG, 0x11330000u) != 0) return -1;
    if (meizu_cs35l43_reg_write(bus, addr, REG_BST_RSVD_1, 0x50000802u) != 0) return -1;

    /* Mask interrupts cleanly; we poll status on demand. */
    (void)meizu_cs35l43_reg_write(bus, addr, REG_IRQ1_MASK_1, 0xFFFFFFFFu);
    (void)meizu_cs35l43_reg_write(bus, addr, REG_IRQ1_MASK_2, 0xFFFFFFFFu);

    /* DTS: cirrus,bst-ipk-ma = 4000 -> ((4000-1600)/50)+0x10 = 0x40; asp-sdout-hiz = 3. */
    if (meizu_cs35l43_reg_update(bus, addr, REG_BST_IPK_CTL, 0x7Fu, 0x40u) != 0) return -1;
    if (meizu_cs35l43_reg_update(bus, addr, REG_ASP_CONTROL3, 0x03u, 0x03u) != 0) return -1;

    /* 48 kHz global rate + PLL locked to BCLK = 1.536 MHz (cs35l43_pll_config sequence). */
    if (meizu_cs35l43_reg_update(bus, addr, REG_GLOBAL_SAMPLE_RATE, 0x1Fu, 0x03u) != 0) return -1;
    if (meizu_cs35l43_reg_update(bus, addr, REG_REFCLK_INPUT, PLL_OPEN_LOOP_MASK, PLL_OPEN_LOOP_MASK) != 0) return -1;
    if (meizu_cs35l43_reg_update(bus, addr, REG_REFCLK_INPUT, PLL_REFCLK_FREQ_MASK,
                                 PLL_FREQ_1536KHZ << PLL_REFCLK_FREQ_SHIFT) != 0) return -1;
    if (meizu_cs35l43_reg_update(bus, addr, REG_REFCLK_INPUT, PLL_REFCLK_EN_MASK, 0u) != 0) return -1;
    if (meizu_cs35l43_reg_update(bus, addr, REG_REFCLK_INPUT, PLL_REFCLK_SEL_MASK, 0u) != 0) return -1;
    if (meizu_cs35l43_reg_update(bus, addr, REG_REFCLK_INPUT, PLL_OPEN_LOOP_MASK, 0u) != 0) return -1;
    if (meizu_cs35l43_reg_update(bus, addr, REG_REFCLK_INPUT, PLL_REFCLK_EN_MASK, PLL_REFCLK_EN_MASK) != 0) return -1;
    /* cs35l43_fs_mon entry for 1536000 Hz: fs1=71, fs2=115. */
    if (meizu_cs35l43_reg_write(bus, addr, REG_FS_MON_0, 71u | (115u << 12)) != 0) return -1;

    /* ASP: I2S slave (fmt=2), 16-bit slot/word width, ASPRX1=slot 0, ASPRX2=slot 1. */
    if (meizu_cs35l43_reg_write(bus, addr, REG_ASP_CONTROL2,
                                (16u << 24) | (16u << 16) | (2u << 8)) != 0) return -1;
    if (meizu_cs35l43_reg_update(bus, addr, REG_ASP_DATA_CONTROL5, 0x3Fu, 16u) != 0) return -1;
    if (meizu_cs35l43_reg_write(bus, addr, REG_ASP_FRAME_CONTROL5, 0x00000100u) != 0) return -1;
    if (meizu_cs35l43_reg_write(bus, addr, REG_ASP_ENABLES1, 0x00030000u) != 0) return -1;

    /* Direct PCM routing without Halo DSP: 0x40 (RCV) takes Left (ASPRX1), 0x41 (SPK) takes Right (ASPRX2). */
    const uint32_t pcm_src = (idx == 0u) ? INPUT_SRC_ASPRX1 : INPUT_SRC_ASPRX2;
    if (meizu_cs35l43_reg_update(bus, addr, REG_DACPCM1_INPUT, 0x3Fu, pcm_src) != 0) return -1;
    if (meizu_cs35l43_reg_write(bus, addr, REG_AMP_CTRL, 0x00008000u) != 0) return -1;
    if (meizu_cs35l43_reg_write(bus, addr, REG_AMP_GAIN, GAIN_SPEAKER_VAL) != 0) return -1;

    /* Keep boost auto-enabled, amp muted until playback route activates. */
    if (meizu_cs35l43_reg_write(bus, addr, REG_BLOCK_ENABLES, BLOCK_BST_EN_AUTO) != 0) return -1;
    return meizu_cs35l43_reg_write(bus, addr, REG_GLOBAL_ENABLES, 0u);
}

int meizu_cs35l43_init(MeizuCs35l43Ctrl *ctrl, const MeizuCs35l43Bus *bus)
{
    if (!ctrl || !bus || !bus->xfer) return -1;
    ctrl->bus = *bus;
    ctrl->addrs[0] = MEIZU_CS35L43_ADDR_RCV;
    ctrl->addrs[1] = MEIZU_CS35L43_ADDR_SPK;
    ctrl->reset_gpios[0] = MEIZU_CS35L43_RST_GPIO_RCV;
    ctrl->reset_gpios[1] = MEIZU_CS35L43_RST_GPIO_SPK;
    ctrl->present_mask = 0u;
    ctrl->active_route = MEIZU_CS35L43_ROUTE_OFF;

    if (bus->gpio_set) {
        for (unsigned i = 0; i < MEIZU_CS35L43_COUNT; ++i)
            (void)bus->gpio_set(bus->ctx, ctrl->reset_gpios[i], false);
        if (bus->delay_ms) bus->delay_ms(bus->ctx, 3u);
        for (unsigned i = 0; i < MEIZU_CS35L43_COUNT; ++i)
            (void)bus->gpio_set(bus->ctx, ctrl->reset_gpios[i], true);
        if (bus->delay_ms) bus->delay_ms(bus->ctx, 4u);
    }

    for (unsigned i = 0; i < MEIZU_CS35L43_COUNT; ++i) {
        uint32_t devid = 0u, revid = 0u;
        ctrl->devid[i] = 0u;
        ctrl->revid[i] = 0u;
        if (meizu_cs35l43_reg_read(bus, ctrl->addrs[i], REG_DEVID, &devid) != 0) continue;
        (void)meizu_cs35l43_reg_read(bus, ctrl->addrs[i], REG_REVID, &revid);
        ctrl->devid[i] = devid;
        ctrl->revid[i] = revid;
        if ((devid & 0xFFFFFu) != MEIZU_CS35L43_CHIP_ID) continue;
        if (configure_one(bus, ctrl->addrs[i], i) == 0)
            ctrl->present_mask |= (uint8_t)(1u << i);
    }
    return ctrl->present_mask ? 0 : -1;
}

static int set_amp_enable(const MeizuCs35l43Bus *bus, uint8_t addr, bool enable, uint32_t gain_val)
{
    if (enable) {
        (void)meizu_cs35l43_reg_write(bus, addr, REG_AMP_GAIN, gain_val);
        if (apply_osc_patch(bus, addr, 0x000F1AA0u) != 0) return -1;
        if (meizu_cs35l43_reg_write(bus, addr, REG_GLOBAL_ENABLES, 1u) != 0) return -1;
        return meizu_cs35l43_reg_update(bus, addr, REG_BLOCK_ENABLES,
                                        BLOCK_AMP_EN_MASK, BLOCK_AMP_EN_MASK);
    }
    int rc = meizu_cs35l43_reg_update(bus, addr, REG_BLOCK_ENABLES, BLOCK_AMP_EN_MASK, 0u);
    (void)apply_osc_patch(bus, addr, 0x000F1AA3u);
    if (bus->delay_ms) bus->delay_ms(bus->ctx, 2u);
    int rc2 = meizu_cs35l43_reg_write(bus, addr, REG_GLOBAL_ENABLES, 0u);
    return rc ? rc : rc2;
}

int meizu_cs35l43_set_route(MeizuCs35l43Ctrl *ctrl, uint32_t route)
{
    if (!ctrl || !ctrl->present_mask) return -1;
    int rc = 0;
    for (unsigned i = 0; i < MEIZU_CS35L43_COUNT; ++i) {
        if (!(ctrl->present_mask & (1u << i))) continue;
        bool want = false;
        uint32_t gain = GAIN_SPEAKER_VAL;
        if (route == MEIZU_CS35L43_ROUTE_SPEAKER_STEREO) {
            want = true;
        } else if (route == MEIZU_CS35L43_ROUTE_RECEIVER) {
            want = (i == 0u);
            gain = GAIN_RECEIVER_VAL;
        }
        if (set_amp_enable(&ctrl->bus, ctrl->addrs[i], want, gain) != 0) rc = -1;
    }
    ctrl->active_route = route;
    return rc;
}

int meizu_cs35l43_read_status(const MeizuCs35l43Ctrl *ctrl, unsigned idx, uint32_t *eint1, uint32_t *eint2)
{
    if (!ctrl || idx >= MEIZU_CS35L43_COUNT || !(ctrl->present_mask & (1u << idx))) return -1;
    uint32_t v1 = 0u, v2 = 0u;
    int rc = meizu_cs35l43_reg_read(&ctrl->bus, ctrl->addrs[idx], REG_IRQ1_EINT_1, &v1);
    if (rc == 0) rc = meizu_cs35l43_reg_read(&ctrl->bus, ctrl->addrs[idx], REG_IRQ1_EINT_2, &v2);
    if (eint1) *eint1 = v1;
    if (eint2) *eint2 = v2;
    return rc;
}
