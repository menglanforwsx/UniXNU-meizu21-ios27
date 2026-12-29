/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Portable cmd-db lookup and RPMh TCS encoder for Meizu 21 (SM8650) WCN7850 rails. */
#include "MeizuWcnPmu.h"

#define CMD_DB_MAGIC UINT32_C(0x0c0330db)
#define VRM_LEVEL_OFF  0u
#define VRM_ENABLE_OFF 4u
#define VRM_MODE_OFF   8u

static uint16_t le16(const uint8_t *p) {
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t le32(const uint8_t *p) {
    return (uint32_t)le16(p) | ((uint32_t)le16(p + 2) << 16);
}

static int fits(size_t off, size_t len, size_t total) {
    return off <= total && len <= total - off;
}

static uint32_t cmd_db_lookup(const uint8_t *db, size_t bytes, const char *name) {
    if (!db || !name || bytes < 144u || le32(db + 4) != CMD_DB_MAGIC) return 0;
    char id[8] = {0};
    unsigned n = 0;
    while (n < sizeof(id) && name[n]) { id[n] = name[n]; ++n; }
    if (name[n]) return 0;

    for (unsigned s = 0; s < 8u; ++s) {
        const uint8_t *slv = db + 8u + 16u * s;
        if (!le16(slv)) break;
        const size_t hdrs = 144u + le16(slv + 2);
        const size_t cnt = le16(slv + 6);
        if (!fits(hdrs, cnt * 24u, bytes)) return 0;
        for (size_t i = 0; i < cnt; ++i) {
            const uint8_t *e = db + hdrs + 24u * i;
            unsigned eq = 1;
            for (unsigned b = 0; b < 8u && eq; ++b) eq = (e[b] == (uint8_t)id[b]);
            if (eq) return le32(e + 16);
        }
    }
    return 0;
}

struct meizu_rsc_layout meizu_wcn_rsc_layout(uint32_t driver_id) {
    if (((driver_id >> 16) & 0xffu) >= 3u) {
        return (struct meizu_rsc_layout){
            672, 24, 0x00, 0x04, 0x08, 0x20, 0x24, 0x28, 0x2c, 0x34, 0x38, 0x3c
        };
    }
    return (struct meizu_rsc_layout){
        672, 20, 0x00, 0x04, 0x08, 0x10, 0x14, 0x18, 0x1c, 0x30, 0x34, 0x38
    };
}

unsigned meizu_wcn_resolve(const uint8_t *db, size_t bytes, struct meizu_wcn_pmu_state *state) {
    if (!state) return 0;
    state->rails_found = 0;
    state->rails_enabled = 0;
    state->failed_at = MEIZU_WCN_RAIL_COUNT;

    for (unsigned i = 0; i < MEIZU_WCN_RAIL_COUNT; ++i) {
        struct meizu_wcn_rail_result *r = &state->rail[i];
        r->found = 0;
        r->enabled = 0;
        r->address = cmd_db_lookup(db, bytes, meizu_wcn_rails[i].resource);
        if (r->address) {
            r->found = 1;
            state->rails_found++;
        } else if (state->failed_at == MEIZU_WCN_RAIL_COUNT) {
            state->failed_at = i;
        }
    }
    return state->rails_found;
}

unsigned meizu_wcn_rail_writes(const struct meizu_wcn_pmu_state *state, unsigned index,
                               const struct meizu_rsc_layout *layout, unsigned tcs,
                               struct meizu_rpmh_write *writes, unsigned capacity) {
    if (!state || !layout || !layout->tcs_stride || !writes || index >= MEIZU_WCN_RAIL_COUNT || tcs >= 32u)
        return 0;
    const struct meizu_wcn_rail_result *r = &state->rail[index];
    if (!r->found || !r->address || capacity < 15u) return 0;

    const uint32_t addrs[3] = {
        r->address + VRM_MODE_OFF,
        r->address + VRM_LEVEL_OFF,
        r->address + VRM_ENABLE_OFF,
    };
    const uint32_t vals[3] = {
        MEIZU_WCN_REG_MODE_HPM,
        meizu_wcn_rails[index].millivolts,
        1u,
    };
    const uint32_t base = layout->tcs_stride * tcs;
    unsigned n = 0;
    writes[n++] = (struct meizu_rpmh_write){base + layout->control, 0};
    writes[n++] = (struct meizu_rpmh_write){layout->irq_clear, 1u << tcs};
    for (unsigned c = 0; c < 3u; ++c) {
        const uint32_t cmd = base + layout->cmd_stride * c;
        writes[n++] = (struct meizu_rpmh_write){cmd + layout->cmd_msgid, 8u | (1u << 8) | (1u << 16)};
        writes[n++] = (struct meizu_rpmh_write){cmd + layout->cmd_addr, addrs[c]};
        writes[n++] = (struct meizu_rpmh_write){cmd + layout->cmd_data, vals[c]};
    }
    writes[n++] = (struct meizu_rpmh_write){base + layout->wait_for_cmpl, 7u};
    writes[n++] = (struct meizu_rpmh_write){base + layout->cmd_enable, 7u};
    writes[n++] = (struct meizu_rpmh_write){base + layout->control, 1u << 16};
    writes[n++] = (struct meizu_rpmh_write){base + layout->control, (1u << 16) | (1u << 24)};
    return n;
}

unsigned meizu_wcn_finish_writes(const struct meizu_rsc_layout *layout, unsigned tcs,
                                 struct meizu_rpmh_write *writes, unsigned capacity) {
    if (!layout || !layout->tcs_stride || !writes || capacity < 3u || tcs >= 32u) return 0;
    const uint32_t base = layout->tcs_stride * tcs;
    writes[0] = (struct meizu_rpmh_write){layout->irq_clear, 1u << tcs};
    writes[1] = (struct meizu_rpmh_write){base + layout->control, 0};
    writes[2] = (struct meizu_rpmh_write){base + layout->cmd_enable, 0};
    return 3;
}
