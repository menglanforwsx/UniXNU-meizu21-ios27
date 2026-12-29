// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure-kernel stereo audio backend for Meizu 21 (M2461, SM8650):
//   - NativeIOA2Audio (V57AP 24A446 IOAudio2Device: Speaker stereo + Receiver mono -> CoreAudio)
//   - Dual Cirrus Logic CS35L43 smart amps on QUP2 SE2 (i2c@888000, GPIO 8/9 func 1):
//       0x40 (RCV, reset GPIO 175) = I2S Left, 0x41 (SPK, reset GPIO 164) = I2S Right
//   - SM8650 ADSP AudioReach GPR playback over SEC_MI2S (GPIO 121..124 func 1, 48 kHz 16-bit 2ch)
//   - Low-DRAM DMA pool at 0xd5200000 (64 KiB) + FastRPC audiopd at 0xd5210000 (4 KiB) in D230 DRAM 3
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSSharedPtr.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <kern/sched.h>
#include <mach/mach_time.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" {
#include "ShengAdsp.h"
#include "ShengGpr.h"
#include "ShengAudioReach.h"
#include "GeniI2c.h"
#include "SmmuBypass.h"
#include "MeizuCs35l43.h"
#include "MeizuWcnPmu.h"
#include "NativeIOA2Audio.h"
}
#include "AppsSmmuLock.h"

extern "C" kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void *parameter, integer_t priority, thread_t *new_thread);
extern "C" ShengAdspChannel *sheng_adsp_channel(const char *, uint32_t, uint32_t, int, const ShengAdspClient *, void *);
extern "C" int sheng_adsp_send(ShengAdspChannel *, const void *, uint32_t);
extern "C" void meizu_wcn_rsc_lock(int take);
extern "C" int meizu_wcn_pmu_power_on(void);
extern "C" const NativeIOA2ActuatorOps *meizu_rt6010_actuator_ops(void) __attribute__((weak_import));

extern "C" {
volatile int32_t native_audio_stats[16];
volatile int32_t native_audio_service[10];
volatile int32_t native_audio_passed;
volatile uint32_t native_audio_amps[MEIZU_CS35L43_COUNT][4];
volatile uint64_t native_audio_pa;
volatile int32_t native_mic_stats[16];
volatile int32_t native_mic_capture[8];
volatile uint32_t sheng_audio_mic_active;
extern unsigned long gPhysBase, gPhysSize;
}

