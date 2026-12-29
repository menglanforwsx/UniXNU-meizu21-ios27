// SPDX-License-Identifier: BSD-2-Clause-Patent
// Meizu 21 (SM8650) AppleSmartBattery (IOPMPowerSource) fed by ADSP PMIC GLINK battmgr,
// with shared UCSI (owner 32779) dispatch for QcomDwc3 USB-C device mode.
#include <IOKit/IOLib.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" {
#include "MeizuBattmgr.h"
#include "ShengAdsp.h"
}

extern "C" {
extern volatile int32_t native_battery_stats[16];
volatile int32_t sheng_battery_ac_connected = -1;
ShengAdspChannel *sheng_adsp_channel(const char *, uint32_t, uint32_t, int, const ShengAdspClient *, void *) __attribute__((weak_import));
int sheng_adsp_send(ShengAdspChannel *, const void *, uint32_t) __attribute__((weak_import));
void qcom_dwc3_vbus(int) __attribute__((weak_import));
uint32_t qcom_ucsi_start(uint8_t *) __attribute__((weak_import));
uint32_t qcom_ucsi_receive(const uint8_t *, uint32_t, uint8_t *) __attribute__((weak_import));
uint32_t qcom_ucsi_tick(uint8_t *) __attribute__((weak_import));
bool qcom_ucsi_polling(void) __attribute__((weak_import));
}

namespace {
constexpr uint32_t kRequestMs = 2000u;
constexpr uint32_t kRefreshMs = 15000u;
constexpr uint32_t kRingSlots = 16u;
constexpr uint32_t kMaxMsg    = 560u;

uint64_t nowMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}
} // namespace

class AppleSmartBattery : public IOPMPowerSource {
    OSDeclareDefaultStructors(AppleSmartBattery)
    IOWorkLoop *loop = nullptr;
    IOTimerEventSource *reqTimer = nullptr;
    IOTimerEventSource *refTimer = nullptr;
    IOTimerEventSource *ucsiTimer = nullptr;
    IOInterruptEventSource *inbox = nullptr;
    IOSimpleLock *ringLock = nullptr;
    struct { uint32_t len; uint8_t data[kMaxMsg]; } ring[kRingSlots];
    uint32_t head = 0, count = 0;
    volatile uint32_t chUp = 0, chChanged = 0;
    bool wasUp = false, published = false;
    int lastUsbOn = -1, bootMv = 0;
    char serial[24] = {};
    MeizuBattmgr bm;
    ShengAdspChannel *ch = nullptr;
    uint8_t ucsiBuf[kMaxMsg];

    static void dspState(void *ctx, int up) {
        auto *s = static_cast<AppleSmartBattery *>(ctx);
        __atomic_store_n(&s->chUp, up ? 1u : 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&s->chChanged, 1u, __ATOMIC_RELEASE);
        if (s->inbox) s->inbox->interruptOccurred(nullptr, nullptr, 0);
    }

    static void dspReceive(void *ctx, const uint8_t *data, uint32_t len) {
        auto *s = static_cast<AppleSmartBattery *>(ctx);
        if (!data || !len || len > kMaxMsg) return;
        IOSimpleLockLock(s->ringLock);
        if (s->count < kRingSlots) {
            auto &slot = s->ring[(s->head + s->count) % kRingSlots];
            slot.len = len;
            memcpy(slot.data, data, len);
            s->count++;
        }
        IOSimpleLockUnlock(s->ringLock);
        if (s->inbox) s->inbox->interruptOccurred(nullptr, nullptr, 0);
    }

    void ucsiSend(uint32_t len) {
        if (len && ch && sheng_adsp_send) (void)sheng_adsp_send(ch, ucsiBuf, len);
        if (ucsiTimer && qcom_ucsi_polling && qcom_ucsi_polling()) ucsiTimer->setTimeoutMS(250);
    }

