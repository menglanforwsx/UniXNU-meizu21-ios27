/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure-C SM8650 (Meizu 21) TSENS v2 + 4-domain EPSS DVFS governor math. */
#include "MeizuThermalDvfs.h"
#include <string.h>

const uint64_t meizu_tsens_tm_pa[MEIZU_TSENS_CTRLS]    = {0x0c228000ULL, 0x0c229000ULL, 0x0c22a000ULL};
const uint64_t meizu_tsens_srot_pa[MEIZU_TSENS_CTRLS]  = {0x0c222000ULL, 0x0c223000ULL, 0x0c224000ULL};
const uint8_t  meizu_tsens_ch_count[MEIZU_TSENS_CTRLS] = {15u, 16u, 13u};

const uint64_t meizu_epss_domain_pa[MEIZU_EPSS_DOMAINS]   = {0x17d91000ULL, 0x17d92000ULL, 0x17d93000ULL, 0x17d94000ULL};
const uint8_t  meizu_cpu_to_domain[MEIZU_CPUS]            = {0u, 0u, 3u, 3u, 3u, 1u, 1u, 2u};
const uint8_t  meizu_domain_cpu_count[MEIZU_EPSS_DOMAINS] = {2u, 2u, 1u, 3u};
const uint32_t meizu_domain_cap_khz[MEIZU_EPSS_DOMAINS]   = {2265600u, 2956800u, 3302400u, 3148800u};

int32_t meizu_tsens_decode_mc(uint32_t status_word) {
    /* Qualcomm TSENS v2 TM_SN_STATUS: bit 21 = VALID, bits 9:0 = signed 10-bit tenths deg C. */
    if ((status_word & (1u << 21)) == 0u) return MEIZU_TEMP_INVALID;
    int32_t raw = (int32_t)(status_word & 0x3ffu);
    if (raw & 0x200) raw |= ~0x3ff;
    const int32_t mc = raw * 100;
    if (mc < -40000 || mc > 135000) return MEIZU_TEMP_INVALID;
    return mc;
}

uint32_t meizu_thermal_tier_update(uint32_t prev_tier, int32_t max_mc) {
    if (max_mc == MEIZU_TEMP_INVALID) return prev_tier;
    if (max_mc >= 92000) return 3u;
    if (prev_tier >= 3u) return (max_mc <= 84000) ? 2u : 3u;
    if (max_mc >= 85000) return 2u;
    if (prev_tier >= 2u) return (max_mc <= 77000) ? 1u : 2u;
    if (max_mc >= 75000) return 1u;
    if (prev_tier >= 1u) return (max_mc <= 68000) ? 0u : 1u;
    return 0u;
}

uint32_t meizu_epss_lut_khz(uint32_t raw_row) {
    return (raw_row >> 30) ? (19200u * (raw_row & 0xffu)) : 300000u;
}

void meizu_epss_parse_lut(const uint32_t *raw_rows, uint32_t n_rows, uint32_t cap_khz, MeizuEpssLut *out) {
    memset(out, 0, sizeof(*out));
    out->cap_khz = cap_khz;
    if (!raw_rows || !n_rows) return;
    if (n_rows > MEIZU_EPSS_MAX_ROWS) n_rows = MEIZU_EPSS_MAX_ROWS;

    uint32_t prev = 0;
    for (uint32_t i = 0; i < n_rows; ++i) {
        const uint32_t khz = meizu_epss_lut_khz(raw_rows[i]);
        if (i > 0u && khz == prev) break;
        prev = khz;
        if (cap_khz && khz > cap_khz) continue;
        if (out->count == 0u || khz > out->khz[out->count - 1u]) {
            out->khz[out->count] = khz;
            out->idx[out->count] = (uint8_t)i;
            out->count++;
        }
    }
}

uint32_t meizu_epss_pick_index(const MeizuEpssLut *lut, uint32_t busy_pm,
                               int panel_off, int boost_active, uint32_t thermal_tier,
                               uint32_t *target_khz_out) {
    if (!lut || lut->count == 0u) {
        if (target_khz_out) *target_khz_out = 0u;
        return 0u;
    }
    if (panel_off) {
        if (target_khz_out) *target_khz_out = lut->khz[0];
        return lut->idx[0];
    }

    const uint32_t max_khz = lut->khz[lut->count - 1u];
    uint32_t ceil_pct = 100u;
    if (thermal_tier >= 3u) ceil_pct = 45u;
    else if (thermal_tier == 2u) ceil_pct = 65u;
    else if (thermal_tier == 1u) ceil_pct = 82u;
    const uint32_t ceil_khz = (uint32_t)(((uint64_t)max_khz * ceil_pct) / 100u);

    uint32_t want_khz;
    if (busy_pm >= 850u) {
        want_khz = ceil_khz;
    } else {
        /* 1.25x schedutil margin on top of measured busy share; 50% floor during touch/GPU boost. */
        want_khz = (uint32_t)(((uint64_t)max_khz * busy_pm * 5u) / 4000u);
        if (boost_active) {
            const uint32_t floor_khz = max_khz / 2u;
            if (want_khz < floor_khz) want_khz = floor_khz;
        }
    }
    if (want_khz > ceil_khz) want_khz = ceil_khz;

    uint32_t pick = 0u;
    for (uint32_t i = 0; i < lut->count; ++i) {
        if (lut->khz[i] <= ceil_khz) pick = i;
        if (lut->khz[i] >= want_khz) {
            pick = (lut->khz[i] <= ceil_khz) ? i : pick;
            break;
        }
    }
    if (target_khz_out) *target_khz_out = lut->khz[pick];
    return lut->idx[pick];
}
