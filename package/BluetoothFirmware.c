/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Meizu 21 (SM8650) WCN7850 Bluetooth firmware provider: extracts pinned OEM blobs
 * (hmtbtfw20.tlv and board-specific hmtnv20_m2461.bin -> hmtnv20.bin) from NGPUADD2. */
#include <sys/param.h>
#include <sys/systm.h>
#include <IOKit/IOLib.h>
#include <string.h>
#include "BluetoothFirmware.h"
#include "MeizuAddonUfs.h"

static const char *map_bt_addon_path(const char *name) {
    if (!name || strncmp(name, "qca/", 4) != 0) return NULL;
    const char *base = name + 4;
    if (!strncmp(base, "hmtbtfw", 7)) return "firmware/qca/hmtbtfw20.tlv";
    if (!strncmp(base, "hmtnv", 5)) return "firmware/qca/hmtnv20.bin";
    return NULL;
}

int sheng_bt_firmware_read(const char *name, uint8_t **data, size_t *size) {
    if (!data || !size) return EINVAL;
    *data = NULL;
    *size = 0;
    const char *addon_path = map_bt_addon_path(name);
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

void sheng_bt_firmware_release(uint8_t *data, size_t size) {
    if (data && size) IOFreeData(data, size);
}
