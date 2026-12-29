// SPDX-License-Identifier: BSD-2-Clause-Patent
// Meizu 21 ICS RT6010 linear motor haptics driver wired to NativeIOA2Audio Actuator.
// Bit-banged I2C 0x5f on TLMM GPIO 56 (SDA) / GPIO 57 (SCL) + EN GPIO 6 (no GENI/DMA needed).
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" {
#include "MeizuRt6010.h"
#include "MeizuAddonUfs.h"
#include "NativeIOA2Audio.h"
}

extern "C" {
volatile uint32_t native_haptics_stats[12];
}

namespace {

constexpr uint64_t kTlmmBase = 0x0f100000ULL;
constexpr unsigned kRingCap = 128u;

struct HapticsCtx {
    IOMemoryMap *maps[3];
    uintptr_t pin[3];
    uint32_t run[3];
    MeizuRt6010State rt;
    uint8_t ring[kRingCap];
    volatile uint32_t head;
    volatile uint32_t tail;
    volatile uint32_t cancelReq;
    volatile uint32_t started;
    volatile uint32_t wakeSeq;
    uint32_t phase;
    uint32_t nacks;
    uint32_t plays;
};

HapticsCtx gHap;

enum { kPinEn = 0, kPinSda = 1, kPinScl = 2 };

inline uint32_t rd32(uintptr_t b, unsigned o) {
    uint32_t v = *reinterpret_cast<volatile uint32_t *>(b + o);
    __asm__ volatile("dmb oshld" ::: "memory");
    return v;
}
inline void wr32(uintptr_t b, unsigned o, uint32_t v) {
    *reinterpret_cast<volatile uint32_t *>(b + o) = v;
    __asm__ volatile("dsb osh" ::: "memory");
}

void pinLow(unsigned i) {
    wr32(gHap.pin[i], 4u, rd32(gHap.pin[i], 4u) & ~2u);
    wr32(gHap.pin[i], 0u, gHap.run[i] | (1u << 9));
}
void pinRelease(unsigned i) { wr32(gHap.pin[i], 0u, gHap.run[i] & ~(1u << 9)); }
unsigned pinSample(unsigned i) { return rd32(gHap.pin[i], 4u) & 1u; }
void sclHigh() {
    pinRelease(kPinScl);
    for (unsigned n = 0; n < 100u && !pinSample(kPinScl); ++n) IODelay(1);
}
void i2cStart() { pinRelease(kPinSda); sclHigh(); IODelay(3); pinLow(kPinSda); IODelay(3); pinLow(kPinScl); IODelay(3); }
void i2cStop()  { pinLow(kPinSda); IODelay(3); sclHigh(); IODelay(3); pinRelease(kPinSda); IODelay(3); }

bool i2cSend(uint8_t b) {
    for (unsigned i = 0; i < 8u; ++i) {
        if (b & 0x80u) pinRelease(kPinSda); else pinLow(kPinSda);
        b = (uint8_t)(b << 1);
        IODelay(3); sclHigh(); IODelay(3); pinLow(kPinScl);
    }
    pinRelease(kPinSda); IODelay(3); sclHigh(); IODelay(3);
    const bool ack = !pinSample(kPinSda);
    pinLow(kPinScl); IODelay(3);
    return ack;
}

uint8_t i2cRecv(bool ack) {
    uint8_t v = 0;
    pinRelease(kPinSda);
    for (unsigned i = 0; i < 8u; ++i) {
        IODelay(3); sclHigh(); IODelay(3);
        v = (uint8_t)((v << 1) | pinSample(kPinSda));
        pinLow(kPinScl);
    }
    if (ack) pinLow(kPinSda); else pinRelease(kPinSda);
    IODelay(3); sclHigh(); IODelay(3); pinLow(kPinScl); pinRelease(kPinSda);
    return v;
}

int ioWriteBulk(void *, uint8_t reg, const uint8_t *d, unsigned n) {
    i2cStart();
    if (!i2cSend((MEIZU_RT6010_I2C_ADDR << 1) | 0u) || !i2cSend(reg)) {
        i2cStop(); gHap.nacks++; return -1;
    }
    for (unsigned i = 0; i < n; ++i) {
        if (!i2cSend(d[i])) { i2cStop(); gHap.nacks++; return -2; }
    }
    i2cStop();
    return 0;
}

int ioReadReg(void *, uint8_t reg, uint8_t *val) {
    i2cStart();
    if (!i2cSend((MEIZU_RT6010_I2C_ADDR << 1) | 0u) || !i2cSend(reg)) {
        i2cStop(); gHap.nacks++; return -1;
    }
    i2cStart();
    if (!i2cSend((MEIZU_RT6010_I2C_ADDR << 1) | 1u)) {
        i2cStop(); gHap.nacks++; return -2;
    }
    *val = i2cRecv(false);
    i2cStop();
    return 0;
}

void ioDelayUs(void *, unsigned us) {
    if (us >= 1000u) IOSleep(us / 1000u);
    else IODelay(us);
}

const MeizuRt6010Io kRtIo = {nullptr, ioReadReg, ioWriteBulk, ioDelayUs};

int shouldStopCb(void *) {
    return __atomic_load_n(&gHap.cancelReq, __ATOMIC_ACQUIRE) != 0u ? 1 : 0;
}

bool mapPins() {
    static const unsigned kGpios[3] = {MEIZU_RT6010_GPIO_EN, MEIZU_RT6010_GPIO_SDA, MEIZU_RT6010_GPIO_SCL};
    for (unsigned i = 0; i < 3u; ++i) {
        IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(
            kTlmmBase + (uint64_t)kGpios[i] * 0x1000ULL, 0x1000u, kIODirectionInOut);
        gHap.maps[i] = md ? md->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(md);
        if (!gHap.maps[i]) return false;
        gHap.pin[i] = static_cast<uintptr_t>(gHap.maps[i]->getVirtualAddress());
        const uint32_t orig = rd32(gHap.pin[i], 0u);
        if (orig == 0xffffffffu) return false;
        gHap.run[i] = (orig & ~0x3ffu) | (2u << 6) | ((i == kPinEn) ? (1u << 9) : 3u);
    }
    /* Reset pulse on GPIO 6 (active high enable). */
    wr32(gHap.pin[kPinEn], 4u, rd32(gHap.pin[kPinEn], 4u) & ~2u);
    wr32(gHap.pin[kPinEn], 0u, gHap.run[kPinEn]);
    IOSleep(3);
    wr32(gHap.pin[kPinEn], 4u, rd32(gHap.pin[kPinEn], 4u) | 2u);
    IOSleep(5);
    pinRelease(kPinSda);
    pinRelease(kPinScl);
    IOSleep(1);
    return true;
}

void wakeWorker() {
    __atomic_fetch_add(&gHap.wakeSeq, 1u, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&gHap.wakeSeq);
}

void hapWorker(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "meizu21-rt6010");
    if (!mapPins()) {
        native_haptics_stats[0] = 90u;
        return;
    }
    uint8_t *cfg = nullptr;
    size_t cfgLen = 0;
    (void)meizu21_addon_extract("firmware/haptics/haptic_config.bin", &cfg, &cfgLen);
    const int e = meizu_rt6010_init(&kRtIo, &gHap.rt, cfg, cfgLen);
    if (cfg) meizu21_addon_free(cfg, cfgLen);
    native_haptics_stats[1] = gHap.rt.chip_id;
    native_haptics_stats[2] = gHap.rt.efuse;
    native_haptics_stats[3] = gHap.nacks;
    if (e != 0) {
        native_haptics_stats[0] = (uint32_t)(100 - e);
        printf("[meizu21-haptics] RT6010 init failed e=%d id=%#x nacks=%u\n", e, gHap.rt.chip_id, gHap.nacks);
        return;
    }
    native_haptics_stats[0] = 3u;
    printf("[meizu21-haptics] RT6010 ready id=%#x efuse=%#x oem_cfg=%u\n",
           gHap.rt.chip_id, gHap.rt.efuse, gHap.rt.has_oem_cfg);

