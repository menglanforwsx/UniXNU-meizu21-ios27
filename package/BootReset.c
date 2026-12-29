// SPDX-License-Identifier: BSD-2-Clause-Patent
// Meizu 21 (SM8650) minimal PSCI reset hooks for BootLog/SourceStorage.
// Avoids SM8550-specific SPMI SDAM writes; Fastboot remains reachable via Power + Vol Down.
#include <kern/misc_protos.h>
#include <string.h>

enum {
    PsciVersion = 0x84000000u,
    PsciFeatures = 0x8400000au,
    PsciSystemOff = 0x84000008u,
    PsciSystemReset = 0x84000009u,
    PsciSystemReset2_32 = 0x84000012u,
    PsciSystemReset2_64 = 0xc4000012u,
};

volatile int32_t boot_reset_wdt_stats[4];

static uint64_t psci(uint64_t fid, uint64_t a1) {
    register uint64_t x0 __asm__("x0") = fid;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = 0;
    register uint64_t x3 __asm__("x3") = 0;
    __asm__ volatile("smc #0"
                     : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                     :
                     : "memory", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
                       "x12", "x13", "x14", "x15", "x16", "x17");
    return x0;
}

int boot_reset_probe(char *text, unsigned cap) {
    const uint64_t ver = psci(PsciVersion, 0);
    const int64_t f_reset = (int64_t)psci(PsciFeatures, PsciSystemReset);
    const int64_t f2_32 = (int64_t)psci(PsciFeatures, PsciSystemReset2_32);
    const int64_t f2_64 = (int64_t)psci(PsciFeatures, PsciSystemReset2_64);
    if (text && cap) {
        snprintf(text, cap, "psci v%x reset=%lld reset2_32=%lld reset2_64=%lld (meizu21)",
                 (unsigned)ver, (long long)f_reset, (long long)f2_32, (long long)f2_64);
    }
    return 0;
}

int boot_reset_mark_bootloader(char *text, unsigned cap) {
    if (text && cap) snprintf(text, cap, "spmi mark skipped on sm8650");
    return -1;
}

int boot_reset_watchdog(uint32_t ms, char *text, unsigned cap) {
    (void)ms;
    if (text && cap) snprintf(text, cap, "gh-wdt skipped on sm8650");
    return -1;
}

void boot_reset_watchdog_stop(void) {}

int boot_reset_wdt_active(void) { return 0; }

int boot_reset_bootloader(char *text, unsigned cap) {
    if (text && cap) snprintf(text, cap, "psci reset");
    psci(PsciSystemReset, 0);
    return -1;
}

void boot_reset_psci_emergency(void) {
    psci(PsciSystemReset, 0);
}

void boot_reset_psci_poweroff(void) {
    psci(PsciSystemOff, 0);
    for (;;) __asm__ volatile("wfi");
}
