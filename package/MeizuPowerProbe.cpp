// SPDX-License-Identifier: BSD-2-Clause-Patent
// Meizu 21 (SM8650) TSENS v2 thermal monitor + 4-domain EPSS CPU DVFS governor.
// Boot-args: thermal=1 (default 1; 0 off), cpufreq=1 (default 1; 0 off).
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" {
#include "MeizuThermalDvfs.h"
}

extern "C" {
volatile int32_t  native_thermal_max_mc = MEIZU_TEMP_INVALID;
volatile uint32_t native_thermal_tier = 0;
volatile uint32_t native_cpufreq_mhz[MEIZU_EPSS_DOMAINS];
volatile uint32_t native_cpufreq_stage = 0;
extern volatile uint32_t native_legacy_panel_off __attribute__((weak_import));
extern volatile uint32_t native_hid_input_events[8] __attribute__((weak_import));
uint32_t native_adreno_submit_count(void) __attribute__((weak_import));
}

namespace {

constexpr uint64_t kL3Pa        = 0x17d90000ULL;
constexpr uint32_t kRegEnable   = 0x000u;
constexpr uint32_t kRegState    = 0x020u;
constexpr uint32_t kRegL3Vote   = 0x090u;
constexpr uint32_t kRegDcvsCtrl = 0x0b0u;
constexpr uint32_t kRegFreqLut  = 0x100u;
constexpr uint32_t kRegPerf     = 0x320u;
constexpr uint32_t kTsensSrotEn = 0x004u;
constexpr uint32_t kTsensTmStat = 0x0a0u;

struct MmioWin {
    IOMemoryMap *map;
    volatile uint32_t *va;
};

bool mapWin(MmioWin &w, uint64_t pa, size_t len) {
    IODeviceMemory *d = IODeviceMemory::withRange(pa, len);
    w.map = d ? d->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(d);
    w.va = w.map ? reinterpret_cast<volatile uint32_t *>(w.map->getVirtualAddress()) : nullptr;
    return w.va != nullptr;
}

inline uint32_t rd(const MmioWin &w, uint32_t off) { return w.va[off >> 2]; }
inline void wr(const MmioWin &w, uint32_t off, uint32_t val) {
    w.va[off >> 2] = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

struct PowerCtx {
    MmioWin tm[MEIZU_TSENS_CTRLS];
    MmioWin srot[MEIZU_TSENS_CTRLS];
    uint32_t srotEn[MEIZU_TSENS_CTRLS];
    MmioWin dom[MEIZU_EPSS_DOMAINS];
    MmioWin l3;
    MeizuEpssLut lut[MEIZU_EPSS_DOMAINS];
    MeizuEpssLut l3Lut;
    bool domOk[MEIZU_EPSS_DOMAINS];
    bool l3Ok;
    uint32_t lastVote[MEIZU_EPSS_DOMAINS];
    uint32_t lastTouch;
    uint32_t lastGpu;
    uint64_t boostUntilMs;
    uint32_t tier;
    bool enableThermal;
    bool enableDvfs;
};

PowerCtx gPwr;
volatile uint32_t gStarted;

uint64_t nowMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

int32_t sampleTsensMax() {
    int32_t maxMc = MEIZU_TEMP_INVALID;
    for (unsigned c = 0; c < MEIZU_TSENS_CTRLS; ++c) {
        if (!gPwr.tm[c].va) continue;
        const uint32_t mask = gPwr.srotEn[c];
        for (unsigned s = 0; s < meizu_tsens_ch_count[c]; ++s) {
            if (mask && ((mask & (1u << (s + 3u))) == 0u)) continue;
            int32_t mc = MEIZU_TEMP_INVALID;
            for (unsigned tries = 0; tries < 3u && mc == MEIZU_TEMP_INVALID; ++tries)
                mc = meizu_tsens_decode_mc(rd(gPwr.tm[c], kTsensTmStat + 4u * s));
            if (mc != MEIZU_TEMP_INVALID && mc > maxMc) maxMc = mc;
        }
    }
    return maxMc;
}

void initThermal() {
    for (unsigned c = 0; c < MEIZU_TSENS_CTRLS; ++c) {
        if (mapWin(gPwr.tm[c], meizu_tsens_tm_pa[c], 0x1000u) &&
            mapWin(gPwr.srot[c], meizu_tsens_srot_pa[c], 0x1000u)) {
            gPwr.srotEn[c] = rd(gPwr.srot[c], kTsensSrotEn);
        }
    }
}

void initDvfs() {
    uint32_t raw[MEIZU_EPSS_MAX_ROWS];
    unsigned okCount = 0;
    for (unsigned d = 0; d < MEIZU_EPSS_DOMAINS; ++d) {
        if (!mapWin(gPwr.dom[d], meizu_epss_domain_pa[d], 0x1000u)) continue;
        if ((rd(gPwr.dom[d], kRegEnable) & 1u) == 0u) continue;
        for (unsigned i = 0; i < MEIZU_EPSS_MAX_ROWS; ++i) raw[i] = rd(gPwr.dom[d], kRegFreqLut + 4u * i);
        meizu_epss_parse_lut(raw, MEIZU_EPSS_MAX_ROWS, meizu_domain_cap_khz[d], &gPwr.lut[d]);
        if (gPwr.lut[d].count >= 2u) {
            gPwr.domOk[d] = true;
            gPwr.lastVote[d] = UINT32_MAX;
            okCount++;
        }
    }
    if (mapWin(gPwr.l3, kL3Pa, 0x1000u) && (rd(gPwr.l3, kRegEnable) & 1u)) {
        for (unsigned i = 0; i < MEIZU_EPSS_MAX_ROWS; ++i) raw[i] = rd(gPwr.l3, kRegFreqLut + 4u * i);
        meizu_epss_parse_lut(raw, MEIZU_EPSS_MAX_ROWS, 0u, &gPwr.l3Lut);
        gPwr.l3Ok = gPwr.l3Lut.count >= 2u;
    }
    native_cpufreq_stage = okCount;
}

void applyVote(unsigned d, uint32_t idx, uint32_t khz) {
    if (!gPwr.domOk[d] || idx == gPwr.lastVote[d]) return;
    wr(gPwr.dom[d], kRegPerf, idx);
    if (rd(gPwr.dom[d], kRegDcvsCtrl) & 1u) {
        for (unsigned c = 1u; c < meizu_domain_cpu_count[d]; ++c)
            wr(gPwr.dom[d], kRegPerf + 4u * c, idx);
    }
    /* Readback safety verification: if hardware rejects write, mark domain read-only. */
    if ((rd(gPwr.dom[d], kRegPerf) & 0xffu) != (idx & 0xffu)) {
        gPwr.domOk[d] = false;
        printf("[meizu21-dvfs] domain %u readback mismatch, disabling writes\n", d);
        return;
    }
    gPwr.lastVote[d] = idx;
    native_cpufreq_mhz[d] = khz / 1000u;
}

void worker(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "meizu21-power");
    IOSleep(3000);
    if (gPwr.enableThermal) initThermal();
    if (gPwr.enableDvfs) initDvfs();
    printf("[meizu21-power] ready: thermal=%u dvfs_domains=%u l3=%u\n",
           gPwr.enableThermal ? 1u : 0u, (unsigned)native_cpufreq_stage, gPwr.l3Ok ? 1u : 0u);

    uint64_t nextThermMs = 0;
    for (;;) {
        const uint64_t now = nowMs();
        const bool panelOff = (&native_legacy_panel_off &&
                               __atomic_load_n(&native_legacy_panel_off, __ATOMIC_ACQUIRE) != 0u);

        if (gPwr.enableThermal && now >= nextThermMs) {
            const int32_t mc = sampleTsensMax();
            native_thermal_max_mc = mc;
            gPwr.tier = meizu_thermal_tier_update(gPwr.tier, mc);
            native_thermal_tier = gPwr.tier;
            nextThermMs = now + (panelOff ? 4000u : 1000u);
        }

        if (gPwr.enableDvfs) {
            const uint32_t touch = &native_hid_input_events ? native_hid_input_events[6] : 0u;
            const uint32_t gpu = native_adreno_submit_count ? native_adreno_submit_count() : 0u;
            if (touch != gPwr.lastTouch || gpu != gPwr.lastGpu) {
                gPwr.lastTouch = touch;
                gPwr.lastGpu = gpu;
                gPwr.boostUntilMs = now + 300u;
            }
            const bool boost = !panelOff && (now < gPwr.boostUntilMs);
            /* Conservative busy proxy when idle-time helper isn't wired: 25% idle / 70% active UI. */
            const uint32_t busyPm = panelOff ? 0u : (boost ? 700u : 250u);
            for (unsigned d = 0; d < MEIZU_EPSS_DOMAINS; ++d) {
                if (!gPwr.domOk[d]) continue;
                uint32_t khz = 0;
                const uint32_t idx = meizu_epss_pick_index(&gPwr.lut[d], busyPm, panelOff ? 1 : 0,
                                                           boost ? 1 : 0, gPwr.tier, &khz);
                applyVote(d, idx, khz);
            }
            if (gPwr.l3Ok) {
                const uint32_t l3Pick = panelOff ? gPwr.l3Lut.idx[0]
                    : gPwr.l3Lut.idx[boost ? (gPwr.l3Lut.count - 1u) : (gPwr.l3Lut.count / 2u)];
                wr(gPwr.l3, kRegL3Vote, l3Pick);
            }
        }
        IOSleep(panelOff ? 500u : 40u);
    }
}

} // namespace

extern "C" void meizu_power_probe(void) {
    unsigned therm = 1, dvfs = 1;
    PE_parse_boot_argn("thermal", &therm, sizeof(therm));
    PE_parse_boot_argn("cpufreq", &dvfs, sizeof(dvfs));
    if (!therm && !dvfs) return;
    uint32_t exp = 0;
    if (!__atomic_compare_exchange_n(&gStarted, &exp, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    gPwr.enableThermal = (therm != 0u);
    gPwr.enableDvfs = (dvfs != 0u);
    thread_t th = nullptr;
    if (kernel_thread_start(worker, nullptr, &th) == KERN_SUCCESS) thread_deallocate(th);
}
