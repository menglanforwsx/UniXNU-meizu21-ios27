/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure-C SM8650 PMIC GLINK battmgr codec verified for Meizu 21 (M2461). */
#include "MeizuBattmgr.h"
#include <string.h>

static const struct {
    uint32_t opcode;
    uint32_t property;
} kFields[MeizuBmFields] = {
    {0x30u,  4u}, /* BATT_CAPACITY (0..10000 = 0.00..100.00 %) */
    {0x30u,  2u}, /* BATT_PRESENT (0/1) */
    {0x30u,  0u}, /* BATT_STATUS (1=chg, 2=dischg, 3=not_chg, 4=full) */
    {0x32u,  0u}, /* USB_ONLINE (0/1) */
    {0x30u,  7u}, /* BATT_VOLT_NOW (uV) */
    {0x30u, 13u}, /* BATT_TEMP (tenths of deg C) */
    {0x30u,  9u}, /* BATT_CURR_NOW (signed uA) */
    {0x30u, 15u}, /* BATT_CHARGE_NOW (uAh) */
    {0x30u, 18u}, /* BATT_CHARGE_FULL (uAh) */
    {0x30u, 17u}, /* BATT_CHARGE_FULL_DESIGN (uAh) */
    {0x30u, 16u}, /* BATT_CYCLE_COUNT */
};

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put_hdr(uint8_t *p, uint32_t type, uint32_t op) {
    put32(p + 0, MEIZU_BM_OWNER);
    put32(p + 4, type);
    put32(p + 8, op);
}

void meizu_battmgr_init(MeizuBattmgr *b) {
    memset(b, 0, sizeof(*b));
}

void meizu_battmgr_disconnect(MeizuBattmgr *b) {
    b->valid = 0;
    b->pending_valid = 0;
    b->sampled_ms = 0;
    b->active = 0;
    b->awaiting = 0;
}

int meizu_battmgr_begin(MeizuBattmgr *b) {
    if (!b || b->active) return 0;
    b->pending_valid = 0;
    b->pending_first_ms = 0;
    b->cursor = 0;
    b->active = 1;
    b->awaiting = 0;
    memset(b->pending, 0, sizeof(b->pending));
    return 1;
}

uint32_t meizu_battmgr_request(MeizuBattmgr *b, uint8_t out[MEIZU_BM_REQUEST_BYTES]) {
    if (!b || !out || !b->active || b->awaiting || b->cursor >= MeizuBmFields) return 0;
    put_hdr(out, 1u, kFields[b->cursor].opcode);
    put32(out + 12, 0u);
    put32(out + 16, kFields[b->cursor].property);
    put32(out + 20, 0u);
    b->awaiting = 1;
    return MEIZU_BM_REQUEST_BYTES;
}

uint32_t meizu_battmgr_subscribe(uint8_t out[MEIZU_BM_SUB_BYTES]) {
    if (!out) return 0;
    put_hdr(out, 2u, 4u); /* MSG_TYPE_NOTIFY + REQUEST_NOTIFICATION */
    put32(out + 12, 0u);
    put32(out + 16, 0u);
    put32(out + 20, 0u);
    put32(out + 24, 0u);
    return MEIZU_BM_SUB_BYTES;
}

static int valid_val(unsigned field, int32_t v) {
    switch (field) {
    case MeizuBmCapacity:    return v >= 0 && v <= 10000;
    case MeizuBmPresent:
    case MeizuBmUsbOnline:   return v == 0 || v == 1;
    case MeizuBmStatus:      return v >= 1 && v <= 4;
    case MeizuBmVoltage:     return v > 0 && v <= 6000000;
    case MeizuBmTemperature: return v >= -4000 && v <= 12500;
    case MeizuBmCurrent:     return v >= -20000000 && v <= 20000000;
    case MeizuBmCharge:      return v >= 0 && v <= 20000000;
    case MeizuBmFull:
    case MeizuBmDesign:      return v > 0 && v <= 20000000;
    case MeizuBmCycles:      return v >= 0 && v <= 10000;
    default:                 return 0;
    }
}

static int advance(MeizuBattmgr *b, uint64_t now_ms) {
    b->awaiting = 0;
    if (++b->cursor < MeizuBmFields) return MeizuBmAnswer;
    b->active = 0;
    b->cycles++;
    b->valid = b->pending_valid;
    memcpy(b->value, b->pending, sizeof(b->value));
    b->sampled_ms = b->pending_first_ms;
    if (now_ms < b->sampled_ms) b->valid = 0;
    return MeizuBmCycleDone;
}

