// SPDX-License-Identifier: BSD-2-Clause-Patent
// Meizu 21 (M2461 / SM8650) physical Power / Volume Up / Volume Down observer via
// Qualcomm SPMI PMIC Arbiter v7 observer channel (read-only, zero PMIC writes).
// Hardware facts (verified against live running-fdt.dtb):
//   PMK8550 SID0 PON (ppid 0x013): RT bit 7 = Power, bit 6 = Volume Down (resin)
//   PM8550  SID1 GPIO6 (ppid 0x18d): RT bit 0 active-low = Volume Up
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>

namespace {
static void (*volatile gButtonSink)(void *, uint32_t) = nullptr;
static void *volatile gButtonSinkCtx = nullptr;
static volatile uint32_t gStarted = 0;
static volatile uint32_t gSpmiBusy = 0;

static IOMemoryMap *gCoreMap, *gConfigMap, *gObserverMap;
static uintptr_t gCore, gConfig, gObserver;
static unsigned gApidCount;
static int gPonApid = -1, gGpioApid = -1;

static uint32_t read32(uintptr_t base, unsigned off) {
    uint32_t v = *(volatile uint32_t *)(base + off);
    __asm__ volatile("dmb oshld" ::: "memory");
    return v;
}

static uintptr_t mapPhys(uint64_t pa, unsigned size, IOMemoryMap **out) {
    IODeviceMemory *d = IODeviceMemory::withRange(pa, size);
    *out = d ? d->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (d) d->release();
    return *out ? static_cast<uintptr_t>((*out)->getVirtualAddress()) : 0;
}

static int findApid(unsigned ppid) {
    int found = -1;
    for (unsigned i = 0; i < gApidCount; ++i) {
        uint32_t row = read32(gCore, 0x2000u + 4u * i);
        if (row && ((row >> 8) & 0xfffu) == ppid) {
            if (found < 0 || (read32(gConfig, 4u * i) & 7u) == 0u) found = static_cast<int>(i);
        }
    }
    return found;
}

static bool spmiReadByte(int apid, unsigned reg, uint8_t *value) {
    if (apid < 0 || static_cast<unsigned>(apid) >= gApidCount || !value) return false;
    while (__atomic_exchange_n(&gSpmiBusy, 1u, __ATOMIC_ACQUIRE)) IODelay(2);
    const unsigned offset = static_cast<unsigned>(apid) * 0x20u;
    const uint32_t cmd = (1u << 27) | ((reg & 0xffu) << 4);  // EXT_READL, 1 byte
    *(volatile uint32_t *)(gObserver + offset) = cmd;
    __asm__ volatile("dsb sy" ::: "memory");
    bool ok = false;
    for (unsigned n = 0; n < 1000u; ++n) {
        const uint32_t status = read32(gObserver, offset + 8u);
        if (status & 1u) {
            if (!(status & 14u)) {
                *value = static_cast<uint8_t>(read32(gObserver, offset + 0x18u));
                ok = true;
            }
            break;
        }
        IODelay(1);
    }
    __atomic_store_n(&gSpmiBusy, 0u, __ATOMIC_RELEASE);
    return ok;
}

// Mask bits match FuxiHidButtons.cpp: bit 1 = Power, bit 2 = Vol+, bit 3 = Vol-.
static bool sampleButtons(uint32_t *mask) {
    uint8_t pon = 0, gpio = 0;
    if (!spmiReadByte(gPonApid, 0x10u, &pon) || !spmiReadByte(gGpioApid, 0x10u, &gpio)) return false;
    *mask = ((pon & 0x80u) ? (1u << 1) : 0u) |
            ((gpio & 0x01u) ? 0u : (1u << 2)) |
            ((pon & 0x40u) ? (1u << 3) : 0u);
    return true;
}

static void publishMask(uint32_t mask) {
    void (*sink)(void *, uint32_t) = __atomic_load_n(&gButtonSink, __ATOMIC_ACQUIRE);
    void *ctx = __atomic_load_n(&gButtonSinkCtx, __ATOMIC_ACQUIRE);
    if (sink) sink(ctx, mask);
}

static void worker(void *, wait_result_t) {
    gCore = mapPhys(0x0c400000ULL, 0x3000u, &gCoreMap);
    gConfig = mapPhys(0x0c42d000ULL, 0x4000u, &gConfigMap);
    gObserver = mapPhys(0x0c440000ULL, 0x80000u, &gObserverMap);
    if (!gCore || !gConfig || !gObserver) {
        IOLog("meizu21-buttons: SPMI arbiter mapping failed\n");
        thread_terminate(current_thread());
        return;
    }
    const uint32_t version = read32(gCore, 0u);
    gApidCount = read32(gCore, 4u) & 0x7ffu;
    if (version < 0x70000000u || version >= 0x80000000u || !gApidCount || gApidCount > 1024u) {
        IOLog("meizu21-buttons: unsupported SPMI arbiter version=%#x apids=%u\n", version, gApidCount);
        thread_terminate(current_thread());
        return;
    }
    gPonApid = findApid(0x013u);
    gGpioApid = findApid(0x18du);
    uint8_t subtype = 0, type = 0, enable = 0;
    if (!spmiReadByte(gPonApid, 5u, &subtype) || subtype != 9u ||
        !spmiReadByte(gGpioApid, 4u, &type) || type != 0x10u ||
        !spmiReadByte(gGpioApid, 0x46u, &enable) || !(enable & 0x80u)) {
        IOLog("meizu21-buttons: PON/GPIO not ready apids=%d/%d st=%#x t=%#x en=%#x\n",
              gPonApid, gGpioApid, subtype, type, enable);
        thread_terminate(current_thread());
        return;
    }
    uint32_t stable = 0, candidate = 0, pending = 0;
    if (!sampleButtons(&stable)) {
        thread_terminate(current_thread());
        return;
    }
    candidate = stable;
    IOLog("meizu21-buttons: ready apids=%d/%d initial=%#x\n", gPonApid, gGpioApid, stable);
    bool failed = false;
    for (;;) {
        IOSleep(10);
        uint32_t current = 0;
        if (!sampleButtons(&current)) {
            bool recovered = false;
            for (unsigned retry = 0; retry < 8u && !recovered; ++retry) {
                IODelay(500);
                recovered = sampleButtons(&current);
            }
            if (!recovered) {
                if (!failed) {
                    failed = true;
                    stable = candidate = pending = 0;
                    publishMask(0);
                }
                IOSleep(50);
                continue;
            }
            failed = false;
            stable = candidate = current;
            pending = 0;
            publishMask(stable);
            continue;
        }
        if (current != candidate) {
            candidate = current;
            pending = 1;
            continue;
        }
        if (pending && ++pending >= 2u) {
            if (candidate != stable) {
                stable = candidate;
                publishMask(stable);
            }
            pending = 0;
        }
    }
}
}  // namespace

extern "C" {
void fuxi_buttons_set_sink(void (*sink)(void *, uint32_t), void *context) {
    __atomic_store_n(&gButtonSinkCtx, context, __ATOMIC_RELEASE);
    __atomic_store_n(&gButtonSink, sink, __ATOMIC_RELEASE);
}

// Strong no-op stub: arm64e.kernel static link forbids undefined weak_imports;
// buttons route exclusively through FuxiHidButtons (IOHIDEventService) to avoid duplicates.
void native_buttons_set_sink(void (*)(void *, uint32_t), void *) {}

void meizu_buttons_probe(void) {
    unsigned enabled = 0;
    PE_parse_boot_argn("buttons", &enabled, sizeof(enabled));
    if (enabled != 1u || __atomic_exchange_n(&gStarted, 1u, __ATOMIC_ACQ_REL)) return;
    thread_t thread = nullptr;
    if (kernel_thread_start(worker, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    } else {
        __atomic_store_n(&gStarted, 0u, __ATOMIC_RELEASE);
    }
}
}