namespace {
constexpr uint32_t kIntentSize = 512, kIntentCount = 20, kRing = 64, kMessage = 256;
constexpr uint32_t kPort = 0x2001;
constexpr uint32_t kRate = NATIVE_IOA2_RATE;
constexpr uint32_t kChannels = 2u;
constexpr uint32_t kPeriodFrames = 480u;      // 10 ms @ 48 kHz
constexpr uint32_t kPeriodBytes = kPeriodFrames * kChannels * 2u;
constexpr uint32_t kReadLagFrames = 1440u;    // 30 ms steady read lag behind CoreAudio write frontier
constexpr uint32_t kSlots = 12u;
constexpr uint32_t kBufferBytes = 64u * 1024u;
constexpr uint32_t kInFlight = 6u;
constexpr uint32_t kKeepMs = 5000u;

// SM8650 Meizu 21 verified hardware addresses (live DTS + gcc-sm8650.c + pinctrl-sm8650.c)
constexpr uint64_t kGcc = 0x00100000ULL, kTlmm = 0x0f100000ULL;
constexpr uint64_t kSeQup2Se2 = 0x00888000ULL, kSeSize = 0x4000ULL;
constexpr uint32_t kGpll0Enable = 0x52020u, kGpll0Mode = 0x0u;
constexpr uint32_t kVoteQup2 = 0x52010u, kVoteQup2Se2Bits = 0x4fu; // wrap2 core/core2x/m_ahb/s_ahb + s2
constexpr uint32_t kHalts[] = {0x2328cu, 0x23290u, 0x23294u, 0x232a4u, 0x1e274u};
constexpr uint32_t kRcgQup2Se2 = 0x1e280u;
constexpr unsigned kI2sPins[] = {121u, 122u, 123u, 124u};   // i2s1_{sck,data0,ws,data1} = func 1
constexpr unsigned kI2cPins[] = {8u, 9u};                    // qup2_se2_{l0,l1} = func 1
constexpr unsigned kResetPins[] = {MEIZU_CS35L43_RST_GPIO_RCV, MEIZU_CS35L43_RST_GPIO_SPK};
constexpr uint16_t kStreams[] = {0x1001u, 0x1081u, 0x1061u};
constexpr uint32_t kSclCounters = (5u << 20) | (11u << 10) | 22u, kClkCfg = (2u << 4) | 1u;
// D230 DRAM 3 (0xd5100000..0xd8000000): unreserved plain low-4GiB DRAM in Meizu 21 MemoryMapLib.c.
constexpr uint64_t kLowBuffer = 0xd5200000ULL;
constexpr uint64_t kRpcPa = 0xd5210000ULL;
constexpr uint32_t kArClkSecI2sIbit = 0x102u;

struct Region { OSSharedPtr<IOMemoryMap> keep; uintptr_t va = 0; };
bool mapRegion(uint64_t phys, uint64_t length, Region &region, IOOptionBits cache = kIOMapInhibitCache) {
    const uint64_t granule = PAGE_SIZE;
    const uint64_t offset = phys & (granule - 1u);
    const uint64_t span = (length + offset + granule - 1u) & ~(granule - 1u);
    IODeviceMemory *memory = IODeviceMemory::withRange(phys - offset, span);
    if (!memory) return false;
    region.keep = OSSharedPtr<IOMemoryMap>(memory->map(kIOMapAnywhere | cache), OSNoRetain);
    memory->release();
    region.va = region.keep ? static_cast<uintptr_t>(region.keep->getVirtualAddress() + offset) : 0;
    return region.va != 0;
}
uint32_t rd32(uintptr_t base, uint32_t reg) { return *reinterpret_cast<volatile uint32_t *>(base + reg); }
void wr32(uintptr_t base, uint32_t reg, uint32_t value) {
    *reinterpret_cast<volatile uint32_t *>(base + reg) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}
void cacheClean(const void *p, size_t len) {
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const size_t line = 4u << ((ctr >> 16) & 15);
    for (uintptr_t a = reinterpret_cast<uintptr_t>(p) & ~(line - 1), end = reinterpret_cast<uintptr_t>(p) + len; a < end; a += line)
        __asm__ volatile("dc cvac, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}
void zeroDevice(volatile uint8_t *dst, size_t len) {
    for (; len && ((uintptr_t)dst & 7); --len) *dst++ = 0;
    for (; len >= 8; len -= 8, dst += 8) *reinterpret_cast<volatile uint64_t *>(dst) = 0;
    for (; len; --len) *dst++ = 0;
    __asm__ volatile("dsb sy" ::: "memory");
}
void copyToDevice(volatile uint8_t *dst, const void *srcPtr, size_t len) {
    const uint8_t *src = static_cast<const uint8_t *>(srcPtr);
    for (; len && ((uintptr_t)dst & 7); --len) *dst++ = *src++;
    for (; len >= 8; len -= 8, dst += 8, src += 8) {
        uint64_t word;
        memcpy(&word, src, sizeof word);
        *reinterpret_cast<volatile uint64_t *>(dst) = word;
    }
    for (; len; --len) *dst++ = *src++;
}
uint32_t ioRd(void *ctx, uint32_t reg) { return rd32(reinterpret_cast<uintptr_t>(ctx), reg); }
void ioWr(void *ctx, uint32_t reg, uint32_t value) { wr32(reinterpret_cast<uintptr_t>(ctx), reg, value); }
uint32_t smmuRd(void *ctx, unsigned o) { return rd32(reinterpret_cast<uintptr_t>(ctx), o); }
void smmuWr(void *ctx, unsigned o, uint32_t v) { wr32(reinterpret_cast<uintptr_t>(ctx), o, v); }
uint64_t nowMs() { uint64_t ns; absolutetime_to_nanoseconds(mach_absolute_time(), &ns); return ns / 1000000; }
void fail(int step) { native_audio_stats[0] = -step; }
void stage(int step) { native_audio_stats[0] = step; }

uint64_t dfsLevelHz(uint32_t cfg, uint32_t mreg, uint32_t nreg) {
    const unsigned src = (cfg >> 8) & 7u, mode = (cfg >> 12) & 3u, hid = cfg & 0x1fu;
    uint64_t rate = src == 0u ? 19200000ULL : (src == 1u ? 600000000ULL : (src == 6u ? 300000000ULL : 0ULL));
    if (hid) { rate *= 2ULL; rate /= (hid + 1u); }
    if (mode) {
        const uint32_t m = mreg & 0xffffu;
        const uint32_t n = ((~nreg) & 0xffffu) + m;
        if (n) { rate *= m; rate /= n; }
    }
    return rate;
}

struct Audio {
    Region gccLow, gcc1e, gcc23, gccVote, smmu, se;
    Region pins[8];
    unsigned pinCount;
    Region resetPins[MEIZU_CS35L43_COUNT];
    GeniI2c bus;
    MeizuCs35l43Ctrl amps;
    NativeIOA2SharedState *ioa2;
    Region low;
    uint8_t *bufferVa;
    uint64_t bufferPa;
    uint64_t dspAddr;
    ShengAdspChannel *channel;
    IOLock *lock;
    IOSimpleLock *ringLock;
    struct { uint32_t length; uint64_t host; uint8_t data[kMessage]; } ring[kRing];
    uint32_t ringHead, ringCount, token, handle;
    volatile uint32_t up;
    volatile uint32_t wakeSeq;
    volatile uint32_t serving;
    uint32_t mode;
    bool running, statusRead, wantOutput, dmaLatched, fadeInPending, fadeOutPending;
    bool micReady, capturing;
    uint32_t activeRoute, outActiveEpoch, inActiveEpoch, pacedStreak;
    uint64_t outAnchorHost, inAnchorHost, lastWriteDoneHost, pacedMinTicks;
    uint64_t next, done, first, readPos, stopAsked;
    uint64_t capNext, capDone, capPos;
    uint32_t inFlight, capInFlight;
    uint32_t capTokens[8];
};
Audio *gAudioPtr;
#define gAudio (*gAudioPtr)

void wakeLoop() {
    if (!gAudioPtr) return;
    __atomic_fetch_add(&gAudio.wakeSeq, 1u, __ATOMIC_ACQ_REL);
    thread_wakeup((event_t)&gAudio.ringCount);
}
void dspState(void *, int up) {
    __atomic_store_n(&gAudio.up, up ? 1u : 0u, __ATOMIC_RELEASE);
    wakeLoop();
}
void dspReceive(void *, const uint8_t *data, uint32_t length) {
    const uint64_t rxHost = mach_absolute_time();
    IOSimpleLockLock(gAudio.ringLock);
    if (gAudio.ringCount < kRing) {
        auto &slot = gAudio.ring[(gAudio.ringHead + gAudio.ringCount) % kRing];
        slot.length = length < kMessage ? length : kMessage;
        slot.host = rxHost;
        memcpy(slot.data, data, slot.length);
        gAudio.ringCount++;
    }
    IOSimpleLockUnlock(gAudio.ringLock);
    thread_wakeup((event_t)&gAudio.ringCount);
}

bool nextAnswer(ArAnswer &a, uint32_t ms, const uint32_t *seenWake = nullptr, uint64_t *outHost = nullptr) {
    const uint64_t end = nowMs() + ms;
    for (;;) {
        uint8_t data[kMessage];
        uint32_t length = 0;
        uint64_t rxHost = 0;
        IOSimpleLockLock(gAudio.ringLock);
        if (gAudio.ringCount) {
            auto &slot = gAudio.ring[gAudio.ringHead];
            length = slot.length;
            rxHost = slot.host;
            memcpy(data, slot.data, length);
            gAudio.ringHead = (gAudio.ringHead + 1u) % kRing;
            gAudio.ringCount--;
        }
        IOSimpleLockUnlock(gAudio.ringLock);
        if (length) {
            if (ar_parse(data, length, &a) == ArBad) continue;
            native_audio_stats[2] = native_audio_stats[2] + 1;
            native_audio_stats[12] = (int32_t)a.opcode;
            if (outHost) *outHost = rxHost ? rxHost : mach_absolute_time();
            return true;
        }
        if (seenWake && __atomic_load_n(&gAudio.wakeSeq, __ATOMIC_ACQUIRE) != *seenWake) return false;
        const uint64_t now = nowMs();
        if (now >= end) return false;
        uint64_t deadline;
        clock_interval_to_deadline((uint32_t)(end - now), kMillisecondScale, &deadline);
        assert_wait_deadline((event_t)&gAudio.ringCount, THREAD_UNINT, deadline);
        IOSimpleLockLock(gAudio.ringLock);
        const bool pending = (gAudio.ringCount != 0u) ||
            (seenWake && __atomic_load_n(&gAudio.wakeSeq, __ATOMIC_ACQUIRE) != *seenWake);
        IOSimpleLockUnlock(gAudio.ringLock);
        if (pending) clear_wait(current_thread(), THREAD_AWAKENED);
        else (void)thread_block(THREAD_CONTINUE_NULL);
        if (seenWake && __atomic_load_n(&gAudio.wakeSeq, __ATOMIC_ACQUIRE) != *seenWake) return false;
    }
}

bool sendPkt(const uint8_t *packet, uint32_t length) {
    return length && gAudio.channel && sheng_adsp_send(gAudio.channel, packet, length) == 0;
}

void handle(const ArAnswer &a, uint64_t rxHost);
bool command(uint32_t length, const uint8_t *packet, uint32_t opcode) {
    if (!sendPkt(packet, length)) return false;
    ArAnswer a;
    uint64_t rxHost = 0;
    const uint64_t end = nowMs() + 2000;
    while (nowMs() < end) {
        if (!nextAnswer(a, 2000, nullptr, &rxHost)) break;
        if (a.opcode == AR_OP_MEM_MAP_DONE && opcode == AR_OP_MEM_MAP) {
            gAudio.handle = a.handle;
            native_audio_stats[3] = (int32_t)a.handle;
            return true;
        }
        if (a.opcode == GPR_OP_BASIC_RESULT && a.result_opcode == opcode) {
            native_audio_stats[1] = (int32_t)a.status;
            return a.status == 0;
        }
        if ((a.opcode == AR_OP_PRM_REQUEST_DONE && opcode == AR_OP_PRM_REQUEST) ||
            (a.opcode == AR_OP_PRM_RELEASE_DONE && opcode == AR_OP_PRM_RELEASE)) {
            return a.status == 0;
        }
        if (gAudio.serving && a.opcode == AR_OP_WRITE_DONE) {
            handle(a, rxHost);
            native_audio_passed = native_audio_passed + 1;
        }
    }
    native_audio_stats[1] = -60;
    return false;
}

void recoverBus() {
    const uintptr_t se = gAudio.se.va;
    auto waitBit = [se](uint32_t bit) {
        for (unsigned i = 0; i < 500; ++i) { if (rd32(se, GENI_M_IRQ_STATUS) & bit) return true; IODelay(20); }
        return false;
    };
    wr32(se, GENI_M_CMD_CTRL, GENI_CMD_CTRL_CANCEL);
    if (!waitBit(GENI_M_CMD_CANCEL)) {
        wr32(se, GENI_M_CMD_CTRL, GENI_CMD_CTRL_ABORT);
        (void)waitBit(GENI_M_CMD_ABORT);
    }
    wr32(se, GENI_M_IRQ_CLEAR, 0xffffffffu);
    gAudio.bus.phase = GeniIdle;
}

int cs35I2cXfer(void *, uint8_t addr, const uint8_t *tx, uint32_t txLen, uint8_t *rx, uint32_t rxLen) {
    GeniI2c &g = gAudio.bus;
    g.address = addr;
    const int started = rxLen ? geni_i2c_start_read_bytes(&g, tx, txLen, rxLen)
                              : geni_i2c_start_write_bytes(&g, tx, txLen);
    if (started) return -1;
    for (int stageLeft = 3; stageLeft > 0; ) {
        for (unsigned i = 0; i < 1000; ++i) {
            const int r = geni_i2c_poll(&g);
            if (r == GeniDone) {
                if (rx && rxLen) {
                    for (uint32_t b = 0; b < rxLen && b < 4u; ++b)
                        rx[b] = static_cast<uint8_t>((g.rx >> (b * 8u)) & 0xffu);
                }
                return 0;
            }
            if (r == GeniFailed) {
                native_audio_stats[13] = native_audio_stats[13] + 1;
                recoverBus();
                return -1;
            }
            IODelay(20);
        }
        if (geni_i2c_timeout(&g) != GeniPending) break;
        --stageLeft;
    }
    native_audio_stats[13] = native_audio_stats[13] + 1;
    recoverBus();
    return -1;
}

int cs35GpioSet(void *, uint32_t gpio, bool high) {
    for (unsigned i = 0; i < MEIZU_CS35L43_COUNT; ++i) {
        if (gpio == kResetPins[i] && gAudio.resetPins[i].va) {
            wr32(gAudio.resetPins[i].va, 4, high ? (1u << 1) : 0u);
            return 0;
        }
    }
    return -1;
}
void cs35DelayMs(void *, uint32_t ms) { IOSleep(ms); }

bool setupBuffer() {
    uint64_t pa = kLowBuffer;
    PE_parse_boot_argn("audio-pa", &pa, sizeof pa);
    if ((pa & 0xfff) || pa + kBufferBytes > 0x100000000ULL) return false;
    if (pa < gPhysBase + gPhysSize && gPhysBase < pa + kBufferBytes) return false;
    if (!mapRegion(pa, kBufferBytes, gAudio.low, kIOMapWriteCombineCache)) return false;
    gAudio.bufferPa = pa;
    gAudio.dspAddr = pa | (1ULL << 32);
    gAudio.bufferVa = reinterpret_cast<uint8_t *>(gAudio.low.va);
    native_audio_pa = pa;
    zeroDevice(gAudio.bufferVa, kBufferBytes);
    return true;
}

bool setupSmmu() {
    if (!mapRegion(MEIZU_APPS_SMMU_BASE, MEIZU_APPS_SMMU_SIZE, gAudio.smmu)) return false;
    AppsSmmuLock smmuLock;
    struct smmu_io io = {reinterpret_cast<void *>(gAudio.smmu.va), smmuRd, smmuWr};
    int32_t result = 0;
    for (unsigned i = 0; i < sizeof kStreams / sizeof *kStreams; ++i) {
        struct smmu_plan plan = smmu_plan_bypass(&io, kStreams[i], gAudio.bufferPa, kBufferBytes);
        const char *e = plan.error ? plan.error : smmu_configure_bypass(&io, &plan, kStreams[i]);
        if (!e) result |= 1 << i;
    }
    native_audio_stats[9] = result;
    return (result & 1) != 0;
}

bool setupPins() {
    auto pin = [](unsigned gpio) -> uintptr_t {
        if (gAudio.pinCount >= 8 || !mapRegion(kTlmm + uint64_t(gpio) * 0x1000ULL, 0x1000, gAudio.pins[gAudio.pinCount])) return 0;
        return gAudio.pins[gAudio.pinCount++].va;
    };
    // SM8650 SEC_MI2S (GPIO 121..124, func 1, 8 mA) + QUP2 SE2 I2C (GPIO 8/9, func 1, pull-up).
    for (unsigned g : kI2sPins) { uintptr_t p = pin(g); if (!p) return false; wr32(p, 0, (1u << 2) | (3u << 6)); }
    for (unsigned g : kI2cPins) { uintptr_t p = pin(g); if (!p) return false; wr32(p, 0, (1u << 2) | 3u); }
    for (unsigned i = 0; i < MEIZU_CS35L43_COUNT; ++i) {
        if (!mapRegion(kTlmm + uint64_t(kResetPins[i]) * 0x1000ULL, 0x1000, gAudio.resetPins[i])) return false;
        wr32(gAudio.resetPins[i].va, 4, 0u);
        wr32(gAudio.resetPins[i].va, 0, 1u << 9); // output
    }
    return true;
}

bool setupClocks() {
    if (!mapRegion(kGcc, 0x1000, gAudio.gccLow) || !mapRegion(kGcc + 0x1e000, 0x1000, gAudio.gcc1e) ||
        !mapRegion(kGcc + 0x23000, 0x1000, gAudio.gcc23) || !mapRegion(kGcc + 0x52000, 0x1000, gAudio.gccVote))
        return false;
    meizu_wcn_rsc_lock(1);
    wr32(gAudio.gccVote.va, kGpll0Enable & 0xfffu, rd32(gAudio.gccVote.va, kGpll0Enable & 0xfffu) | 1u);
    meizu_wcn_rsc_lock(0);
    for (unsigned i = 0; i < 10000 && !(rd32(gAudio.gccLow.va, kGpll0Mode) & (1u << 31)); ++i) IODelay(10);
    meizu_wcn_rsc_lock(1);
    wr32(gAudio.gccVote.va, kVoteQup2 & 0xfffu, rd32(gAudio.gccVote.va, kVoteQup2 & 0xfffu) | kVoteQup2Se2Bits);
    meizu_wcn_rsc_lock(0);
    auto halt = [](uint32_t reg) -> uint32_t {
        const uintptr_t page = (reg >> 12) == 0x1e ? gAudio.gcc1e.va : gAudio.gcc23.va;
        return rd32(page, reg & 0xfffu);
    };
    bool ok = false;
    for (unsigned i = 0; i < 2000 && !ok; ++i) {
        ok = true;
        for (uint32_t reg : kHalts) {
            const uint32_t v = halt(reg);
            if ((v & (1u << 31)) && !(v & 2u)) ok = false;
        }
        if (!ok) IODelay(10);
    }
    return ok;
}

bool setupBus() {
    if (!mapRegion(kSeQup2Se2, kSeSize, gAudio.se)) return false;
    const uintptr_t se = gAudio.se.va;
    const uintptr_t rcg = gAudio.gcc1e.va + (kRcgQup2Se2 & 0xfffu);
    unsigned level = 0xff;
    for (unsigned l = 0; l < 8u && level == 0xff; ++l) {
        const uint64_t hz = dfsLevelHz(rd32(rcg, 0x1cu + 4u * l), rd32(rcg, 0x5cu + 4u * l), rd32(rcg, 0x9cu + 4u * l));
        if (hz == 19200000ULL) level = l;
    }
    const uint32_t proto = (rd32(se, GENI_FW_REVISION) >> 8) & 0xffu;
    native_audio_stats[11] = (int32_t)((proto << 24) | (rd32(se, GENI_CLK_CFG) & 0xffffffu));
    if (proto != GENI_PROTO_I2C) return false;
    if (!(rd32(se, GENI_CLK_CFG) & 1u) || !rd32(se, GENI_SCL_COUNTERS)) {
        if (level == 0xff) return false;
        wr32(se, 0x28, rd32(se, 0x28) | 0x7fu);
        wr32(se, 0xe30, rd32(se, 0xe30) | 0xfu);
        wr32(se, 0x24, 0x7fu);
        wr32(se, 0x20, 1u);
        wr32(se, 0xe18, 0u);
        wr32(se, 0x7c, level);
        wr32(se, GENI_CLK_CFG, kClkCfg);
        wr32(se, GENI_SCL_COUNTERS, kSclCounters);
    }
    const GeniIo io = {ioRd, ioWr, reinterpret_cast<void *>(se)};
    uint32_t config = 0;
    if (geni_i2c_prepare(&gAudio.bus, &io, MEIZU_CS35L43_ADDR_RCV, &config)) return false;
    native_audio_stats[11] = (int32_t)config;
    return true;
}

bool setupAmps() {
    // Ensure ldob15 (1.80 V VA-supply shared with WCN7850 PMU) is powered before taking CS35L43 out of reset.
    (void)meizu_wcn_pmu_power_on();
    IOSleep(10);
    const MeizuCs35l43Bus busOps = {cs35I2cXfer, cs35GpioSet, cs35DelayMs, nullptr};
    const int rc = meizu_cs35l43_init(&gAudio.amps, &busOps);
    for (unsigned a = 0; a < MEIZU_CS35L43_COUNT; ++a) {
        native_audio_amps[a][0] = gAudio.amps.devid[a];
        native_audio_amps[a][1] = gAudio.amps.revid[a];
    }
    native_audio_stats[6] = gAudio.amps.present_mask;
    printf("[meizu21-audio] CS35L43 init rc=%d mask=%#x devid=(%#x,%#x) rev=(%#x,%#x)\n",
           rc, gAudio.amps.present_mask,
           gAudio.amps.devid[0], gAudio.amps.devid[1],
           gAudio.amps.revid[0], gAudio.amps.revid[1]);
    return rc == 0;
}

void readAmpStatus() {
    int32_t locked = 0;
    for (unsigned a = 0; a < MEIZU_CS35L43_COUNT; ++a) {
        if (!(gAudio.amps.present_mask & (1u << a))) continue;
        uint32_t e1 = 0, e2 = 0;
        if (meizu_cs35l43_read_status(&gAudio.amps, a, &e1, &e2) == 0) {
            native_audio_amps[a][2] = e1;
            native_audio_amps[a][3] = e2;
            if (e2 & 0x27u) locked |= 1 << a;
        }
    }
    native_audio_stats[7] = locked;
}

bool waitUp(uint32_t ms) {
    const uint64_t end = nowMs() + ms;
    while (!__atomic_load_n(&gAudio.up, __ATOMIC_ACQUIRE)) {
        if (nowMs() >= end) return false;
        IOSleep(10);
    }
    return true;
}

bool dspReady() {
    uint8_t b[GPR_MAX_PACKET];
    for (unsigned query = 0; query < 100; ++query) {
        const GprPacket q = {.dst_domain = GPR_DOMAIN_ADSP, .src_domain = GPR_DOMAIN_APPS, .src_port = kPort,
                             .dst_port = GPR_PORT_APM, .token = ++gAudio.token, .opcode = GPR_OP_APM_GET_SPF_STATE};
        if (sendPkt(b, gpr_encode(b, sizeof b, &q, nullptr, 0))) {
            const uint64_t end = nowMs() + 1000;
            ArAnswer a;
            while (nowMs() < end && nextAnswer(a, 1000)) {
                if (a.opcode == GPR_OP_APM_SPF_STATE) { native_audio_stats[1] = (int32_t)a.status; if (a.status == 1) return true; break; }
                if (a.opcode == GPR_OP_BASIC_RESULT && a.result_opcode == GPR_OP_APM_GET_SPF_STATE) { native_audio_stats[1] = (int32_t)a.status; break; }
            }
        }
        IOSleep(100);
    }
    fail(51);
    return false;
}

bool openGraphs() {
    uint8_t b[GPR_MAX_PACKET];
    // SM8650 PRM clock vote for SEC_MI2S IBIT (48 kHz * 16 bit * 2 ch = 1.536 MHz).
    (void)command(ar_prm_clock(b, sizeof b, kPort, ++gAudio.token, kArClkSecI2sIbit, kRate * 16u * kChannels),
                  b, AR_OP_PRM_REQUEST);
    const ArFormat f = {kRate, 16, kChannels};
    if (!command(ar_open_speaker_device(b, sizeof b, kPort, ++gAudio.token), b, AR_OP_GRAPH_OPEN)) { fail(54); return false; }
    if (!command(ar_config_speaker_device(b, sizeof b, kPort, ++gAudio.token, &f), b, AR_OP_SET_CFG)) { fail(55); return false; }
    if (!command(ar_open_playback_stream(b, sizeof b, kPort, ++gAudio.token), b, AR_OP_GRAPH_OPEN)) { fail(56); return false; }
    if (!command(ar_config_playback_stream(b, sizeof b, kPort, ++gAudio.token, &f), b, AR_OP_SET_CFG)) { fail(57); return false; }
    if (!command(ar_config_playback_shmem(b, sizeof b, kPort, ++gAudio.token, &f), b, AR_OP_SET_CFG)) { fail(58); return false; }
    if (!command(ar_map(b, sizeof b, kPort, ++gAudio.token, gAudio.dspAddr, kBufferBytes), b, AR_OP_MEM_MAP)) { fail(53); return false; }
    return true;
}

bool graphs(uint32_t opcode) {
    uint8_t b[GPR_MAX_PACKET];
    const uint32_t first = opcode == AR_OP_GRAPH_STOP ? AR_SG_PLAY : AR_SG_SPEAKER;
    const uint32_t second = first == AR_SG_PLAY ? AR_SG_SPEAKER : AR_SG_PLAY;
    const bool a = command(ar_graph_command(b, sizeof b, kPort, ++gAudio.token, opcode, first), b, opcode);
    const bool c = command(ar_graph_command(b, sizeof b, kPort, ++gAudio.token, opcode, second), b, opcode);
    return a && c;
}

uint64_t framesSinceAnchor(uint64_t anchor, uint64_t now) {
    if (now <= anchor) return 0;
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(now - anchor, &ns);
    return (ns / 1000000ULL) * (kRate / 1000ULL) + ((ns % 1000000ULL) * (kRate / 1000ULL)) / 1000000ULL;
}

void resetOutputSync(bool alreadyRunning) {
    gAudio.outActiveEpoch = gAudio.ioa2 ? __atomic_load_n(&gAudio.ioa2->output_epoch, __ATOMIC_ACQUIRE) : 0u;
    const uint64_t anchor = gAudio.ioa2
        ? ((gAudio.activeRoute == NATIVE_IOA2_ROUTE_RECEIVER)
           ? __atomic_load_n(&gAudio.ioa2->receiver_anchor_host, __ATOMIC_ACQUIRE)
           : __atomic_load_n(&gAudio.ioa2->speaker_anchor_host, __ATOMIC_ACQUIRE))
        : 0ULL;
    gAudio.outAnchorHost = anchor ? anchor : mach_absolute_time();
    gAudio.readPos = 0;
    gAudio.lastWriteDoneHost = 0;
    gAudio.pacedStreak = alreadyRunning ? 2u : 0u;
    gAudio.dmaLatched = false;
    gAudio.fadeInPending = true;
    gAudio.fadeOutPending = false;
}

bool submit(uint64_t n, bool silence, bool fadeIn, bool fadeOut) {
    uint8_t b[GPR_MAX_PACKET];
    const uint32_t slot = (uint32_t)(n % kSlots);
    volatile uint8_t *dst = gAudio.bufferVa + slot * kPeriodBytes;
    int16_t period[kPeriodFrames * kChannels];
    memset(period, 0, sizeof period);

    if (!silence && gAudio.ioa2) {
        const uint32_t route = gAudio.activeRoute;
        const int16_t *ring = (route == NATIVE_IOA2_ROUTE_RECEIVER) ? gAudio.ioa2->receiver_ring : gAudio.ioa2->speaker_ring;
        const uint32_t ringCh = (route == NATIVE_IOA2_ROUTE_RECEIVER) ? 1u : kChannels;
        const uint32_t vol = (route == NATIVE_IOA2_ROUTE_RECEIVER)
                             ? __atomic_load_n(&gAudio.ioa2->receiver_volume, __ATOMIC_RELAXED)
                             : __atomic_load_n(&gAudio.ioa2->speaker_volume, __ATOMIC_RELAXED);
        const uint32_t volQ15 = native_ioa2_volume_q15(vol);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (ring) {
            for (uint32_t i = 0; i < kPeriodFrames; ++i) {
                const uint32_t idx = (uint32_t)((gAudio.readPos + i) % NATIVE_IOA2_RING_FRAMES);
                int32_t l = ringCh == 1u ? ring[idx] : ring[idx * 2u];
                int32_t r = ringCh == 1u ? l : ring[idx * 2u + 1u];
                l = (l * (int32_t)volQ15) >> 15;
                r = (r * (int32_t)volQ15) >> 15;
                if (fadeIn) {
                    l = (l * (int32_t)i) / (int32_t)kPeriodFrames;
                    r = (r * (int32_t)i) / (int32_t)kPeriodFrames;
                } else if (fadeOut) {
                    const int32_t rem = (int32_t)(kPeriodFrames - 1u - i);
                    l = (l * rem) / (int32_t)kPeriodFrames;
                    r = (r * rem) / (int32_t)kPeriodFrames;
                }
                period[2u * i] = (int16_t)l;
                period[2u * i + 1u] = (int16_t)r;
            }
            const uint32_t startIdx = (uint32_t)(gAudio.readPos % NATIVE_IOA2_RING_FRAMES);
            const uint32_t head = (NATIVE_IOA2_RING_FRAMES - startIdx < kPeriodFrames)
                                  ? (NATIVE_IOA2_RING_FRAMES - startIdx) : kPeriodFrames;
            memset(const_cast<int16_t *>(ring) + startIdx * ringCh, 0, head * ringCh * sizeof(int16_t));
            if (head < kPeriodFrames)
                memset(const_cast<int16_t *>(ring), 0, (kPeriodFrames - head) * ringCh * sizeof(int16_t));
            gAudio.readPos += kPeriodFrames;
        }
    }

    copyToDevice(dst, period, kPeriodBytes);
    cacheClean(const_cast<const uint8_t *>(gAudio.bufferVa + slot * kPeriodBytes), kPeriodBytes);
    if (!sendPkt(b, ar_write(b, sizeof b, kPort, (uint32_t)n, gAudio.dspAddr + slot * kPeriodBytes, gAudio.handle, kPeriodBytes)))
        return false;
    native_audio_stats[4] = native_audio_stats[4] + 1;
    gAudio.inFlight++;
    return true;
}

void pumpOutput(bool wantAudio) {
    if (!gAudio.running) return;
    if (wantAudio && gAudio.ioa2 &&
        __atomic_load_n(&gAudio.ioa2->output_epoch, __ATOMIC_ACQUIRE) != gAudio.outActiveEpoch) {
        resetOutputSync(true);
    }
    while (gAudio.running && gAudio.inFlight < kInFlight) {
        if (!wantAudio) {
            if (gAudio.fadeOutPending && gAudio.dmaLatched) {
                if (!submit(gAudio.next, false, false, true)) break;
                gAudio.fadeOutPending = false;
                gAudio.dmaLatched = false;
            } else {
                if (!submit(gAudio.next, true, false, false)) break;
            }
            gAudio.next++;
            continue;
        }
        const uint64_t submitHost = (gAudio.inFlight + 1u == kInFlight && gAudio.lastWriteDoneHost)
            ? gAudio.lastWriteDoneHost : mach_absolute_time();
        const uint64_t elapsed = framesSinceAnchor(gAudio.outAnchorHost, submitHost);
        if (!gAudio.dmaLatched) {
            if (elapsed < kReadLagFrames || (gAudio.pacedStreak < 2u && elapsed < 19200u)) {
                if (!submit(gAudio.next, true, false, false)) break;
                gAudio.next++;
                continue;
            }
            gAudio.readPos = (elapsed <= kReadLagFrames + 960u) ? 0ULL : (elapsed - kReadLagFrames);
            gAudio.dmaLatched = true;
            gAudio.fadeInPending = true;
        } else if (elapsed > kReadLagFrames) {
            const uint64_t targetPos = elapsed - kReadLagFrames;
            const uint64_t drift = (targetPos >= gAudio.readPos) ? (targetPos - gAudio.readPos) : (gAudio.readPos - targetPos);
            if (drift > 1920ULL) { gAudio.readPos = targetPos; gAudio.fadeInPending = true; }
        }
        if (!submit(gAudio.next, false, gAudio.fadeInPending, false)) break;
        gAudio.fadeInPending = false;
        gAudio.fadeOutPending = true;
        gAudio.next++;
        native_ioa2_on_output_dma(gAudio.activeRoute, gAudio.readPos + (kReadLagFrames - kPeriodFrames), submitHost);
    }
}

void startOutput(uint32_t route) {
    const uint32_t ampRoute = (route == NATIVE_IOA2_ROUTE_RECEIVER)
                              ? MEIZU_CS35L43_ROUTE_RECEIVER : MEIZU_CS35L43_ROUTE_SPEAKER_STEREO;
    if (gAudio.running) {
        if (route != gAudio.activeRoute) {
            gAudio.activeRoute = route;
            (void)meizu_cs35l43_set_route(&gAudio.amps, ampRoute);
            if (gAudio.ioa2) __atomic_store_n(&gAudio.ioa2->active_route, route, __ATOMIC_RELEASE);
            resetOutputSync(true);
        }
        pumpOutput(true);
        return;
    }
    gAudio.activeRoute = route;
    (void)meizu_cs35l43_set_route(&gAudio.amps, ampRoute);
    if (!graphs(AR_OP_GRAPH_PREPARE) || !graphs(AR_OP_GRAPH_START)) {
        (void)meizu_cs35l43_set_route(&gAudio.amps, MEIZU_CS35L43_ROUTE_OFF);
        return;
    }
    gAudio.next = gAudio.done = gAudio.first = 0;
    gAudio.inFlight = 0;
    gAudio.statusRead = false;
    gAudio.running = true;
    resetOutputSync(false);
    if (gAudio.ioa2) __atomic_store_n(&gAudio.ioa2->active_route, route, __ATOMIC_RELEASE);
    pumpOutput(true);
    native_audio_stats[14] = native_audio_stats[14] + 1;
}

void stopOutput() {
    if (!gAudio.running) return;
    gAudio.running = false;
    graphs(AR_OP_GRAPH_STOP);
    (void)meizu_cs35l43_set_route(&gAudio.amps, MEIZU_CS35L43_ROUTE_OFF);
    if (gAudio.ioa2) __atomic_store_n(&gAudio.ioa2->active_route, NATIVE_IOA2_ROUTE_NONE, __ATOMIC_RELEASE);
    native_audio_stats[14] = native_audio_stats[14] + (1 << 16);
}

constexpr uint32_t kCapOffset = 0x8000u;
constexpr uint32_t kCapBytes  = kPeriodFrames * 2u; /* 480 frames * 1 ch * int16 = 960 B */
constexpr uint32_t kCapSlots  = 8u;
constexpr uint32_t kMicUp[]   = {AR_SG_MIC, AR_SG_CAPTURE};
constexpr uint32_t kMicDown[] = {AR_SG_CAPTURE, AR_SG_MIC};

void resetInputSync() {
    gAudio.inActiveEpoch = gAudio.ioa2 ? __atomic_load_n(&gAudio.ioa2->input_epoch, __ATOMIC_ACQUIRE) : 0u;
    const uint64_t anchor = gAudio.ioa2 ? __atomic_load_n(&gAudio.ioa2->mic_anchor_host, __ATOMIC_ACQUIRE) : 0ULL;
    const uint64_t now = mach_absolute_time();
    gAudio.inAnchorHost = anchor ? anchor : now;
    if (gAudio.ioa2 && gAudio.ioa2->mic_ring) {
        memset(gAudio.ioa2->mic_ring, 0, NATIVE_IOA2_RING_FRAMES * sizeof(int16_t));
        __atomic_thread_fence(__ATOMIC_RELEASE);
    }
    gAudio.capPos = framesSinceAnchor(gAudio.inAnchorHost, now);
}

bool askCapture() {
    uint8_t b[GPR_MAX_PACKET];
    const uint32_t slot = (uint32_t)(gAudio.capNext % kCapSlots);
    const uint32_t tok = (++gAudio.token == 0u) ? ++gAudio.token : gAudio.token;
    gAudio.capTokens[slot] = tok;
    if (!sendPkt(b, ar_read(b, sizeof b, kPort, tok, gAudio.dspAddr + kCapOffset + slot * kCapBytes, gAudio.handle, kCapBytes))) {
        gAudio.capTokens[slot] = 0u;
        return false;
    }
    gAudio.capInFlight++;
    gAudio.capNext++;
    return true;
}

void startInput() {
    if (gAudio.capturing || !gAudio.micReady) return;
    uint8_t b[GPR_MAX_PACKET];
    for (uint32_t sg : kMicUp) command(ar_graph_command(b, sizeof b, kPort, ++gAudio.token, AR_OP_GRAPH_PREPARE, sg), b, AR_OP_GRAPH_PREPARE);
    for (uint32_t sg : kMicUp)
        if (!command(ar_graph_command(b, sizeof b, kPort, ++gAudio.token, AR_OP_GRAPH_START, sg), b, AR_OP_GRAPH_START)) return;
    memset(gAudio.capTokens, 0, sizeof(gAudio.capTokens));
    gAudio.capNext = gAudio.capDone = 0;
    gAudio.capInFlight = 0;
    resetInputSync();
    gAudio.capturing = true;
    __atomic_store_n(&sheng_audio_mic_active, 1u, __ATOMIC_RELEASE);
    while (gAudio.capInFlight < kInFlight && askCapture()) {}
    native_audio_stats[14] = native_audio_stats[14] + (1 << 8);
}

void stopInput() {
    if (!gAudio.capturing) return;
    gAudio.capturing = false;
    gAudio.capInFlight = 0;
    __atomic_store_n(&sheng_audio_mic_active, 0u, __ATOMIC_RELEASE);
    uint8_t b[GPR_MAX_PACKET];
    for (uint32_t sg : kMicDown) command(ar_graph_command(b, sizeof b, kPort, ++gAudio.token, AR_OP_GRAPH_STOP, sg), b, AR_OP_GRAPH_STOP);
    native_audio_stats[14] = native_audio_stats[14] + (1 << 24);
}

void handleCaptureDone(const ArAnswer &a, uint64_t rxHost) {
    if (gAudio.capInFlight) gAudio.capInFlight--;
    uint32_t slot = kCapSlots;
    for (uint32_t i = 0; i < kCapSlots; ++i) {
        if (gAudio.capTokens[i] && gAudio.capTokens[i] == a.token) { slot = i; gAudio.capTokens[i] = 0u; break; }
    }
    if (slot >= kCapSlots || a.status) {
        if (gAudio.capturing) while (gAudio.capInFlight < kInFlight && askCapture()) {}
        return;
    }
    const uint32_t bytes = a.data_bytes;
    const uint32_t take = (bytes / 2u < kPeriodFrames) ? (bytes / 2u) : kPeriodFrames;
    const volatile int16_t *src = reinterpret_cast<const volatile int16_t *>(gAudio.bufferVa + kCapOffset + slot * kCapBytes + a.offset);
    if (gAudio.ioa2 && gAudio.ioa2->mic_ring && take) {
        if (__atomic_load_n(&gAudio.ioa2->input_epoch, __ATOMIC_ACQUIRE) != gAudio.inActiveEpoch) resetInputSync();
        const uint64_t elapsed = framesSinceAnchor(gAudio.inAnchorHost, rxHost);
        const uint64_t diff = (elapsed >= gAudio.capPos) ? (elapsed - gAudio.capPos) : (gAudio.capPos - elapsed);
        if (diff > 1920ULL) gAudio.capPos = elapsed;
        for (uint32_t i = 0; i < take; ++i)
            gAudio.ioa2->mic_ring[(gAudio.capPos + i) % NATIVE_IOA2_RING_FRAMES] = src[i];
        __atomic_thread_fence(__ATOMIC_RELEASE);
        gAudio.capPos += take;
        native_ioa2_on_input_dma(gAudio.capPos, rxHost);
    }
    gAudio.capDone++;
    native_mic_capture[3] = native_mic_capture[3] + 1;
    native_mic_capture[4] = (int32_t)bytes;
    if (gAudio.capturing) while (gAudio.capInFlight < kInFlight && askCapture()) {}
}

bool setupMeizuDmic() {
    unsigned micEn = 1;
    PE_parse_boot_argn("mic", &micEn, sizeof(micEn));
    if (!micEn) return false;
    native_mic_stats[0] = 1;

    /* Meizu 21 stock-firmware.dtb: audio_va_micbias fixed GPIO regulator = TLMM GPIO 2 active-high. */
    {
        Region biasPin = {};
        if (mapRegion(kTlmm + 2u * 0x1000u, 0x1000u, biasPin)) {
            wr32(biasPin.va, 0u, (1u << 9) | (2u << 6));
            wr32(biasPin.va, 4u, 2u);
            IOSleep(5);
        }
    }
    native_mic_stats[0] = 2;

    /* PRM resource + VA/TX core clock votes. */
    uint8_t b[GPR_MAX_PACKET];
    (void)command(ar_prm_vote(b, sizeof b, kPort, ++gAudio.token, AR_HW_MACRO, 1), b, AR_OP_PRM_REQUEST);
    (void)command(ar_prm_vote(b, sizeof b, kPort, ++gAudio.token, AR_HW_DCODEC, 1), b, AR_OP_PRM_REQUEST);
    (void)command(ar_prm_clock_attr(b, sizeof b, kPort, ++gAudio.token, AR_CLK_VA_CORE_MCLK, 19200000u, 1u), b, AR_OP_PRM_REQUEST);
    (void)command(ar_prm_clock_attr(b, sizeof b, kPort, ++gAudio.token, AR_CLK_TX_CORE_MCLK, 19200000u, 1u), b, AR_OP_PRM_REQUEST);
    native_mic_stats[0] = 3;

    /* SM8650 LPI TLMM (0x06e40000): dmic23_clk/data = LPI gpio 8/9, func 1. */
    {
        Region lpi = {}, va = {};
        if (mapRegion(0x06e40000ULL, 0x10000u, lpi)) {
            wr32(lpi.va, 8u * 0x1000u, (1u << 2) | (3u << 6));
            wr32(lpi.va, 9u * 0x1000u, (1u << 2) | (3u << 6) | 1u);
        }
        if (mapRegion(0x06d44000ULL, 0x1000u, va)) {
            wr32(va.va, 0x00u, rd32(va.va, 0x00u) | 1u);
            wr32(va.va, 0x04u, (rd32(va.va, 0x04u) | 3u) & ~2u);
            wr32(va.va, 0x80u, rd32(va.va, 0x80u) | 2u);
            for (uint32_t r = 0xd0u; r <= 0xd8u; r += 4u) wr32(va.va, r, (rd32(va.va, r) & ~0xeeu) | 0xccu);
            wr32(va.va, 0x08u, (rd32(va.va, 0x08u) | 3u) & ~2u);
        }
    }
    native_mic_stats[0] = 4;

    const ArFormat f = {kRate, 16u, 1u};
    if (!command(ar_open_mic_device(b, sizeof b, kPort, ++gAudio.token), b, AR_OP_GRAPH_OPEN)) { native_mic_stats[0] = -5; return false; }
    if (!command(ar_config_mic_device(b, sizeof b, kPort, ++gAudio.token, &f, 1u), b, AR_OP_SET_CFG)) { native_mic_stats[0] = -6; return false; }
    if (!command(ar_open_capture_stream(b, sizeof b, kPort, ++gAudio.token), b, AR_OP_GRAPH_OPEN)) { native_mic_stats[0] = -7; return false; }
    if (!command(ar_config_capture_stream(b, sizeof b, kPort, ++gAudio.token, &f), b, AR_OP_SET_CFG)) { native_mic_stats[0] = -8; return false; }
    gAudio.micReady = true;
    native_mic_stats[0] = 9;
    printf("[meizu21-audio] LPASS VA DMIC capture ready\n");
    return true;
}

void handle(const ArAnswer &a, uint64_t rxHost) {
    if (a.opcode == AR_OP_WRITE_DONE) {
        native_audio_stats[5] = native_audio_stats[5] + 1;
        if (a.status) native_audio_stats[1] = (int32_t)a.status;
        if (gAudio.inFlight) gAudio.inFlight--;
        gAudio.done++;
        if (gAudio.lastWriteDoneHost != 0 && rxHost >= gAudio.lastWriteDoneHost &&
            (rxHost - gAudio.lastWriteDoneHost) >= gAudio.pacedMinTicks) {
            if (gAudio.pacedStreak < 8u) gAudio.pacedStreak++;
        } else if (gAudio.lastWriteDoneHost != 0) {
            gAudio.pacedStreak = 0;
        }
        gAudio.lastWriteDoneHost = rxHost;
        if (gAudio.running) pumpOutput(gAudio.wantOutput);
    } else if (a.opcode == AR_OP_READ_DONE) {
        handleCaptureDone(a, rxHost);
    } else if (a.opcode == GPR_OP_BASIC_RESULT && a.status) {
        native_audio_stats[1] = (int32_t)a.status;
    }
}

void onEndpointActive(void *, uint32_t, bool) { wakeLoop(); }

// Minimal FastRPC audiopd bootstrap on SM8650 ADSP so SPF audio services become ready.
struct __attribute__((packed)) RpcMsg { uint32_t pid, tid; uint64_t ctx; uint32_t handle, sc; uint64_t addr, size; };
struct __attribute__((packed)) RpcRsp { uint64_t ctx; int32_t ret; uint32_t flags, version; };
constexpr uint64_t kRpcSid = 5;
constexpr uint16_t kRpcStreams[] = {0x1005u, 0x1085u, 0x1045u, 0x1065u};
volatile int32_t gRpcUp, gRpcRx, gRpcRet = 0x7fffffff;
ShengAdspChannel *gSharedRpcCh = nullptr;
void (*gSensorRpcRx)(void *, const uint8_t *, uint32_t) = nullptr;

void rpcState(void *, int up) { __atomic_store_n(&gRpcUp, up, __ATOMIC_RELEASE); }
void rpcReceive(void *ctx, const uint8_t *data, uint32_t length) {
    __atomic_fetch_add(&gRpcRx, 1, __ATOMIC_RELAXED);
    auto sfn = __atomic_load_n(&gSensorRpcRx, __ATOMIC_ACQUIRE);
    if (sfn) sfn(ctx, data, length);
    if (length >= sizeof(RpcRsp)) {
        RpcRsp r;
        memcpy(&r, data, sizeof r);
        if (r.ctx == 0x3a3) __atomic_store_n(&gRpcRet, r.ret, __ATOMIC_RELEASE);
    }
}

void startAudioPd() {
    static const ShengAdspClient client = {rpcState, rpcReceive};
    native_audio_stats[10] = 1;
    ShengAdspChannel *ch = nullptr;
    for (int i = 0; i < 300 && !ch; ++i) {
        ch = sheng_adsp_channel("fastrpcglink-apps-dsp", 2048, 24, 0, &client, nullptr);
        if (!ch) IOSleep(100);
    }
    if (!ch) { native_audio_stats[10] = -1; return; }
    native_audio_stats[10] = 2;
    for (int i = 0; i < 300 && !__atomic_load_n(&gRpcUp, __ATOMIC_ACQUIRE); ++i) IOSleep(100);
    if (!__atomic_load_n(&gRpcUp, __ATOMIC_ACQUIRE)) { native_audio_stats[10] = -2; return; }
    {
        AppsSmmuLock smmuLock;
        struct smmu_io io = {reinterpret_cast<void *>(gAudio.smmu.va), smmuRd, smmuWr};
        for (unsigned i = 0; i < sizeof kRpcStreams / sizeof *kRpcStreams; ++i) {
            struct smmu_plan plan = smmu_plan_bypass(&io, kRpcStreams[i], kRpcPa, 4096);
            (void)(plan.error ? plan.error : smmu_configure_bypass(&io, &plan, kRpcStreams[i]));
        }
    }
    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(kRpcPa, 4096, kIODirectionInOut);
    IOMemoryMap *map = md ? md->map(kIOMapWriteCombineCache) : nullptr;
    if (map) {
        volatile uint64_t *w = reinterpret_cast<volatile uint64_t *>(map->getVirtualAddress());
        for (unsigned i = 0; i < 512; ++i) w[i] = 0;
        const uint64_t base = kRpcPa | (kRpcSid << 32);
        const uint32_t pid = 1002;
        w[0] = base + 128; w[1] = 12; w[2] = base + 160; w[3] = 8; w[4] = base + 192; w[5] = 16;
        w[6] = 1ull; w[7] = 1ull; w[8] = 1ull;
        w[9] = base; w[10] = 4096;
        w[16] = (uint64_t)pid | ((uint64_t)8 << 32);
        w[17] = 0;
        w[20] = 0x0064706f69647561ull; // "audiopd\0"
        __asm__ volatile("dsb sy" ::: "memory");
        RpcMsg msg = {pid, pid, 0x3a3, 1, (8u << 24) | (3u << 16), base, 4096};
        (void)sheng_adsp_send(ch, &msg, sizeof msg);
        for (int i = 0; i < 30 && __atomic_load_n(&gRpcRet, __ATOMIC_ACQUIRE) == 0x7fffffff; ++i) IOSleep(100);
        printf("[meizu21-audio] startAudioPd ret=%d rx=%d\n",
               __atomic_load_n(&gRpcRet, __ATOMIC_ACQUIRE), __atomic_load_n(&gRpcRx, __ATOMIC_ACQUIRE));
        map->release();
    }
    if (md) md->release();
    __atomic_store_n(&gSharedRpcCh, ch, __ATOMIC_RELEASE);
    native_audio_stats[10] = 8;
}

bool publishPureKernelAudio() {
    NativeIOA2Config cfg;
    native_ioa2_config_init_defaults(&cfg);
    mach_timebase_info_data_t tb = {};
    clock_timebase_info(&tb);
    const uint64_t tbHz = (tb.numer != 0u) ? ((1000000000ULL * tb.denom) / tb.numer) : 24000000ULL;
    if (tbHz < 22000000ULL) native_ioa2_config_set_slew_19_2mhz(&cfg);
    cfg.out_safety_frames = 192u;
    cfg.out_latency_frames = kReadLagFrames + kInFlight * kPeriodFrames;
    cfg.in_latency_frames = 960u;
    cfg.in_safety_frames = 1920u;
    cfg.initial_route = NATIVE_IOA2_ROUTE_SPEAKER;
    cfg.endpoint_mask = NATIVE_IOA2_EP_SPEAKER | NATIVE_IOA2_EP_RECEIVER |
                        (gAudio.micReady ? NATIVE_IOA2_EP_MIC : 0u);
    cfg.speaker_channels = kChannels;
    cfg.receiver_channels = 1u;
    cfg.mic_channels = 1u;
    cfg.manufacturer = "Apple";
    cfg.service_counters = native_audio_service;
    cfg.on_endpoint_active = onEndpointActive;
    cfg.on_endpoint_active_ctx = nullptr;
    if (meizu_rt6010_actuator_ops) {
        if (const NativeIOA2ActuatorOps *hapOps = meizu_rt6010_actuator_ops()) {
            cfg.enable_actuator = true;
            cfg.publish_ahs_ready = true;
            cfg.actuator_ops = hapOps;
        }
    }
    nanoseconds_to_absolutetime(7000000ULL, &gAudio.pacedMinTicks);
    if (native_ioa2_audio_publish(&cfg) != 0) return false;
    gAudio.ioa2 = native_ioa2_audio_state();
    return gAudio.ioa2 != nullptr;
}

void serve() {
    for (;;) {
        const uint32_t seenWake = __atomic_load_n(&gAudio.wakeSeq, __ATOMIC_ACQUIRE);
        if (gAudio.ioa2) {
            const bool spk = __atomic_load_n(&gAudio.ioa2->speaker_running, __ATOMIC_ACQUIRE) != 0;
            const bool rcv = __atomic_load_n(&gAudio.ioa2->receiver_running, __ATOMIC_ACQUIRE) != 0;
            const bool mic = __atomic_load_n(&gAudio.ioa2->mic_running, __ATOMIC_ACQUIRE) != 0;
            gAudio.wantOutput = spk || rcv;
            if (gAudio.wantOutput) {
                gAudio.stopAsked = 0;
                startOutput(rcv && !spk ? NATIVE_IOA2_ROUTE_RECEIVER : NATIVE_IOA2_ROUTE_SPEAKER);
            } else if (gAudio.running && !gAudio.stopAsked) {
                gAudio.stopAsked = nowMs();
                if (!gAudio.statusRead && gAudio.done - gAudio.first >= 10u) {
                    readAmpStatus();
                    gAudio.statusRead = true;
                }
                pumpOutput(false);
            } else if (gAudio.running && nowMs() - gAudio.stopAsked >= kKeepMs) {
                gAudio.stopAsked = 0;
                if (!gAudio.statusRead) { readAmpStatus(); gAudio.statusRead = true; }
                stopOutput();
            } else if (gAudio.running) {
                pumpOutput(false);
            }
            if (mic && !gAudio.capturing) startInput();
            else if (!mic && gAudio.capturing) stopInput();
            native_ioa2_audio_tick();
        }
        ArAnswer a;
        uint64_t rxHost = 0;
        if (nextAnswer(a, (gAudio.running || gAudio.capturing) ? 10 : 1000, &seenWake, &rxHost)) {
            handle(a, rxHost);
            while (nextAnswer(a, 0, &seenWake, &rxHost)) handle(a, rxHost);
        }
    }
}

void audioThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "meizu21-audio");
    const uint64_t start = nowMs();
    stage(10);
    if (!setupBuffer()) { fail(10); return; }
    if (!setupSmmu()) { fail(11); return; }
    stage(20);
    if (!setupPins()) { fail(20); return; }
    stage(30);
    if (!setupClocks()) { fail(30); return; }
    if (!setupBus()) { fail(31); return; }
    stage(40);
    if (!setupAmps()) { fail(40); return; }
    stage(50);
    static const ShengAdspClient client = {dspState, dspReceive};
    for (int i = 0; i < 300 && !gAudio.channel; ++i) {
        gAudio.channel = sheng_adsp_channel("adsp_apps", kIntentSize, kIntentCount, 0, &client, nullptr);
        if (!gAudio.channel) IOSleep(100);
    }
    if (!gAudio.channel) { fail(50); return; }
    startAudioPd();
    if (!waitUp(60000)) { fail(51); return; }
    stage(51);
    if (!dspReady()) return;
    stage(52);
    if (!openGraphs()) return;
    stage(54);
    (void)setupMeizuDmic();
    stage(56);
    if (!publishPureKernelAudio()) { fail(58); return; }
    __atomic_store_n(&gAudio.serving, 1u, __ATOMIC_RELEASE);
    native_audio_stats[15] = (int32_t)(nowMs() - start);
    stage(60);
    printf("[meizu21-audio] NativeIOA2Audio + dual CS35L43 ready in %d ms (amps=%#x)\n",
           native_audio_stats[15], (unsigned)native_audio_stats[6]);
    serve();
}
}  // namespace