int meizu_battmgr_receive(MeizuBattmgr *b, const uint8_t *p, uint32_t n, uint64_t now_ms) {
    if (!b || !p || n < 12u || get32(p) != MEIZU_BM_OWNER) {
        if (b) b->ignored++;
        return MeizuBmIgnored;
    }
    const uint32_t type = get32(p + 4);
    const uint32_t op = get32(p + 8);
    if (n == 16u && type == 2u && op == 7u) {
        const uint32_t ev = get32(p + 12);
        if (ev == 0x30u || ev == 0x32u || ev == 0x80u) {
            b->notifications++;
            return MeizuBmNotification;
        }
    }
    if (n != 24u || type != 1u || !b->active || !b->awaiting || b->cursor >= MeizuBmFields ||
        op != kFields[b->cursor].opcode || get32(p + 12) != kFields[b->cursor].property) {
        b->ignored++;
        return MeizuBmIgnored;
    }
    b->responses++;
    const int32_t v = (int32_t)get32(p + 16);
    if (get32(p + 20) == 0u && valid_val(b->cursor, v)) {
        if ((MEIZU_BM_REQUIRED & (1u << b->cursor)) && !(b->pending_valid & MEIZU_BM_REQUIRED))
            b->pending_first_ms = now_ms;
        b->pending[b->cursor] = v;
        b->pending_valid |= (1u << b->cursor);
    } else {
        b->errors++;
        if (MEIZU_BM_REQUIRED & (1u << b->cursor)) b->valid = 0;
    }
    return advance(b, now_ms);
}

int meizu_battmgr_timeout(MeizuBattmgr *b, uint64_t now_ms) {
    if (!b || !b->active || !b->awaiting || b->cursor >= MeizuBmFields) return MeizuBmIgnored;
    b->timeouts++;
    if (MEIZU_BM_REQUIRED & (1u << b->cursor)) b->valid = 0;
    return advance(b, now_ms);
}

int meizu_battmgr_fresh(const MeizuBattmgr *b, uint64_t now_ms) {
    if (!b) return 0;
    return (b->valid & MEIZU_BM_REQUIRED) == MEIZU_BM_REQUIRED &&
           now_ms >= b->sampled_ms && (now_ms - b->sampled_ms) <= MEIZU_BM_FRESH_MS;
}

int meizu_battmgr_snapshot(const MeizuBattmgr *b, uint64_t now_ms, MeizuBatterySnapshot *s) {
    if (!b || !s || !meizu_battmgr_fresh(b, now_ms)) return 0;
    memset(s, 0, sizeof(*s));
    s->present = b->value[MeizuBmPresent] != 0;
    s->external = b->value[MeizuBmUsbOnline] != 0;
    const int st = b->value[MeizuBmStatus];
    s->charging = (st == 1);
    s->fully_charged = (st == 4);
    int pct = (b->value[MeizuBmCapacity] + 50) / 100;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    s->percent = pct;
    s->warn = (!s->external && pct <= 20) ? 1 : 0;
    s->critical = (!s->external && pct <= 5) ? 1 : 0;
    if (b->valid & (1u << MeizuBmVoltage)) s->voltage_mv = b->value[MeizuBmVoltage] / 1000;
    if (b->valid & (1u << MeizuBmTemperature)) {
        /* Qualcomm BATT_TEMP is tenths of deg C (e.g. 305 = 30.5 C); Apple IOPMPowerSource uses centi-deg C (3050). */
        s->temp_centi_c = b->value[MeizuBmTemperature] * 10;
        s->temp_valid = 1;
    }
    if (b->valid & (1u << MeizuBmCurrent)) {
        int ma = b->value[MeizuBmCurrent] / 1000;
        /* Match Apple sign convention: positive while charging, negative while discharging. */
        if (s->charging && ma < 0) ma = -ma;
        else if (!s->charging && ma > 0) ma = -ma;
        s->current_ma = ma;
    }
    if (b->valid & (1u << MeizuBmCharge)) s->raw_mah = b->value[MeizuBmCharge] / 1000;
    if (b->valid & (1u << MeizuBmFull))   s->full_mah = b->value[MeizuBmFull] / 1000;
    if (b->valid & (1u << MeizuBmDesign)) s->design_mah = b->value[MeizuBmDesign] / 1000;
    if (b->valid & (1u << MeizuBmCycles)) {
        s->cycles = b->value[MeizuBmCycles];
        s->cycles_valid = 1;
    }
    if (s->full_mah > 0 && s->design_mah > 0) {
        int h = (s->full_mah * 100 + s->design_mah / 2) / s->design_mah;
        if (h > 100) h = 100;
        if (h < 1) h = 1;
        s->max_cap_pct = h;
    } else {
        s->max_cap_pct = 100;
    }
    return 1;
}
