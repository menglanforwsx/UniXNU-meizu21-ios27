// SPDX-License-Identifier: BSD-2-Clause-Patent
// Meizu 21 (M2461 / SM8650) DSI0 command-mode DCS 0x51 backlight controller bridge
// for GopFramebuffer IOMFBBrightnessLevel (Q16 0..65536 -> DBV 0..4095).
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include "MeizuBacklightProtocol.h"

namespace {
static IOMemoryMap *gDsiMap = nullptr;
static uintptr_t gDsiBase = 0;
static IOLock *gDsiLock = nullptr;
static Meizu21DsiCommand gCmd = {};
static bool gReady = false;
static bool gDisplayOn = true;
static bool gPanelSleepEnabled = true;
static bool gPanelSleeping = false;
static uint32_t gSavedLevel = 1600u;
static uint32_t gAppliedLevel = ~0u;

static uint64_t nowUs(void) {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000ULL;
}

static uint32_t dsiRead(void *, unsigned off) {
    uint32_t v = *(volatile uint32_t *)(gDsiBase + off);
    __asm__ volatile("dmb oshld" ::: "memory");
    return v;
}

static void dsiWrite(void *, unsigned off, uint32_t v) {
    __asm__ volatile("dmb oshst" ::: "memory");
    *(volatile uint32_t *)(gDsiBase + off) = v;
    __asm__ volatile("dsb osh" ::: "memory");
}

static bool sendLevelLocked(uint32_t level) {
    if (!gReady || gCmd.failed) return false;
    if (level > HBL_MAX) level = HBL_MAX;
    if (level == gAppliedLevel) return true;
    uint64_t t = nowUs();
    if (!gCmd.brightness(level, t)) return false;
    for (unsigned i = 0; i < 60u; ++i) {
        int rc = gCmd.poll(nowUs());
        if (rc > 0) {
            gAppliedLevel = level;
            return true;
        }
        if (rc < 0) return false;
        IODelay(1000);
    }
    gCmd.failed = true;
    gCmd.pending = false;
    return false;
}
static bool sendDcsLocked(uint8_t cmd) {
    if (!gReady || gCmd.failed) return false;
    if (!gCmd.dcsShort(cmd, nowUs())) return false;
    for (unsigned i = 0; i < 60u; ++i) {
        int rc = gCmd.poll(nowUs());
        if (rc > 0) return true;
        if (rc < 0) return false;
        IODelay(1000);
    }
    gCmd.failed = true;
    gCmd.pending = false;
    return false;
}
}  // namespace

extern "C" {
volatile uint32_t sheng_power_mode = 0;
extern volatile uint32_t native_legacy_panel_off;

uint32_t sheng_power_read_mode(void) {
    return __atomic_load_n(&sheng_power_mode, __ATOMIC_ACQUIRE);
}

uint32_t sheng_backlight_lpm_scale(uint32_t level) {
    return level;
}

void meizu_backlight_probe(void) {
    unsigned enabled = 1;
    PE_parse_boot_argn("backlight", &enabled, sizeof(enabled));
    if (!enabled || gReady) return;
    IODeviceMemory *m = IODeviceMemory::withRange(0x0ae94000ULL, 0x1000u);
    gDsiMap = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (m) m->release();
    gDsiBase = gDsiMap ? static_cast<uintptr_t>(gDsiMap->getVirtualAddress()) : 0;
    if (!gDsiBase || (dsiRead(nullptr, 4u) & 5u) != 5u) {
        IOLog("meizu21-backlight: DSI0 command mode unavailable (base=%#lx)\n", (unsigned long)gDsiBase);
        return;
    }
    gDsiLock = IOLockAlloc();
    if (!gDsiLock) return;
    gCmd = {};
    gCmd.io = {nullptr, dsiRead, dsiWrite};
    unsigned ps = 1;
    PE_parse_boot_argn("panel-sleep", &ps, sizeof(ps));
    gPanelSleepEnabled = (ps != 0u);
    gReady = true;
    IOLog("meizu21-backlight: DSI0 0x0ae94000 DCS 0x51 ready (0..%u panel-sleep=%u)\n",
          HBL_MAX, gPanelSleepEnabled ? 1u : 0u);
}

IOReturn sheng_backlight_set_level(int32_t level_q16) {
    if (!gReady || !gDsiLock) return kIOReturnSuccess;
    if (level_q16 < 0) level_q16 = 0;
    if (level_q16 > HBL_SCALE) level_q16 = HBL_SCALE;
    const uint32_t level = meizu21BacklightLevel(static_cast<unsigned>(level_q16));
    IOLockLock(gDsiLock);
    if (level > 0u) gSavedLevel = level;
    const bool ok = sendLevelLocked(gDisplayOn ? level : 0u);
    IOLockUnlock(gDsiLock);
    return ok ? kIOReturnSuccess : kIOReturnIOError;
}

void meizu_backlight_display_power(bool on) {
    __atomic_store_n(&native_legacy_panel_off, on ? 0u : 1u, __ATOMIC_RELEASE);
    if (!gReady || !gDsiLock) return;
    IOLockLock(gDsiLock);
    gDisplayOn = on;
    if (on) {
        if (gPanelSleeping) {
            if (sendDcsLocked(0x11u)) { IOSleep(120); (void)sendDcsLocked(0x29u); }
            gPanelSleeping = false;
            gAppliedLevel = ~0u;
        }
        (void)sendLevelLocked(gSavedLevel);
    } else {
        (void)sendLevelLocked(0u);
        if (gPanelSleepEnabled && !gPanelSleeping) {
            if (sendDcsLocked(0x28u)) { IOSleep(20); if (sendDcsLocked(0x10u)) gPanelSleeping = true; }
        }
    }
    IOLockUnlock(gDsiLock);
}
}
