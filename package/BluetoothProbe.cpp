// SPDX-License-Identifier: BSD-2-Clause-Patent
// Meizu 21 (M2461 / SM8650) WCN7850 Bluetooth UART driver for iOS 27.0.1 (QcaBluetooth UART.SK):
//   - QUP2 SE6 @ 0x00898000 in GENI FIFO mode (zero SMMU stream setup)
//   - GIC SPI 461 (INTID 493), GCC vote 0x52010 (0x40f under meizu_wcn_rsc_lock), RCG 0x1e760
//   - TLMM GPIO 24..27 (qup2_se6_l0..l3: {4, 5, 7, 4}), BT_EN = GPIO 17, SW_CTRL = GPIO 18
//   - 8-rail Meizu 21 WCN7850 PMU via meizu_wcn_pmu_power_on() (includes ldok6)
//   - Firmware (hmtbtfw20.tlv + hmtnv20.bin) via BluetoothFirmware.c -> NGPUADD2 UFS slot
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/c++/OSData.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <string.h>

#include "qbt.h"
#include "qbt_transport.h"
#include "qbt_geni_regs.h"
#include "BluetoothFirmware.h"
#include "MeizuWcnPmu.h"
#include "WcnPower.h"

extern "C" int armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
extern "C" int armcpu_spi_mask(uint32_t, bool);
extern "C" volatile uint32_t native_wifi_stats[29];
extern "C" volatile int native_gpu_addon_stage;

extern "C" {
volatile uint64_t native_bluetooth_stats[32];
volatile uint32_t native_bluetooth_discovery[18];
}

namespace {

struct Regs {
    uintptr_t base = 0;
    struct Word {
        uintptr_t at;
        operator uint32_t() const {
            uint32_t v;
            __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(at) : "memory");
            return v;
        }
        void operator=(uint32_t v) const {
            __asm__ volatile("str %w0, [%1]" :: "r"(v), "r"(at) : "memory");
        }
    };
    Word operator[](size_t i) const { return Word{base + 4 * i}; }
    explicit operator bool() const { return base != 0; }
};

constexpr unsigned kBtIrq = 493u;
constexpr unsigned kBtRcg = 0x1e760u;
constexpr uint32_t kRxEvents = (1u << 26) | (1u << 27);
constexpr uint32_t kTxDone = 1u;
constexpr uint32_t kTxFaults = G_CMD_ERRORS | (3u << 28);
constexpr uint32_t kRxFaults = G_CMD_ERRORS | (3u << 24);

Regs gGcc, gUart, gPins;
qbt *gCore;
IOLock *gFlowLock;
uint32_t gStarted, gPending, gPowerReq, gIrqMasked, gDepth, gBaud;
uint32_t gAwdlWant, gAwdlApplied;
bool gIrqAttached, gPowered, gReceiver, gService, gFlowEn, gRxPaused;
uint8_t gBdAddr[6], gPartial[4];
unsigned gPos, gCount;
uint32_t gTxBytes, gRxBytes, gIrqCount;

Regs mapMmio(uint64_t pa, size_t len) {
    IOMemoryDescriptor *d = IOMemoryDescriptor::withPhysicalAddress(pa, len, kIODirectionInOut);
    IOMemoryMap *m = d ? d->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(d);
    return Regs{m ? static_cast<uintptr_t>(m->getVirtualAddress()) : 0};
}

