// SPDX-License-Identifier: BSD-2-Clause-Patent
// Meizu 21 (M2461 / SM8650) native USB-C device mode behind AppleUSBXDCI + AppleUSBDeviceMux.
// Boot-arg: usb=1 (default ON; usb=0 disables). Skips automatically if qcom-usb-debug is active.
#include <IOKit/IOLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>
#include <stdint.h>

extern kmod_info_t g_kernel_kmod_info;

extern "C" {
extern kern_return_t OSKextLoadKextWithIdentifier(const char *);
extern void qcom_dwc3_static_init(void) __asm__("__GLOBAL__sub_I_QcomDwc3.cpp");
extern bool qcom_dwc3_bring_up(void);
extern void qcom_dwc3_publish(void);
extern void qcom_dwc3_diag(bool cycle);
extern volatile uint32_t native_usb_stats[54];
}

namespace {
constexpr uint32_t kExpectedXdciSize = 0x2650;

void usbWorker(void *arg, wait_result_t) {
    const unsigned mode = static_cast<unsigned>(reinterpret_cast<uintptr_t>(arg));
    IOSleep(2000);

    if (!qcom_dwc3_bring_up()) {
        printf("[meizu21-usb] bring_up failed st=%d id=%#x gdsc=%#x/%#x smmu=%#x rep=%#x rails=%#x\n",
               (int32_t)native_usb_stats[0], native_usb_stats[1],
               native_usb_stats[5], native_usb_stats[6],
               native_usb_stats[7], native_usb_stats[8], native_usb_stats[9]);
        return;
    }

    const kern_return_t xdciLoad = OSKextLoadKextWithIdentifier("com.apple.driver.AppleUSBXDCI");
    native_usb_stats[21] = (uint32_t)xdciLoad;
    if (xdciLoad != KERN_SUCCESS) {
        native_usb_stats[0] = (uint32_t)-10;
        printf("[meizu21-usb] AppleUSBXDCI load failed kr=%#x\n", (uint32_t)xdciLoad);
        return;
    }
    const kern_return_t muxLoad = OSKextLoadKextWithIdentifier("com.apple.driver.AppleUSBDeviceMux");

    uint32_t xdciSize = 0;
    if (const OSSymbol *sym = OSSymbol::withCString("AppleUSBXDCI")) {
        if (const OSMetaClass *meta = OSMetaClass::getMetaClassWithName(sym)) xdciSize = meta->getClassSize();
        sym->release();
    }
    if (xdciSize != kExpectedXdciSize) {
        native_usb_stats[0] = (uint32_t)-11;
        printf("[meizu21-usb] AppleUSBXDCI size mismatch got=%#x want=%#x\n", xdciSize, kExpectedXdciSize);
        return;
    }

    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) { native_usb_stats[0] = (uint32_t)-11; return; }
    qcom_dwc3_static_init();
    if (OSMetaClass::postModLoad(handle) != KERN_SUCCESS) { native_usb_stats[0] = (uint32_t)-11; return; }

    qcom_dwc3_publish();
    printf("[meizu21-usb] ready st=%d id=%#x rep=%#x smmu=%#x rails=%#x mux=%#x\n",
           (int32_t)native_usb_stats[0], native_usb_stats[1], native_usb_stats[8],
           native_usb_stats[7], native_usb_stats[9], (uint32_t)muxLoad);
    if (mode >= 2u) qcom_dwc3_diag(mode >= 3u);
}
} // namespace

extern "C" void meizu_usb_probe(void) {
    unsigned mode = 1;
    PE_parse_boot_argn("usb", &mode, sizeof(mode));
    if (mode == 0u) return;
    unsigned usbDebug = 0;
    if (PE_parse_boot_argn("qcom-usb-debug", &usbDebug, sizeof(usbDebug)) && usbDebug != 0u) return;
    thread_t th = nullptr;
    if (kernel_thread_start(usbWorker, reinterpret_cast<void *>((uintptr_t)mode), &th) == KERN_SUCCESS)
        thread_deallocate(th);
}
