/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure-C SM8650 (Meizu 21) 3-controller TSENS v2 + 4-domain EPSS CPU DVFS policy.
 * Hardware-verified from Meizu 21 stock-firmware.dtb:
 *   - TSENS0 @ 0xc228000 (SROT 0xc222000, 15 sensors)
 *   - TSENS1 @ 0xc229000 (SROT 0xc223000, 16 sensors)
 *   - TSENS2 @ 0xc22a000 (SROT 0xc224000, 13 sensors)
 *   - EPSS domains 0..3 @ 0x17d91000..0x17d94000, L3 @ 0x17d90000
 *   - CPU -> domain map: {0,0, 3,3,3, 1,1, 2} (2x A520, 3x A720-hi, 2x A720-lo, 1x X4) */
#ifndef MEIZU_THERMAL_DVFS_H
#define MEIZU_THERMAL_DVFS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MEIZU_TSENS_CTRLS   3u
#define MEIZU_TSENS_MAX_CH  16u
#define MEIZU_TEMP_INVALID  (-1000000)

#define MEIZU_EPSS_DOMAINS  4u
#define MEIZU_EPSS_MAX_ROWS 40u
#define MEIZU_CPUS          8u

extern const uint64_t meizu_tsens_tm_pa[MEIZU_TSENS_CTRLS];
extern const uint64_t meizu_tsens_srot_pa[MEIZU_TSENS_CTRLS];
extern const uint8_t  meizu_tsens_ch_count[MEIZU_TSENS_CTRLS];

extern const uint64_t meizu_epss_domain_pa[MEIZU_EPSS_DOMAINS];
extern const uint8_t  meizu_cpu_to_domain[MEIZU_CPUS];
extern const uint8_t  meizu_domain_cpu_count[MEIZU_EPSS_DOMAINS];
extern const uint32_t meizu_domain_cap_khz[MEIZU_EPSS_DOMAINS];

/* Decode one Qualcomm TSENS v2 TM_STATUS word -> millidegrees C, or MEIZU_TEMP_INVALID. */
int32_t meizu_tsens_decode_mc(uint32_t status_word);

/* Update hysteresis thermal tier (0=nominal, 1=mild >=75C, 2=strong >=85C, 3=floor >=92C). */
uint32_t meizu_thermal_tier_update(uint32_t prev_tier, int32_t max_mc);

/* Decode one Qualcomm EPSS LUT row -> kHz (xo=19200 kHz, source 0 = 300000 kHz GPLL0/2). */
uint32_t meizu_epss_lut_khz(uint32_t raw_row);

typedef struct {
    uint32_t khz[MEIZU_EPSS_MAX_ROWS];
    uint8_t  idx[MEIZU_EPSS_MAX_ROWS];
    uint32_t count;
    uint32_t cap_khz;
} MeizuEpssLut;

/* Parse monotonic LUT rows from raw EPSS register values up to cap_khz. */
void meizu_epss_parse_lut(const uint32_t *raw_rows, uint32_t n_rows, uint32_t cap_khz, MeizuEpssLut *out);

/* Pick target LUT entry index given busiest CPU permille (0..1000), panel_off, boost, thermal_tier. */
uint32_t meizu_epss_pick_index(const MeizuEpssLut *lut, uint32_t busy_pm,
                               int panel_off, int boost_active, uint32_t thermal_tier,
                               uint32_t *target_khz_out);

#ifdef __cplusplus
}
#endif

#endif /* MEIZU_THERMAL_DVFS_H */
