/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Shared SM8650 apps-RSC DRV2 lock and WCN7850 8-rail RPMh power-on for Meizu 21. */
#include "MeizuWcnPmu.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <string.h>

namespace {

constexpr uint32_t kRscTcsBase = 0xd00u;

IOLock *gRscLock;
volatile int32_t gRscLockInit;
bool gWcnPowered;
struct meizu_wcn_pmu_state gPmuState;

IOLock *ensureRscLock() {
    IOLock *lock = __atomic_load_n(&gRscLock, __ATOMIC_ACQUIRE);
    if (lock) return lock;
    IOLock *created = IOLockAlloc();
    IOLock *expected = nullptr;
    if (!__atomic_compare_exchange_n(&gRscLock, &expected, created, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        if (created) IOLockFree(created);
        return expected;
    }
    __atomic_store_n(&gRscLockInit, 1, __ATOMIC_RELEASE);
    return created;
}

inline void barrier() { __asm__ volatile("dsb sy" ::: "memory"); }

IOMemoryMap *mapMmio(uint64_t pa, uint32_t bytes) {
    IOMemoryDescriptor *d = IOMemoryDescriptor::withPhysicalAddress(pa, bytes, kIODirectionInOut);
    IOMemoryMap *m = d ? d->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(d);
    return m;
}

bool waitTcsDone(volatile uint32_t *tcsBase, const struct meizu_rsc_layout &layout, unsigned tcs) {
    const uint32_t bit = 1u << tcs;
    for (unsigned i = 0; i < 10000u; ++i) {
        if (tcsBase[layout.irq_status >> 2] & bit) return true;
        IODelay(10);
    }
    return false;
}

} // namespace

extern "C" void meizu_wcn_rsc_lock(int take) {
    IOLock *lock = ensureRscLock();
    if (!lock) return;
    if (take) IOLockLock(lock);
    else IOLockUnlock(lock);
}

static IOLock *gSmmuLock;
static volatile uint32_t gSmmuLockInit;
static IOLock *ensureSmmuLock() {
    IOLock *lock = __atomic_load_n(&gSmmuLock, __ATOMIC_ACQUIRE);
    if (lock) return lock;
    while (__atomic_exchange_n(&gSmmuLockInit, 1u, __ATOMIC_ACQUIRE) != 0u) IOSleep(1);
    lock = __atomic_load_n(&gSmmuLock, __ATOMIC_ACQUIRE);
    if (!lock) {
        lock = IOLockAlloc();
        __atomic_store_n(&gSmmuLock, lock, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&gSmmuLockInit, 0u, __ATOMIC_RELEASE);
    return lock;
}

extern "C" bool sm8550_apps_smmu_lock(void) {
    IOLock *lock = ensureSmmuLock();
    if (!lock) return false;
    IOLockLock(lock);
    return true;
}

extern "C" void sm8550_apps_smmu_unlock(void) {
    IOLock *lock = __atomic_load_n(&gSmmuLock, __ATOMIC_ACQUIRE);
    if (lock) IOLockUnlock(lock);
}

extern "C" bool sm8550_gcc_update32(volatile uint32_t *reg, uint32_t clear_mask, uint32_t set_mask) {
    if (!reg) return false;
    meizu_wcn_rsc_lock(1);
    const uint32_t v = (*reg & ~clear_mask) | set_mask;
    *reg = v;
    barrier();
    meizu_wcn_rsc_lock(0);
    return true;
}

extern "C" void native_tb321fu_rsc_lock(bool take) {
    meizu_wcn_rsc_lock(take ? 1 : 0);
}

extern "C" int tb321fu_llcc_set(int32_t) {
    return 0;
}

extern "C" int meizu_wcn_pmu_power_on(void) {
    meizu_wcn_rsc_lock(1);
    if (gWcnPowered) {
        meizu_wcn_rsc_lock(0);
        return 0;
    }

    IOMemoryMap *dbMap = mapMmio(MEIZU_WCN_CMD_DB_BASE, MEIZU_WCN_CMD_DB_BYTES);
    IOMemoryMap *rscMap = mapMmio(MEIZU_WCN_RSC_BASE, MEIZU_WCN_RSC_BYTES);
    if (!dbMap || !rscMap) {
        OSSafeReleaseNULL(dbMap);
        OSSafeReleaseNULL(rscMap);
        meizu_wcn_rsc_lock(0);
        return -1;
    }

    const uint8_t *db = reinterpret_cast<const uint8_t *>(dbMap->getVirtualAddress());
    volatile uint32_t *rsc = reinterpret_cast<volatile uint32_t *>(rscMap->getVirtualAddress());
    volatile uint32_t *tcsBase = rsc + (kRscTcsBase >> 2);

    const uint32_t drvId = rsc[0];
    const struct meizu_rsc_layout layout = meizu_wcn_rsc_layout(drvId);
    const unsigned found = meizu_wcn_resolve(db, MEIZU_WCN_CMD_DB_BYTES, &gPmuState);
    const unsigned tcs = 2u; /* Active-only TCS 2 under meizu_wcn_rsc_lock */
    const uint32_t tcsBit = 1u << tcs;
    const uint32_t tcsOff = (layout.tcs_stride * tcs) >> 2;

    unsigned enabled = 0;
    for (unsigned i = 0; i < MEIZU_WCN_RAIL_COUNT; ++i) {
        struct meizu_rpmh_write writes[18];
        const unsigned n = meizu_wcn_rail_writes(&gPmuState, i, &layout, tcs, writes, 18u);
        if (!n) {
            IOLog("meizu21-wcn-pmu: rail %s (%s) not found in cmd-db\n",
                  meizu_wcn_rails[i].resource, meizu_wcn_rails[i].node);
            continue;
        }
        const uint32_t irqEn = tcsBase[0];
        if (irqEn == UINT32_MAX) break;
        tcsBase[0] = irqEn | tcsBit;
        barrier();
        for (unsigned k = 0; k < n; ++k) {
            tcsBase[writes[k].offset >> 2] = writes[k].value;
            barrier();
        }
        bool ok = waitTcsDone(tcsBase, layout, tcs);
        if (ok) {
            for (unsigned w = 0; w < 500u && tcsBase[tcsOff + (layout.status >> 2)] != 1u; ++w) IODelay(10);
        }
        tcsBase[tcsOff + (layout.control >> 2)] = 1u << 16;
        struct meizu_rpmh_write fin[3];
        const unsigned fn = meizu_wcn_finish_writes(&layout, tcs, fin, 3u);
        for (unsigned k = 0; k < fn; ++k) {
            tcsBase[fin[k].offset >> 2] = fin[k].value;
            barrier();
        }
        tcsBase[tcsOff + (layout.wait_for_cmpl >> 2)] = 0u;
        tcsBase[0] = (tcsBase[0] & ~tcsBit) | (irqEn & tcsBit);
        barrier();
        if (ok) {
            gPmuState.rail[i].enabled = 1;
            enabled++;
        } else {
            IOLog("meizu21-wcn-pmu: rail %s timed out\n", meizu_wcn_rails[i].resource);
        }
    }
    gPmuState.rails_enabled = enabled;
    gWcnPowered = (enabled >= 7u);

    IOLog("meizu21-wcn-pmu: drv=%08x found=%u/%u enabled=%u/%u\n",
          drvId, found, (unsigned)MEIZU_WCN_RAIL_COUNT, enabled, (unsigned)MEIZU_WCN_RAIL_COUNT);

    OSSafeReleaseNULL(rscMap);
    OSSafeReleaseNULL(dbMap);
    meizu_wcn_rsc_lock(0);
    return gWcnPowered ? 0 : -2;
}