inline void writeReg(Regs r, unsigned off, uint32_t v) {
    r[off / 4] = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

inline void setBits(Regs r, unsigned off, uint32_t mask, uint32_t val) {
    writeReg(r, off, (r[off / 4] & ~mask) | (val & mask));
}

uint64_t nowNs(void *) {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

void wake(void *) {
    __atomic_store_n(&gPending, 1u, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&gPending);
}

void waitUntil(void *, uint64_t end) {
    if (__atomic_exchange_n(&gPending, 0u, __ATOMIC_ACQ_REL)) return;
    if (end == UINT64_MAX) {
        assert_wait((event_t)&gPending, THREAD_UNINT);
    } else {
        uint64_t t = 0;
        nanoseconds_to_absolutetime(end, &t);
        assert_wait_deadline((event_t)&gPending, THREAD_UNINT, t);
    }
    if (__atomic_exchange_n(&gPending, 0u, __ATOMIC_ACQ_REL)) clear_wait(current_thread(), THREAD_AWAKENED);
    else thread_block(THREAD_CONTINUE_NULL);
}

void btIrqHandler(void *) {
    armcpu_spi_mask(kBtIrq, true);
    __atomic_store_n(&gIrqMasked, 1u, __ATOMIC_RELEASE);
    __atomic_add_fetch(&gIrqCount, 1u, __ATOMIC_RELAXED);
    wake(nullptr);
}

bool idleTx(void *) {
    return !(gUart[G_STATUS / 4] & 1u) && !(gUart[G_TX_FIFO_STATUS / 4] & 0xffffffu);
}

/* SM8650 300 MHz GPLL0_EVEN parent (src=6, hid=1 -> 0x2601):
 *   115200  -> m=384, n=15625 (7,372,800 Hz), div=4
 *   3000000 -> m=4,   n=25    (48,000,000 Hz), div=1 */
int setBaud(void *, uint32_t baud) {
    if (baud != 115200u && baud != 3000000u) return -EINVAL;
    const unsigned source = (baud == 115200u) ? 7372800u : 48000000u;
    const unsigned m = (baud == 115200u) ? 384u : 4u;
    const unsigned n = (baud == 115200u) ? 15625u : 25u;
    const uint32_t dfs = gGcc[(kBtRcg + 0x14u) / 4];
    unsigned div = 0;
    if (dfs == UINT32_MAX) return -ENXIO;
    if (dfs & 1u) {
        for (unsigned l = 0; l < 8u; ++l) {
            const uint32_t cfg = gGcc[(kBtRcg + 0x1cu + 4u * l) / 4];
            if (((cfg >> 8) & 7u) != 6u || ((cfg >> 12) & 3u) != 2u) continue;
            const unsigned num = gGcc[(kBtRcg + 0x5cu + 4u * l) / 4] & 65535u;
            const unsigned den = num + (~gGcc[(kBtRcg + 0x9cu + 4u * l) / 4] & 65535u);
            const unsigned hid = (cfg & 31u) ? (cfg & 31u) + 1u : 2u;
            const uint64_t a = 600000000ULL * num;
            const uint64_t b = uint64_t(baud) * 16u * den * hid;
            if (!a || !b || a % b || a / b > 0xfffu) continue;
            div = unsigned(a / b);
            writeReg(gUart, G_CLK_SEL, l);
            break;
        }
    } else {
        if (gGcc[kBtRcg / 4] & 1u) return -EBUSY;
        setBits(gGcc, kBtRcg + 8u, 65535u, m);
        setBits(gGcc, kBtRcg + 12u, 65535u, ~(n - m));
        setBits(gGcc, kBtRcg + 16u, 65535u, ~n);
        setBits(gGcc, kBtRcg + 4u, 0x371fu, 0x2601u);
        setBits(gGcc, kBtRcg, 1u, 1u);
        for (unsigned i = 0; i < 100u && (gGcc[kBtRcg / 4] & 1u); ++i) IODelay(1);
        if (gGcc[kBtRcg / 4] & 1u) return -ETIMEDOUT;
        div = source / (baud * 16u);
    }
    if (!div) return -ENOTSUP;
    writeReg(gUart, G_M_CLK, (div << 4) | 1u);
    writeReg(gUart, G_S_CLK, (div << 4) | 1u);
    gBaud = baud;
    return 0;
}

void writeRfrLocked() {
    writeReg(gUart, G_MANUAL_RFR, (gFlowEn && !gRxPaused) ? 0u : G_RFR_OFF);
}

void setRxPaused(bool paused) {
    if (gRxPaused == paused) return;
    IOLockLock(gFlowLock);
    gRxPaused = paused;
    if (paused) {
        writeRfrLocked();
        writeReg(gUart, G_S_IRQ_EN, kRxFaults);
    } else {
        writeReg(gUart, G_S_IRQ_EN, kRxEvents | kRxFaults);
        writeRfrLocked();
    }
    IOLockUnlock(gFlowLock);
}

size_t uartWrite(void *, const uint8_t *data, size_t len) {
    if (!len || !idleTx(nullptr)) return 0;
    const size_t n = len < gDepth * 4u ? len : gDepth * 4u;
    if (gUart[G_M_IRQ / 4] & kTxFaults) { wake(nullptr); return 0; }
    writeReg(gUart, G_M_CLEAR, kTxDone);
    writeReg(gUart, G_TX_LEN, static_cast<uint32_t>(n));
    writeReg(gUart, G_M_CMD, 1u << 27);
    for (size_t i = 0; i < n; i += 4) {
        uint32_t w = 0;
        for (unsigned j = 0; j < 4 && i + j < n; ++j) w |= uint32_t(data[i + j]) << (j * 8u);
        writeReg(gUart, 0x700u, w);
    }
    gTxBytes += static_cast<uint32_t>(n);
    return n;
}

int setFlow(void *, bool enabled) {
    IOLockLock(gFlowLock);
    gFlowEn = enabled;
    setBits(gUart, G_TX_CFG, 2u, enabled ? 0u : 2u);
    writeRfrLocked();
    IOLockUnlock(gFlowLock);
    return 0;
}

int clockVote(void *, bool enabled) {
    if (!gReceiver) return enabled ? 0 : -EBUSY;
    const uint32_t master = gUart[G_M_CLK / 4];
    const uint32_t slave = gUart[G_S_CLK / 4];
    if (master == UINT32_MAX || !(slave & 1u) || slave == UINT32_MAX) return -EIO;
    if (bool(master & 1u) == enabled) return 0;
    if (!enabled && (!idleTx(nullptr) || gRxPaused || gPos < gCount || qbt_transport_tx_pending())) return -EBUSY;
    const uint32_t val = (master & ~1u) | unsigned(enabled);
    writeReg(gUart, G_M_CLK, val);
    return 0;
}

void pump(void *) {
    if (!gReceiver) return;
    const uint32_t m = gUart[G_M_IRQ / 4];
    const uint32_t s = gUart[G_S_IRQ / 4];
    if (m) writeReg(gUart, G_M_CLEAR, m);
    if (s) writeReg(gUart, G_S_CLEAR, s);
    if ((m & kTxFaults) || (s & kRxFaults)) {
        const bool rxOnlyOver = !(m & kTxFaults) && ((s & kRxFaults) == (1u << 25));
        if (rxOnlyOver) {
            setRxPaused(true);
            for (unsigned d = 0; d < 64u && (gUart[0x804 / 4] & 0x1ffffffu); ++d) (void)gUart[0x780 / 4];
            writeReg(gUart, G_S_CLEAR, kRxFaults);
            setRxPaused(false);
            if (__atomic_exchange_n(&gIrqMasked, 0u, __ATOMIC_ACQ_REL)) armcpu_spi_mask(kBtIrq, false);
            return;
        }
        armcpu_spi_mask(kBtIrq, true);
        gReceiver = false;
        qbt_fail(gCore, -EIO);
        return;
    }
    for (unsigned words = 0;;) {
        if (gPos < gCount) {
            gPos += qbt_receive(gCore, gPartial + gPos, gCount - gPos);
            if (gPos < gCount) { setRxPaused(true); break; }
        }
        const uint32_t f = gUart[0x804 / 4];
        if (!(f & 0x1ffffffu)) { setRxPaused(false); break; }
        if (words == 256u) { wake(nullptr); break; }
        uint32_t w = gUart[0x780 / 4];
        gCount = 4u;
        gPos = 0u;
        ++words;
        const unsigned last = (f >> 28) & 7u;
        if ((f & 0x1ffffffu) == 1u && (f >> 31) && last && last < 4u) gCount = last;
        for (unsigned i = 0; i < gCount; ++i, w >>= 8) gPartial[i] = uint8_t(w);
        gRxBytes += gCount;
    }
    if (__atomic_exchange_n(&gIrqMasked, 0u, __ATOMIC_ACQ_REL)) armcpu_spi_mask(kBtIrq, false);
}

void *allocBuf(void *, size_t n) { return IOMallocData(n); }
void freeBuf(void *, void *p, size_t n) { IOFreeData(p, n); }
size_t nativeRx(void *, const uint8_t *p, size_t n) { return qbt_transport_receive(p, static_cast<uint32_t>(n)); }
int fwGet(void *, const char *name, const uint8_t **data, size_t *size) {
    uint8_t *buf = nullptr;
    const int e = sheng_bt_firmware_read(name, &buf, size);
    *data = buf;
    return -e;
}
void fwPut(void *, const uint8_t *data, size_t size) {
    sheng_bt_firmware_release(const_cast<uint8_t *>(data), size);
}
void btLog(void *, int level, const char *line) {
    if (level <= 4) printf("[meizu21-bt] %s\n", line);
}

bool deriveBdAddr() {
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    OSData *id = chosen ? OSDynamicCast(OSData, chosen->getProperty("unique-chip-id")) : nullptr;
    uint64_t hash = 0xcbf29ce484222325ULL;
    const char domain[] = "meizu21-bluetooth";
    for (unsigned i = 0; i < sizeof(domain) - 1u; ++i) hash = (hash ^ uint8_t(domain[i])) * 0x100000001b3ULL;
    if (id && id->getLength() >= 4u) {
        const uint8_t *b = static_cast<const uint8_t *>(id->getBytesNoCopy());
        for (unsigned i = 0; i < id->getLength(); ++i) hash = (hash ^ b[i]) * 0x100000001b3ULL;
    }
    OSSafeReleaseNULL(chosen);
    for (unsigned i = 0; i < 6u; ++i) gBdAddr[i] = uint8_t(hash >> (8u * i));
    gBdAddr[5] = (gBdAddr[5] & ~1u) | 2u; /* locally administered unicast */
    return true;
}

int powerOn() {
    if (gPowered) return 0;
    if (!gGcc)  gGcc  = mapMmio(0x00100000ULL, 0x80000u);
    if (!gUart) gUart = mapMmio(0x00898000ULL, 0x4000u);
    if (!gPins) gPins = mapMmio(0x0f100000ULL, 0x20000u);
    if (!gGcc || !gUart || !gPins) return -ENOMEM;

    if (meizu_wcn_pmu_power_on() != 0) {
        printf("[meizu21-bt] WCN7850 8-rail PMU power-on failed\n");
        return -EIO;
    }

    constexpr uint32_t kVoteMask = 0x40fu;
    meizu_wcn_rsc_lock(1);
    const uint32_t old = gGcc[0x52010 / 4];
    if (old != UINT32_MAX && (old & kVoteMask) != kVoteMask) writeReg(gGcc, 0x52010, old | kVoteMask);
    meizu_wcn_rsc_lock(0);
    if (old == UINT32_MAX) return -ENODEV;

    bool clocks = false;
    const unsigned cb[] = {0x232a4u, 0x23294u, 0x2328cu, 0x23290u, 0x1e754u};
    for (unsigned i = 0; i < 50u && !clocks; ++i) {
        clocks = true;
        for (unsigned j = 0; j < 5u; ++j) {
            const uint32_t v = gGcc[cb[j] / 4];
            if (v == UINT32_MAX || ((v >> 31) && !((j == 2u || j == 3u) && (v & 2u)))) clocks = false;
        }
        if (!clocks) IODelay(10);
    }
    if (!clocks) return -ETIMEDOUT;

    const uint32_t fw = gUart[G_FW_REV / 4];
    if (((fw >> 8) & 255u) != 2u || (gUart[0x64 / 4] & 1u) || (gUart[G_STATUS / 4] & 0x1001u)) return -ENOTSUP;
    gDepth = (gUart[0xe24 / 4] >> 16) & 0xffu;
    const unsigned rxDepth = (gUart[0xe28 / 4] >> 16) & 0xffu;
    if (gDepth < 4u || rxDepth < 4u) return -ENXIO;

    int e = setBaud(nullptr, 115200u);
    if (e) return e;

    /* Hold BT_EN (GPIO 17) low while programming UART engine, then release high. */
    writeReg(gPins, 17u * 4096u + 4u, 0u);
    writeReg(gPins, 17u * 4096u, 0x3c0u);
    IOSleep(100);

    writeReg(gUart, G_IRQ_EN, 0u);
    writeReg(gUart, 0xe18u, 0u);
    writeReg(gUart, G_DMA_MODE, 0u);
    setBits(gUart, G_CGC, 0x7fu, 0x7fu);
    writeReg(gUart, G_OUTPUT, 0x7fu);
    writeReg(gUart, G_FORCE_DEFAULT, 1u);
    writeReg(gUart, 0x240u, 0x431cu);
    writeReg(gUart, G_LOOPBACK, 0u);
    writeReg(gUart, G_TX_CFG, 0u);
    writeReg(gUart, G_RX_CFG, 0u);
    writeReg(gUart, G_TX_WORD, 8u);
    writeReg(gUart, G_RX_WORD, 8u);
    writeReg(gUart, G_TX_STOP, 0u);
    writeReg(gUart, G_TX_PARITY, 0u);
    writeReg(gUart, G_RX_PARITY, 0u);
    writeReg(gUart, G_RX_STALE, 160u);
    writeReg(gUart, G_TX_PACK0, (0xeu | (0x10eu << 10)));
    writeReg(gUart, G_TX_PACK1, (0x20eu | (0x30fu << 10)));
    writeReg(gUart, G_RX_PACK0, (0xeu | (0x10eu << 10)));
    writeReg(gUart, G_RX_PACK1, (0x20eu | (0x30fu << 10)));
    writeReg(gUart, G_BYTE_GRAN, 0u);
    writeReg(gUart, G_RX_WM, 1u);
    writeReg(gUart, G_RX_RFR_WM, rxDepth - 2u);

    writeReg(gPins, 17u * 4096u + 4u, 2u);
    IOSleep(150);

    /* SM8650 QUP2 SE6 active pin mux: GPIO 24..27 CTS/RTS/TX/RX. */
    const unsigned active[] = {4u, 5u, 7u, 4u};
    for (unsigned i = 0; i < 4u; ++i) writeReg(gPins, (24u + i) * 4096u, active[i]);

    IOLockLock(gFlowLock);
    gFlowEn = true;
    gRxPaused = false;
    writeRfrLocked();
    IOLockUnlock(gFlowLock);

    if (!gIrqAttached) {
        if (armcpu_spi_attach(kBtIrq, false, btIrqHandler, nullptr, nullptr, nullptr)) return -EIO;
        gIrqAttached = true;
    }
    writeReg(gUart, G_M_CLEAR, UINT32_MAX);
    writeReg(gUart, G_S_CLEAR, UINT32_MAX);
    writeReg(gUart, G_M_IRQ_EN, (1u << 31) | kTxDone | kTxFaults);
    writeReg(gUart, G_S_IRQ_EN, kRxEvents | kRxFaults);
    writeReg(gUart, G_S_CMD, (1u << 27) | (1u << 7));
    gReceiver = true;
    gCount = gPos = 0u;
    writeReg(gUart, G_IRQ_EN, 12u);
    armcpu_spi_mask(kBtIrq, false);

    gPowered = true;
    struct qbt_config cfg = {
        QBT_SOC_WCN7850,
        115200u,
        3000000u,
        {gBdAddr[0], gBdAddr[1], gBdAddr[2], gBdAddr[3], gBdAddr[4], gBdAddr[5]},
        true,
        true,
    };
    e = qbt_start(gCore, &cfg);
    if (e) return e;
    return 0;
}

int powerOff() {
    if (!gPowered) return 0;
    qbt_set_service(gCore, false);
    gService = false;
    if (gReceiver) (void)qbt_shutdown(gCore);
    armcpu_spi_mask(kBtIrq, true);
    gReceiver = false;
    writeReg(gUart, G_IRQ_EN, 0u);
    writeReg(gPins, 17u * 4096u + 4u, 0u);
    IOSleep(100);
    gPowered = false;
    return 0;
}

int requestPower(void *, bool enabled) {
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&gPowerReq, &expected, enabled ? 1u : 2u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return EBUSY;
    wake(nullptr);
    return 0;
}

void reportPower(bool enabled, int error) {
    struct qbt_info info{};
    qbt_get_info(gCore, &info);
    native_bluetooth_stats[17] = info.product;
    native_bluetooth_stats[18] = info.soc;
    native_bluetooth_stats[19] = (uint32_t(info.rom) << 16) | info.patch;
    qbt_transport_power_result(enabled, error < 0 ? -error : error, info.firmware, info.baud);
    native_bluetooth_stats[0] = error ? 3u : (enabled ? 2u : 0u);
    native_bluetooth_stats[1] = static_cast<uint64_t>(static_cast<int64_t>(error));
    printf("[meizu21-bt] power=%u result=%d baud=%u soc=%#x\n", enabled ? 1u : 0u, error, info.baud, info.soc);
}

void worker(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "meizu21-bt");
    gFlowLock = IOLockAlloc();
    struct qbt_platform ops = {
        nullptr, allocBuf, freeBuf, nowNs, uartWrite, idleTx, setBaud, setFlow,
        clockVote, pump, waitUntil, nativeRx, fwGet, fwPut, btLog, nullptr,
    };
    gCore = qbt_create(&ops);
    if (!gCore) { native_bluetooth_stats[0] = 3u; return; }
    struct qbt_transport_ops transport = {nullptr, wake, requestPower};
    if (qbt_transport_init(&transport)) { native_bluetooth_stats[0] = 3u; return; }

    /* Let Wi-Fi finish WLAN_EN / shared PMU sequencing first if enabled. */
    unsigned wifi = 0;
    PE_parse_boot_argn("wifi", &wifi, sizeof(wifi));
    if (wifi >= 2u) {
        const uint64_t end = nowNs(nullptr) + 15000000000ULL;
        while (nowNs(nullptr) < end) {
            const int32_t st = static_cast<int32_t>(native_wifi_stats[0]);
            if (st < 0 || st >= 17) break;
            waitUntil(nullptr, nowNs(nullptr) + 10000000ULL);
        }
    }

    int e = powerOn();
    if (e) (void)powerOff();
    reportPower(true, e);

    uint64_t health = nowNs(nullptr) + 1000000000ULL;
    for (;;) {
        const uint32_t cmd = __atomic_exchange_n(&gPowerReq, 0u, __ATOMIC_ACQ_REL);
        if (cmd) {
            e = (cmd == 1u) ? powerOn() : powerOff();
            if (e && cmd == 1u) (void)powerOff();
            reportPower(cmd == 1u, e);
        }
        if (gPowered) {
            pump(nullptr);
            const bool active = qbt_transport_active();
            if (active != gService) { qbt_set_service(gCore, active); gService = active; }
            const uint32_t want = __atomic_load_n(&gAwdlWant, __ATOMIC_ACQUIRE);
            if (want != gAwdlApplied) { gAwdlApplied = want; qbt_set_wifi_coex(gCore, want != 0u); }
            uint8_t tx[2048];
            size_t room = qbt_transmit_capacity(gCore);
            if (room > sizeof(tx)) room = sizeof(tx);
            if (room) {
                const uint32_t n = qbt_transport_tx_take(tx, static_cast<uint32_t>(room));
                if (n && qbt_transmit(gCore, tx, n)) (void)0;
            }
            qbt_step(gCore);
            struct qbt_info info{};
            qbt_get_info(gCore, &info);
            if (info.state == 3 || !gReceiver) {
                (void)powerOff();
                reportPower(false, info.state == 3 ? info.error : -EIO);
            }
        }
        const uint64_t t = nowNs(nullptr);
        if (t >= health) {
            native_bluetooth_stats[2] = gBaud;
            native_bluetooth_stats[3] = gTxBytes;
            native_bluetooth_stats[4] = gRxBytes;
            native_bluetooth_stats[5] = gIrqCount;
            health = t + 1000000000ULL;
        }
        uint64_t deadline = gPowered ? qbt_deadline(gCore) : UINT64_MAX;
        if (health < deadline) deadline = health;
        if (!deadline) { thread_yield_to_preemption(); continue; }
        waitUntil(nullptr, deadline);
    }
}

} // namespace

extern "C" void sheng_bt_set_awdl_coex(int active) {
    __atomic_store_n(&gAwdlWant, active ? 1u : 0u, __ATOMIC_RELEASE);
    if (__atomic_load_n(&gStarted, __ATOMIC_ACQUIRE)) wake(nullptr);
}

extern "C" void sheng_bluetooth_probe(void) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("bluetooth", &enabled, sizeof(enabled)) || !enabled) return;
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&gStarted, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    native_bluetooth_stats[0] = 1u;
    deriveBdAddr();
    printf("[meizu21-bt] probe start (QUP2 SE6 0x898000 FIFO, INTID 493, BT_EN GPIO 17)\n");
    thread_t thread = nullptr;
    if (kernel_thread_start(worker, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    else native_bluetooth_stats[0] = 3u;
}
