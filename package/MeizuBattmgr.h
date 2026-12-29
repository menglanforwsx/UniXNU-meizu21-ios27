/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Read-only SM8650 ADSP PMIC GLINK battery manager protocol for Meizu 21 (M2461).
 * Never issues charger SET/current-override requests; telemetry-only. */
#ifndef MEIZU_BATTMGR_H
#define MEIZU_BATTMGR_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MEIZU_BM_OWNER         32778u
#define MEIZU_BM_REQUEST_BYTES 24u
#define MEIZU_BM_SUB_BYTES     28u
#define MEIZU_BM_FRESH_MS      30000u

enum {
    MeizuBmCapacity = 0,
    MeizuBmPresent,
    MeizuBmStatus,
    MeizuBmUsbOnline,
    MeizuBmVoltage,
    MeizuBmTemperature,
    MeizuBmCurrent,
    MeizuBmCharge,
    MeizuBmFull,
    MeizuBmDesign,
    MeizuBmCycles,
    MeizuBmFields
};

#define MEIZU_BM_REQUIRED ((1u << MeizuBmCapacity) | (1u << MeizuBmPresent) | \
                           (1u << MeizuBmStatus) | (1u << MeizuBmUsbOnline))

enum {
    MeizuBmIgnored      = 0,
    MeizuBmAnswer       = 1,
    MeizuBmCycleDone    = 2,
    MeizuBmNotification = 4
};

typedef struct {
    int32_t value[MeizuBmFields];
    int32_t pending[MeizuBmFields];
    uint32_t valid;
    uint32_t pending_valid;
    uint32_t cursor;
    uint64_t sampled_ms;
    uint64_t pending_first_ms;
    uint8_t active;
    uint8_t awaiting;
    uint32_t responses;
    uint32_t errors;
    uint32_t ignored;
    uint32_t timeouts;
    uint32_t cycles;
    uint32_t notifications;
} MeizuBattmgr;

typedef struct {
    int present;
    int external;
    int charging;
    int fully_charged;
    int warn;
    int critical;
    int percent;
    int voltage_mv;
    int current_ma;
    int temp_centi_c;
    int temp_valid;
    int raw_mah;
    int full_mah;
    int design_mah;
    int cycles;
    int cycles_valid;
    int max_cap_pct;
} MeizuBatterySnapshot;

void meizu_battmgr_init(MeizuBattmgr *b);
void meizu_battmgr_disconnect(MeizuBattmgr *b);
int meizu_battmgr_begin(MeizuBattmgr *b);
uint32_t meizu_battmgr_request(MeizuBattmgr *b, uint8_t out[MEIZU_BM_REQUEST_BYTES]);
uint32_t meizu_battmgr_subscribe(uint8_t out[MEIZU_BM_SUB_BYTES]);
int meizu_battmgr_receive(MeizuBattmgr *b, const uint8_t *data, uint32_t length, uint64_t now_ms);
int meizu_battmgr_timeout(MeizuBattmgr *b, uint64_t now_ms);
int meizu_battmgr_fresh(const MeizuBattmgr *b, uint64_t now_ms);
int meizu_battmgr_snapshot(const MeizuBattmgr *b, uint64_t now_ms, MeizuBatterySnapshot *out);

#ifdef __cplusplus
}
#endif

#endif /* MEIZU_BATTMGR_H */
