/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Meizu 21 (M2461 / SM8650) WCN7850 PMU rail definitions (verified from live running-fdt.dtb):
 *   smpi4   (vreg_s4i)       940 mV  - VDD095_PMU
 *   ldob15  (vreg_l15b_1p8) 1800 mV  - bt-vdd18-aon / vddio
 *   ldoc3   (vreg_l3c_1p2)  1200 mV  - bt-vdd12-io / vddio1p2
 *   smpc2   (vreg_s2c)       976 mV  - VDD095_MX_PMU
 *   smpc3   (vreg_s3c_0p9)   916 mV  - VDD_PMU_AON_I / bt-vdd-aon/dig/rfa0p8
 *   smpc1   (vreg_s1c_1p2)  1316 mV  - VDD13_PMU_PCIE/RFA / bt-vdd-rfa1
 *   smpc6   (vreg_s6c_1p8)  1864 mV  - VDD19_PMU_PCIE/RFA / bt-vdd-rfa2
 *   ldok6   (pmr_nalojr_l6) 1800 mV  - Meizu 21 vdd-wlan-ant-share / bt-ant-ldo
 */
#ifndef MEIZU_WCN_PMU_H
#define MEIZU_WCN_PMU_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MEIZU_WCN_CMD_DB_BASE   UINT64_C(0x081c60000)
#define MEIZU_WCN_CMD_DB_BYTES  0x20000u
#define MEIZU_WCN_RSC_BASE      UINT64_C(0x17a20000)
#define MEIZU_WCN_RSC_BYTES     0x10000u
#define MEIZU_WCN_REG_MODE_HPM  7u

struct meizu_wcn_rail {
    const char *resource;
    const char *node;
    uint32_t millivolts;
};

static const struct meizu_wcn_rail meizu_wcn_rails[] = {
    {"smpi4",  "vreg_s4i",        940},
    {"ldob15", "vreg_l15b_1p8",  1800},
    {"ldoc3",  "vreg_l3c_1p2",   1200},
    {"smpc2",  "vreg_s2c",        976},
    {"smpc3",  "vreg_s3c_0p9",    916},
    {"smpc1",  "vreg_s1c_1p2",   1316},
    {"smpc6",  "vreg_s6c_1p8",   1864},
    {"ldok6",  "pmr_nalojr_l6",  1800},
};

#define MEIZU_WCN_RAIL_COUNT (sizeof(meizu_wcn_rails) / sizeof(meizu_wcn_rails[0]))

struct meizu_wcn_rail_result {
    uint32_t found;
    uint32_t enabled;
    uint32_t address;
};

struct meizu_wcn_pmu_state {
    uint32_t rails_found;
    uint32_t rails_enabled;
    uint32_t failed_at;
    struct meizu_wcn_rail_result rail[MEIZU_WCN_RAIL_COUNT];
};

struct meizu_rpmh_write {
    uint32_t offset;
    uint32_t value;
};

struct meizu_rsc_layout {
    uint32_t tcs_stride, cmd_stride;
    uint32_t irq_enable, irq_status, irq_clear, wait_for_cmpl, control, status;
    uint32_t cmd_enable, cmd_msgid, cmd_addr, cmd_data;
};

struct meizu_rsc_layout meizu_wcn_rsc_layout(uint32_t driver_id);
unsigned meizu_wcn_resolve(const uint8_t *db, size_t bytes, struct meizu_wcn_pmu_state *state);
unsigned meizu_wcn_rail_writes(const struct meizu_wcn_pmu_state *state, unsigned index,
                               const struct meizu_rsc_layout *layout, unsigned tcs,
                               struct meizu_rpmh_write *writes, unsigned capacity);
unsigned meizu_wcn_finish_writes(const struct meizu_rsc_layout *layout, unsigned tcs,
                                 struct meizu_rpmh_write *writes, unsigned capacity);

/* Shared kernel entry points used by both WCN7850 Bluetooth and Wi-Fi probes. */
int meizu_wcn_pmu_power_on(void);
void meizu_wcn_rsc_lock(int take);

#ifdef __cplusplus
}
#endif

#endif /* MEIZU_WCN_PMU_H */