    static uint8_t rtpBuf[1024];
    for (;;) {
        const uint32_t seen = __atomic_load_n(&gHap.wakeSeq, __ATOMIC_ACQUIRE);
        if (__atomic_exchange_n(&gHap.cancelReq, 0u, __ATOMIC_ACQ_REL)) {
            __atomic_store_n(&gHap.head, __atomic_load_n(&gHap.tail, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
            (void)meizu_rt6010_stop(&kRtIo);
        }

        unsigned total = 0;
        while (total + 62u <= sizeof(rtpBuf)) {
            const uint32_t h = __atomic_load_n(&gHap.head, __ATOMIC_ACQUIRE);
            const uint32_t t = __atomic_load_n(&gHap.tail, __ATOMIC_ACQUIRE);
            if (h == t) break;
            const uint8_t amp = gHap.ring[h % kRingCap];
            __atomic_store_n(&gHap.head, h + 1u, __ATOMIC_RELEASE);
            if (amp == 0u && total == 0u) continue;
            total += meizu_rt6010_synth_bucket(amp, &gHap.phase, rtpBuf + total, (unsigned)(sizeof(rtpBuf) - total));
        }
        if (total > 0u) {
            if (meizu_rt6010_play_rtp(&kRtIo, rtpBuf, total, shouldStopCb, nullptr) == 0) {
                gHap.plays++;
                native_haptics_stats[4] = gHap.plays;
            }
            native_haptics_stats[3] = gHap.nacks;
            continue;
        }
        assert_wait((event_t)&gHap.wakeSeq, THREAD_UNINT);
        if (__atomic_load_n(&gHap.wakeSeq, __ATOMIC_ACQUIRE) != seen) clear_wait(current_thread(), THREAD_AWAKENED);
        else thread_block(THREAD_CONTINUE_NULL);
    }
}

int actStart(void *) {
    if (__atomic_load_n(&gHap.started, __ATOMIC_ACQUIRE)) return 0;
    return -1;
}

void actResetCancel(void *) {
    __atomic_store_n(&gHap.cancelReq, 0u, __ATOMIC_RELEASE);
}

void actEnqueue(void *, uint8_t amp) {
    if (!gHap.rt.ready) return;
    const uint32_t t = __atomic_load_n(&gHap.tail, __ATOMIC_ACQUIRE);
    const uint32_t h = __atomic_load_n(&gHap.head, __ATOMIC_ACQUIRE);
    if ((t - h) < kRingCap) {
        gHap.ring[t % kRingCap] = amp;
        __atomic_store_n(&gHap.tail, t + 1u, __ATOMIC_RELEASE);
        if (amp > 0u) wakeWorker();
    }
}

void actCancel(void *) {
    __atomic_store_n(&gHap.cancelReq, 1u, __ATOMIC_RELEASE);
    wakeWorker();
}

const NativeIOA2ActuatorOps kActOps = {nullptr, actStart, actResetCancel, actEnqueue, actCancel};

} // namespace

extern "C" const NativeIOA2ActuatorOps *meizu_rt6010_actuator_ops(void) {
    return __atomic_load_n(&gHap.started, __ATOMIC_ACQUIRE) ? &kActOps : nullptr;
}

extern "C" void meizu_haptics_probe(void) {
    unsigned enabled = 1;
    PE_parse_boot_argn("haptics", &enabled, sizeof(enabled));
    if (!enabled) return;
    uint32_t exp = 0;
    if (!__atomic_compare_exchange_n(&gHap.started, &exp, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    thread_t th = nullptr;
    if (kernel_thread_start(hapWorker, nullptr, &th) == KERN_SUCCESS) thread_deallocate(th);
    else __atomic_store_n(&gHap.started, 0u, __ATOMIC_RELEASE);
}
