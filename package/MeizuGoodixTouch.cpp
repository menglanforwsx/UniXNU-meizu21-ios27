// SPDX-License-Identifier: BSD-2-Clause-Patent
// Meizu 21 (M2461 / SM8650) Goodix Berlin-D SPI multitouch bridge for iOS 27 ShengHidInput.
// Hardware facts (verified against live running-fdt.dtb): QUP1 SE4 0x00a90000,
// GPIOs 48(MISO)/49(MOSI)/50(CLK)/51(CS)/161(RESET)/162(IRQ), 1080x2340 @ 10 units/px.
// Requires UEFI PrepareTouchHandoff() to retain ldob12=1800mV, ldob9=2960mV and QUP1 SE4 clock.
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSSharedPtr.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include "Meizu21TouchGpio.h"
#include "Meizu21TouchProbe.h"
#include "MeizuGoodix.h"

extern "C" {
volatile uint32_t native_touch_seq;
volatile uint32_t native_touch_count;
volatile uint32_t native_touch_hid_reports;
volatile uint32_t native_touch_contacts;
volatile int native_touch_xs[12];
volatile int native_touch_ys[12];
volatile int native_touch_ids[12];
volatile int native_touch_last_x;
volatile int native_touch_last_y;
volatile uint32_t native_touch_irq_stats[4];
}