    void pumpNext() {
        if (!wasUp || !ch || !sheng_adsp_send) return;
        uint8_t req[MEIZU_BM_REQUEST_BYTES];
        const uint32_t n = meizu_battmgr_request(&bm, req);
        if (!n) return;
        if (sheng_adsp_send(ch, req, n) == 0) reqTimer->setTimeoutMS(kRequestMs);
        else native_battery_stats[15] = native_battery_stats[15] + 1;
    }

    void setNum(const char *k, int64_t v, unsigned bits = 32) {
        const OSSymbol *sym = OSSymbol::withCString(k);
        OSNumber *n = OSNumber::withNumber((unsigned long long)v, bits);
        if (sym && n) setPSProperty(sym, n);
        OSSafeReleaseNULL(n); OSSafeReleaseNULL(sym);
    }

    void setStr(const char *k, const char *v) {
        const OSSymbol *sym = OSSymbol::withCString(k);
        OSString *s = OSString::withCString(v);
        if (sym && s) setPSProperty(sym, s);
        OSSafeReleaseNULL(s); OSSafeReleaseNULL(sym);
    }

    void setBool(const char *k, bool v) {
        const OSSymbol *sym = OSSymbol::withCString(k);
        if (sym) setPSProperty(sym, v ? kOSBooleanTrue : kOSBooleanFalse);
        OSSafeReleaseNULL(sym);
    }

    static void dictNum(OSDictionary *d, const char *k, int64_t v) {
        OSNumber *n = OSNumber::withNumber((unsigned long long)v, 32);
        if (n) { d->setObject(k, n); n->release(); }
    }

    void initSerial() {
        uint64_t h = 14695981039346656037ULL;
        IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
        OSData *id = chosen ? OSDynamicCast(OSData, chosen->getProperty("unique-chip-id")) : nullptr;
        if (id && id->getLength() > 0 && id->getBytesNoCopy()) {
            const uint8_t *p = static_cast<const uint8_t *>(id->getBytesNoCopy());
            for (unsigned i = 0; i < id->getLength(); ++i) { h ^= p[i]; h *= 1099511628211ULL; }
            snprintf(serial, sizeof(serial), "M2461%012llX", (unsigned long long)(h & 0xffffffffffffULL));
        } else {
            snprintf(serial, sizeof(serial), "M2461BAT000001");
        }
        OSSafeReleaseNULL(chosen);
    }