extern "C" void qcom_qsh_fastrpc_set_rx(void (*cb)(void *, const uint8_t *, uint32_t)) {
    __atomic_store_n(&gSensorRpcRx, cb, __ATOMIC_RELEASE);
}
extern "C" void *qcom_qsh_fastrpc_channel(void) {
    return __atomic_load_n(&gRpcUp, __ATOMIC_ACQUIRE)
        ? static_cast<void *>(__atomic_load_n(&gSharedRpcCh, __ATOMIC_ACQUIRE))
        : nullptr;
}
extern "C" int qcom_qsh_fastrpc_send(void *ch, const void *data, uint32_t length) {
    ShengAdspChannel *c = ch ? static_cast<ShengAdspChannel *>(ch)
                             : __atomic_load_n(&gSharedRpcCh, __ATOMIC_ACQUIRE);
    return (c && data && length) ? sheng_adsp_send(c, data, length) : -1;
}

extern "C" void sheng_audio_probe(void) {
    unsigned mode = 12;
    PE_parse_boot_argn("audio", &mode, sizeof mode);
    if (!mode || mode > 15 || native_audio_stats[0]) return;
    if (!gAudioPtr) gAudioPtr = static_cast<Audio *>(IOMallocZeroData(sizeof(Audio)));
    if (!gAudioPtr) { fail(2); return; }
    gAudio.mode = mode;
    native_audio_stats[0] = 1;
    gAudio.lock = IOLockAlloc();
    gAudio.ringLock = IOSimpleLockAlloc();
    if (!gAudio.lock || !gAudio.ringLock) { fail(2); return; }
    thread_t thread = nullptr;
    if (kernel_thread_start_priority(audioThread, nullptr, MAXPRI_KERNEL, &thread) != KERN_SUCCESS) { fail(3); return; }
    thread_deallocate(thread);
}
