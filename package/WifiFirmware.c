/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Meizu 21 (SM8650) WCN7850 Wi-Fi firmware provider: extracts pinned OEM blobs
 * directly from the unified NGPUADD2 addon (RAMDisk or userdata+16GiB UFS slot). */
#include <sys/param.h>
#include <sys/systm.h>
#include <IOKit/IOLib.h>
#include <string.h>
#include "WifiFirmware.h"
#include "MeizuAddonUfs.h"

static const char *map_wifi_addon_path(const char *name) {
    if (!name) return NULL;
    if (!strcmp(name, "amss.bin") || !strcmp(name, "amss20.bin"))
        return "firmware/ath12k/WCN7850/hw2.0/amss.bin";
    if (!strcmp(name, "m3.bin") || !strcmp(name, "phy_ucode20.elf"))
        return "firmware/ath12k/WCN7850/hw2.0/m3.bin";
    if (!strcmp(name, "board-2.bin"))
        return "firmware/ath12k/WCN7850/hw2.0/board-2.bin";
    if (!strcmp(name, "qdss_cfg.bin") || !strcmp(name, "qdss_trace_config.cfg"))
        return "firmware/ath12k/WCN7850/hw2.0/qdss_cfg.bin";
    return NULL;
}

int sheng_wifi_firmware_read(const char *name, uint8_t **data, size_t *size) {
    if (!data || !size) return EINVAL;
    *data = NULL;
    *size = 0;
    const char *addon_path = map_wifi_addon_path(name);
    if (!addon_path) return ENOENT;

    uint8_t *raw = NULL;
    size_t len = 0;
    const int rc = meizu21_addon_extract(addon_path, &raw, &len);
    if (rc != 0 || !raw || !len) return (rc == -2) ? EAGAIN : EIO;

    uint8_t *copy = (uint8_t *)IOMallocData(len);
    if (!copy) {
        meizu21_addon_free(raw, len);
        return ENOMEM;
    }
    memcpy(copy, raw, len);
    meizu21_addon_free(raw, len);
    *data = copy;
    *size = len;
    return 0;
}