    void publishSnapshot() {
        MeizuBatterySnapshot s;
        if (!meizu_battmgr_snapshot(&bm, nowMs(), &s)) return;

        setBatteryInstalled(s.present);
        setExternalConnected(s.external);
        setExternalChargeCapable(s.external);
        setBool("AppleRawExternalConnected", s.external);
        setIsCharging(s.charging);
        setBool("FullyCharged", s.fully_charged);
        setAtWarnLevel(s.warn);
        setAtCriticalLevel(s.critical);
        setCurrentCapacity((unsigned)s.percent);
        setMaxCapacity(100);
        setVoltage((unsigned)(s.voltage_mv > 0 ? s.voltage_mv : 0));
        setAmperage(s.current_ma);
        if (s.cycles_valid) setCycleCount((unsigned)s.cycles);
        setAdapterInfo(s.external ? 1 : 0);

        setStr(kIOPMPSBatteryHealthKey, "Good");
        setNum("PermanentFailureStatus", 0);
        setNum("InstantAmperage", s.current_ma);
        if (s.voltage_mv > 0) {
            if (bootMv <= 0) bootMv = s.voltage_mv;
            setNum("AppleRawBatteryVoltage", s.voltage_mv);
            setNum("BootVoltage", bootMv);
        }
        if (s.temp_valid) {
            setNum("Temperature", s.temp_centi_c);
            setNum("VirtualTemperature", s.temp_centi_c);
        }
        if (s.raw_mah > 0) setNum("AppleRawCurrentCapacity", s.raw_mah);
        if (s.full_mah > 0) { setNum("AppleRawMaxCapacity", s.full_mah); setNum("NominalChargeCapacity", s.full_mah); }
        if (s.design_mah > 0) setNum("DesignCapacity", s.design_mah);
        setNum("MaximumCapacityPercent", s.max_cap_pct);
        if (serial[0]) setStr("Serial", serial);

        if (OSDictionary *bd = OSDictionary::withCapacity(10)) {
            if (s.cycles_valid) dictNum(bd, "CycleCount", s.cycles);
            if (s.design_mah > 0) dictNum(bd, "DesignCapacity", s.design_mah);
            if (s.full_mah > 0) { dictNum(bd, "FullChargeCapacity", s.full_mah); dictNum(bd, "MaxCapacity", s.full_mah); }
            dictNum(bd, "MaximumCapacityPercent", s.max_cap_pct);
            dictNum(bd, "StateOfCharge", s.percent);
            if (s.voltage_mv > 0) dictNum(bd, "Voltage", s.voltage_mv);
            const OSSymbol *k = OSSymbol::withCString("BatteryData");
            if (k) setPSProperty(k, bd);
            OSSafeReleaseNULL(k);
            bd->release();
        }

        __atomic_store_n(&sheng_battery_ac_connected, s.external ? 1 : 0, __ATOMIC_RELEASE);
        if (s.external != lastUsbOn) {
            lastUsbOn = s.external;
            if (qcom_dwc3_vbus) qcom_dwc3_vbus(s.external ? 1 : 0);
        }

        native_battery_stats[0] = 4;
        native_battery_stats[1] = s.percent;
        native_battery_stats[2] = s.voltage_mv;
        native_battery_stats[3] = s.external;
        native_battery_stats[4] = s.charging;
        native_battery_stats[5] = s.temp_centi_c;
        native_battery_stats[6] = (int32_t)bm.cycles;

        if (!published) {
            registerService();
            published = true;
            printf("[meizu21-battery] AppleSmartBattery published: %d%% %dmV ext=%d chg=%d\n",
                   s.percent, s.voltage_mv, s.external, s.charging);
        }
        updateStatus();
    }

    static void inboxAction(OSObject *owner, IOInterruptEventSource *, int) {
        auto *self = OSDynamicCast(AppleSmartBattery, owner);
        if (!self) return;

        if (__atomic_exchange_n(&self->chChanged, 0u, __ATOMIC_ACQ_REL)) {
            const bool up = __atomic_load_n(&self->chUp, __ATOMIC_ACQUIRE) != 0u;
            if (up && !self->wasUp) {
                self->wasUp = true;
                native_battery_stats[0] = 3;
                uint8_t sub[MEIZU_BM_SUB_BYTES];
                if (sheng_adsp_send) (void)sheng_adsp_send(self->ch, sub, meizu_battmgr_subscribe(sub));
                if (qcom_ucsi_start) self->ucsiSend(qcom_ucsi_start(self->ucsiBuf));
                if (meizu_battmgr_begin(&self->bm)) self->pumpNext();
                self->refTimer->setTimeoutMS(kRefreshMs);
            } else if (!up && self->wasUp) {
                self->wasUp = false;
                self->reqTimer->cancelTimeout();
                self->refTimer->cancelTimeout();
                meizu_battmgr_disconnect(&self->bm);
            }
        }

        for (;;) {
            uint8_t data[kMaxMsg];
            uint32_t len = 0;
            IOSimpleLockLock(self->ringLock);
            if (self->count) {
                auto &slot = self->ring[self->head];
                len = slot.len;
                memcpy(data, slot.data, len);
                self->head = (self->head + 1u) % kRingSlots;
                self->count--;
            }
            IOSimpleLockUnlock(self->ringLock);
            if (!len) break;

            if (qcom_ucsi_receive && len >= 4u) {
                const uint32_t ownerId = (uint32_t)data[0] | ((uint32_t)data[1] << 8) |
                                         ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
                if (ownerId == 32779u) {
                    self->ucsiSend(qcom_ucsi_receive(data, len, self->ucsiBuf));
                    continue;
                }
            }
            const int r = meizu_battmgr_receive(&self->bm, data, len, nowMs());
            if (r == MeizuBmAnswer) {
                self->reqTimer->cancelTimeout();
                self->pumpNext();
            } else if (r == MeizuBmCycleDone) {
                self->reqTimer->cancelTimeout();
                self->publishSnapshot();
            } else if (r == MeizuBmNotification) {
                if (meizu_battmgr_begin(&self->bm)) self->pumpNext();
            }
        }
    }

