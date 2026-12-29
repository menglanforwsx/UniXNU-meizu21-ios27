/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host C unit tests for MeizuThermalDvfs (SM8650 TSENS v2 + 4-domain EPSS DVFS). */
#include "../package/MeizuThermalDvfs.h"

#include <assert.h>
#include <stdio.h>

int main(void) {
    /* 1. TSENS v2 valid/invalid/negative decoding */
    assert(meizu_tsens_decode_mc(0x00000100u) == MEIZU_TEMP_INVALID); /* bit 21 clear */
    assert(meizu_tsens_decode_mc((1u << 21) | 425u) == 42500);        /* 42.5 C */
    assert(meizu_tsens_decode_mc((1u << 21) | 0x3f6u) == -1000);      /* -1.0 C (10-bit 2's comp) */

    /* 2. Thermal hysteresis transitions */
    uint32_t tier = 0;
    assert((tier = meizu_thermal_tier_update(tier, 70000)) == 0u);
    assert((tier = meizu_thermal_tier_update(tier, 76000)) == 1u);
    assert((tier = meizu_thermal_tier_update(tier, 71000)) == 1u); /* hysteresis holds */
    assert((tier = meizu_thermal_tier_update(tier, 67000)) == 0u);
    assert((tier = meizu_thermal_tier_update(tier, 93000)) == 3u);
    assert((tier = meizu_thermal_tier_update(tier, 86000)) == 3u); /* stays tier 3 > 84 C */
    assert((tier = meizu_thermal_tier_update(tier, 83000)) == 2u);

    /* 3. EPSS 4-domain LUT parsing & governor decisions */
    const uint32_t raw[6] = {
        (0u << 30) | 0u,    /* 300 MHz GPLL0/2 */
        (1u << 30) | 40u,   /* 768 MHz */
        (1u << 30) | 80u,   /* 1536 MHz */
        (1u << 30) | 118u,  /* 2265.6 MHz */
        (1u << 30) | 130u,  /* 2496 MHz (> domain 0 cap 2265.6 MHz) */
        (1u << 30) | 130u,  /* duplicate terminates LUT */
    };
    MeizuEpssLut lut;
    meizu_epss_parse_lut(raw, 6u, meizu_domain_cap_khz[0], &lut);
    assert(lut.count == 4u && lut.khz[0] == 300000u && lut.khz[3] == 2265600u);

    uint32_t khz = 0;
    assert(meizu_epss_pick_index(&lut, 900u, 1, 1, 0u, &khz) == 0u && khz == 300000u);   /* panel off -> min */
    assert(meizu_epss_pick_index(&lut, 200u, 0, 1, 0u, &khz) == 2u && khz == 1536000u);  /* boost >= 50% */
    assert(meizu_epss_pick_index(&lut, 950u, 0, 1, 3u, &khz) == 1u && khz == 768000u);   /* tier 3 <= 45% */
    assert(meizu_epss_pick_index(&lut, 950u, 0, 1, 0u, &khz) == 3u && khz == 2265600u);  /* nominal max */

    puts("PASS: MeizuThermalDvfs host unit tests");
    return 0;
}
