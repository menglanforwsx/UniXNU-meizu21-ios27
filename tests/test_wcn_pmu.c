/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host self-test for MeizuWcnPmu.c: verifies all 8 Meizu 21 WCN7850 rails resolve and encode. */
#include "../package/MeizuWcnPmu.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static void put_le16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put_le32(uint8_t *p, uint32_t v) { put_le16(p, (uint16_t)v); put_le16(p + 2, (uint16_t)(v >> 16)); }

int main(void) {
    uint8_t db[1024];
    memset(db, 0, sizeof(db));
    put_le32(db + 4, 0x0c0330dbu);
    /* Slave 0: VRM, header offset 0, data offset 256, 8 entries. */
    put_le16(db + 8, 4u);
    put_le16(db + 10, 0u);
    put_le16(db + 12, 256u);
    put_le16(db + 14, (uint16_t)MEIZU_WCN_RAIL_COUNT);

    for (unsigned i = 0; i < MEIZU_WCN_RAIL_COUNT; ++i) {
        uint8_t *e = db + 144u + 24u * i;
        strncpy((char *)e, meizu_wcn_rails[i].resource, 8u);
        put_le32(e + 16, 0x40000u + 0x100u * i);
    }

    struct meizu_wcn_pmu_state st;
    unsigned found = meizu_wcn_resolve(db, sizeof(db), &st);
    assert(found == 8u);
    assert(st.rails_found == 8u);
    assert(st.failed_at == MEIZU_WCN_RAIL_COUNT);
    assert(st.rail[7].address == 0x40700u); /* ldok6 */

    struct meizu_rsc_layout lay = meizu_wcn_rsc_layout(0x00030000u);
    assert(lay.cmd_stride == 24u);
    struct meizu_rpmh_write w[18];
    unsigned n = meizu_wcn_rail_writes(&st, 7u, &lay, 0u, w, 18u);
    assert(n == 15u);
    assert(w[6].value == 0x40700u && w[7].value == 1800u); /* ldok6 @ 1800 mV */
    assert(w[14].value == ((1u << 16) | (1u << 24)));      /* AMC trigger */

    struct meizu_rpmh_write fin[3];
    assert(meizu_wcn_finish_writes(&lay, 0u, fin, 3u) == 3u);

    /* Reject bad magic gracefully. */
    db[4] = 0;
    assert(meizu_wcn_resolve(db, sizeof(db), &st) == 0u);

    printf("test_wcn_pmu: PASS (%u rails including ldok6)\n", found);
    return 0;
}