    static void reqAction(OSObject *owner, IOTimerEventSource *) {
        auto *self = OSDynamicCast(AppleSmartBattery, owner);
        if (!self || !self->wasUp) return;
        const int r = meizu_battmgr_timeout(&self->bm, nowMs());
        if (r == MeizuBmAnswer) self->pumpNext();
        else if (r == MeizuBmCycleDone) self->publishSnapshot();
    }

    static void refAction(OSObject *owner, IOTimerEventSource *sender) {
        auto *self = OSDynamicCast(AppleSmartBattery, owner);
        if (!self || !self->wasUp) return;
        if (meizu_battmgr_begin(&self->bm)) self->pumpNext();
        sender->setTimeoutMS(kRefreshMs);
    }

    static void ucsiAction(OSObject *owner, IOTimerEventSource *) {
        auto *self = OSDynamicCast(AppleSmartBattery, owner);
        if (self && self->wasUp && qcom_ucsi_tick) self->ucsiSend(qcom_ucsi_tick(self->ucsiBuf));
    }

public:
    bool startBattery() {
        initSerial();
        meizu_battmgr_init(&bm);
        loop = IOWorkLoop::workLoop();
        ringLock = IOSimpleLockAlloc();
        inbox = IOInterruptEventSource::interruptEventSource(this, &AppleSmartBattery::inboxAction);
        reqTimer = IOTimerEventSource::timerEventSource(this, &AppleSmartBattery::reqAction);
        refTimer = IOTimerEventSource::timerEventSource(this, &AppleSmartBattery::refAction);
        ucsiTimer = IOTimerEventSource::timerEventSource(this, &AppleSmartBattery::ucsiAction);
        if (!loop || !ringLock || !inbox || !reqTimer || !refTimer || !ucsiTimer ||
            loop->addEventSource(inbox) != kIOReturnSuccess ||
            loop->addEventSource(reqTimer) != kIOReturnSuccess ||
            loop->addEventSource(refTimer) != kIOReturnSuccess ||
            loop->addEventSource(ucsiTimer) != kIOReturnSuccess) {
            return false;
        }
        native_battery_stats[0] = 1;
        static const ShengAdspClient client = {&AppleSmartBattery::dspState, &AppleSmartBattery::dspReceive};
        ch = sheng_adsp_channel ? sheng_adsp_channel("PMIC_RTR_ADSP_APPS", 1024, 4, 0, &client, this) : nullptr;
        if (!ch) return false;
        native_battery_stats[0] = 2;
        inbox->interruptOccurred(nullptr, nullptr, 0);
        return true;
    }
};
OSDefineMetaClassAndStructors(AppleSmartBattery, IOPMPowerSource)

extern "C" void meizu_battery_start(void) {
    AppleSmartBattery *b = OSTypeAlloc(AppleSmartBattery);
    if (!b || !b->init() || !b->attach(IOService::getPlatform())) {
        OSSafeReleaseNULL(b);
        native_battery_stats[0] = -1;
        return;
    }
    if (!b->startBattery()) {
        native_battery_stats[0] = -2;
        b->detach(IOService::getPlatform());
        b->release();
        return;
    }
    b->release();
}