namespace {
static void (*volatile gTouchSink)(void *) = nullptr;
static void *volatile gTouchSinkCtx = nullptr;

static struct ht_probe gTouchProbe;
static uintptr_t gTouchGcc, gTouchSe, gTouchGpio[6];
static OSSharedPtr<IOMemoryMap> gTouchGccMap, gTouchSeMap, gTouchGpioMap[6];

static struct {
    uintptr_t pin[6], gpi;
    OSSharedPtr<IOMemoryMap> maps[6], gpiMap;
    uint32_t cfg[6], io[6];
    bool changed, started;
    unsigned stage, error, irqPolls, loops, irqLevel;
} ht;

static struct mg_touch meizuGoodix;
static int htWaitChannel;

static uintptr_t mapPhys(uint64_t physical, uint64_t length, OSSharedPtr<IOMemoryMap> &keep) {
    IODeviceMemory *memory = IODeviceMemory::withRange(physical, length);
    if (!memory) return 0;
    keep = OSSharedPtr<IOMemoryMap>(memory->map(kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
    memory->release();
    return keep ? static_cast<uintptr_t>(keep->getVirtualAddress()) : 0;
}

static uint32_t htRead(uintptr_t base, unsigned off) {
    uint32_t v = *(volatile uint32_t *)(base + off);
    __asm__ volatile("dmb oshld" ::: "memory");
    return v;
}

static void htPinWrite(unsigned index, unsigned offset, uint32_t value) {
    if (index >= 6 || (offset != 0 && offset != 4)) panic("MEIZU21 touch write boundary");
    *(volatile uint32_t *)(ht.pin[index] + offset) = value;
    __asm__ volatile("dsb osh" ::: "memory");
}

static void htWait(unsigned ms) {
    uint64_t deadline;
    clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
    (void)assert_wait_deadline(&htWaitChannel, THREAD_UNINT, deadline);
    thread_block(THREAD_CONTINUE_NULL);
}

static void htSet(unsigned pin, unsigned high) {
    if (pin != 1 && pin != 2 && pin != 3 && pin != 4) panic("MEIZU21 touch output boundary");
    htPinWrite(pin, 4, (htRead(ht.pin[pin], 4) & ~2u) | (high ? 2u : 0u));
}

static unsigned htSample(void) { return htRead(ht.pin[0], 4) & 1u; }
static void htPause(void) { IODelay(1); }
static const struct gg_bus htGpioBus = {htSet, htSample, htPause};

static int touchProbeRead32(void *, uint32_t physical, uint32_t *value) {
    if (!ht_probe_address_allowed(physical) || !value) return 0;
    uintptr_t base = 0;
    uint32_t offset = 0;
    if (physical >= 0x100000 && physical < 0x154000) {
        if (!gTouchGcc) gTouchGcc = mapPhys(0x100000, 0x54000, gTouchGccMap);
        base = gTouchGcc;
        offset = physical - 0x100000;
    } else if (physical >= 0xa90000 && physical < 0xa94000) {
        if (!gTouchSe) gTouchSe = mapPhys(0xa90000, 0x4000, gTouchSeMap);
        base = gTouchSe;
        offset = physical - 0xa90000;
    } else {
        for (unsigned i = 0; i < 6; i++) {
            uint32_t page = 0xf100000 + ht_gpio[i] * 0x1000;
            if (physical < page || physical > page + 4) continue;
            if (!gTouchGpio[i]) gTouchGpio[i] = mapPhys(page, 0x1000, gTouchGpioMap[i]);
            base = gTouchGpio[i];
            offset = physical - page;
            break;
        }
    }
    if (!base) return 0;
    *value = *(volatile uint32_t *)(base + offset);
    __asm__ volatile("dmb oshld" ::: "memory");
    return 1;
}

static void htRestore(void) {
    if (!ht.changed) return;
    htSet(3, 1);
    htSet(2, 0);
    for (unsigned i = 0; i < 6; i++) {
        htPinWrite(i, 4, ht.io[i]);
        htPinWrite(i, 0, ht.cfg[i]);
    }
    ht.changed = false;
}

static int htPrepare(void) {
    struct ht_probe_ops ops = {nullptr, touchProbeRead32};
    ht_probe_capture(&ops, &gTouchProbe);
    IOLog("meizu21-touch: probe result=%u reads=%u branch=%x se_fw=%x status=%x\n",
          gTouchProbe.result, gTouchProbe.completed_reads, gTouchProbe.branch,
          gTouchProbe.firmware, gTouchProbe.status);
    if (gTouchProbe.result != 0) return 20;
    if (((gTouchProbe.firmware >> 8) & 255) != 1 || (gTouchProbe.status & 0x1001) ||
        (gTouchProbe.dma_interface & 3) || (gTouchProbe.tx_fifo & 0xfffffff) ||
        (gTouchProbe.rx_fifo & 0x1ffffff)) {
        return 21;
    }
    ht.gpi = mapPhys(0xa00000, 0x60000, ht.gpiMap);
    if (!ht.gpi) return 22;
    for (unsigned n = 2; n <= 3; n++) {
        for (unsigned ch = 0; ch < 2; ch++) {
            unsigned off = 0x10000 + 0x4000 * n + 0x80 * ch;
            uint32_t cfg = htRead(ht.gpi, off), scratch = htRead(ht.gpi, off + 0x60);
            unsigned state = (cfg >> 20) & 15;
            if (cfg == 0xffffffffu || scratch == 0xffffffffu) return 23;
            if ((scratch & 15) == 4 && state != 0 && state != 1 && state != 3) return 24;
        }
    }
    for (unsigned i = 0; i < 6; i++) {
        ht.pin[i] = mapPhys(0xf100000 + ht_gpio[i] * 0x1000, 0x1000, ht.maps[i]);
        if (!ht.pin[i]) return 25;
        ht.cfg[i] = htRead(ht.pin[i], 0);
        ht.io[i] = htRead(ht.pin[i], 4);
        if (ht.cfg[i] == 0xffffffffu || !gg_pin_owned(ht.cfg[i])) return 26;
    }
    ht.stage = 2;
    ht.changed = true;
    htSet(1, 1);
    htSet(2, 0);
    htSet(3, 1);
    htSet(4, 1);
    for (unsigned i = 0; i < 6; i++) {
        bool output = (i != 0 && i != 5);
        uint32_t cfg = (ht.cfg[i] & ~0x3ffu) | (i < 4 ? (2u << 6) : 0u) | (output ? (1u << 9) : 0u);
        htPinWrite(i, 0, cfg);
        if (htRead(ht.pin[i], 0) != cfg) return 27;
    }
    htWait(50);
    htSet(4, 0);
    htWait(10);
    htSet(4, 1);
    htWait(200);
    return 0;
}

static int meizuSpi(void *, const uint8_t *tx, uint8_t *rx, unsigned bytes) {
    return gg_transfer(&htGpioBus, tx, rx, bytes);
}

static void meizuEventNoop(void *, const struct mg_event *) {}

static void publishSnapshot(bool forceClear) {
    uint32_t count = 0;
    const uint32_t seq = __atomic_load_n(&native_touch_seq, __ATOMIC_RELAXED);
    __atomic_store_n(&native_touch_seq, seq + 1u, __ATOMIC_RELEASE);
    __asm__ volatile("dmb ish" ::: "memory");
    if (!forceClear) {
        for (unsigned id = 0; id < MG_CONTACTS && count < 10u; ++id) {
            if (!(meizuGoodix.active & (1u << id))) continue;
            const uint32_t px = meizuGoodix.x[id];
            const uint32_t py = meizuGoodix.y[id];
            native_touch_ids[count] = static_cast<int>(id);
            native_touch_xs[count] = static_cast<int>(px * 30479u / 1079u);
            native_touch_ys[count] = static_cast<int>(py * 20319u / 2339u);
            native_touch_last_x = static_cast<int>(px);
            native_touch_last_y = static_cast<int>(py);
            ++count;
        }
    }
    native_touch_count = count;
    native_touch_contacts = count;
    __asm__ volatile("dmb ish" ::: "memory");
    __atomic_store_n(&native_touch_seq, seq + 2u, __ATOMIC_RELEASE);
    void (*sink)(void *) = __atomic_load_n(&gTouchSink, __ATOMIC_ACQUIRE);
    void *ctx = __atomic_load_n(&gTouchSinkCtx, __ATOMIC_ACQUIRE);
    if (sink) sink(ctx);
}

static int htRun(void) {
    ht.stage = 1;
    int error = htPrepare();
    if (error) return error;
    meizuGoodix.bus = {nullptr, meizuSpi, meizuEventNoop};
    ht.stage = 3;
    error = mg_probe(&meizuGoodix);
    IOLog("meizu21-touch: goodix probe=%d report=%#x cmd=%#x sensor=%ux%u\n",
          error, meizuGoodix.report_address, meizuGoodix.command_address,
          meizuGoodix.max_x, meizuGoodix.max_y);
    if (error) return 100 + error;
    ht.stage = 4;
    unsigned failures = 0;
    unsigned lastFrames = meizuGoodix.frames;
    for (;;) {
        htWait(8);
        ht.loops++;
        ht.irqLevel = htRead(ht.pin[5], 4) & 1u;
        if (ht.irqLevel && (ht.loops & 1u)) continue;
        if (!ht.irqLevel) {
            ht.irqPolls++;
            native_touch_irq_stats[1] = ht.irqPolls;
        }
        error = mg_poll(&meizuGoodix);
        if (error) {
            native_touch_irq_stats[2] = meizuGoodix.bad;
            if (error == MG_BUS_READ || error == MG_BUS_ACK) {
                if (++failures == 16) return 200 + error;
            } else {
                failures = 0;
            }
            continue;
        }
        failures = 0;
        if (meizuGoodix.frames != lastFrames) {
            lastFrames = meizuGoodix.frames;
            publishSnapshot(false);
        }
    }
}

static void htThread(void *, wait_result_t) {
    htWait(500);
    int error = htRun();
    ht.error = static_cast<unsigned>(error);
    publishSnapshot(true);
    htRestore();
    IOLog("meizu21-touch: stopped=%d; GUI continues\n", error);
    thread_terminate(current_thread());
}
}  // namespace

extern "C" {
void native_touch_set_sink(void (*sink)(void *), void *ctx) {
    __atomic_store_n(&gTouchSinkCtx, ctx, __ATOMIC_RELEASE);
    __atomic_store_n(&gTouchSink, sink, __ATOMIC_RELEASE);
}

void native_touch_probe(void) {
    unsigned enabled = 0;
    PE_parse_boot_argn("meizu_goodix", &enabled, sizeof(enabled));
    if (enabled != 1u || __atomic_exchange_n(&ht.started, true, __ATOMIC_ACQ_REL)) return;
    thread_t thread = nullptr;
    if (kernel_thread_start(htThread, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    } else {
        ht.started = false;
    }
}
}
