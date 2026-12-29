// SPDX-License-Identifier: BSD-2-Clause-Patent
// Boot-arg gated AppleSmartBattery probe (defaults ON when adsp=2; battery=0 disables).
#include <IOKit/IOService.h>
#include <libkern/c++/OSMetaClass.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" void native_battery_static_init(void) __asm__("__GLOBAL__sub_I_MeizuBattery.cpp");
extern "C" void meizu_battery_start(void);
extern "C" { volatile int32_t native_battery_stats[16]; }

extern "C" void meizu_battery_probe(void) {
    unsigned enabled = 0, adsp = 2;
    if (!PE_parse_boot_argn("battery", &enabled, sizeof(enabled))) {
        PE_parse_boot_argn("adsp", &adsp, sizeof(adsp));
        enabled = (adsp == 2u) ? 1u : 0u;
    }
    if (enabled != 1u || native_battery_stats[0]) return;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) { native_battery_stats[0] = -10; return; }
    native_battery_static_init();
    if (OSMetaClass::postModLoad(handle)) { native_battery_stats[0] = -11; return; }
    meizu_battery_start();
}
