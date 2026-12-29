/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Unified NGPUADD2 addon loader for Meizu 21 (M2461 / SM8650).
 * Reads /chosen/memory-map/GpuAddon if present; otherwise loads the NGPUADD2 blob
 * from the dedicated 64 MiB slot in UFS LUN 0 userdata at offset 16.0 GiB (LBA +4194304),
 * keeping boot_a strictly below Flyme 12.6.0.0A's 32.33 MiB vbmeta_offset ceiling.
 */
#ifndef MEIZU_ADDON_UFS_H
#define MEIZU_ADDON_UFS_H

#include <stddef.h>
#include <stdint.h>

#define MEIZU_ADDON_MAGIC           "NGPUADD2"
#define MEIZU_ADDON_HEADER_BYTES    24u
#define MEIZU_ADDON_ENTRY_BYTES     24u
#define MEIZU_ADDON_MAX_ENTRIES     2048u
#define MEIZU_ADDON_PATH_MAX        256u
#define MEIZU_ADDON_MAX_BYTES       (48ULL << 20)
/* Dedicated 64 MiB slot inside 512 GB userdata:
 *   [0 .. 15.49 GiB)      userdata-root.img (SHNGROOT v2)
 *   [16.00 .. 16.06 GiB)  NGPUADD2 Stage 3B addon slot (4194304 * 4096 B)
 *   [30.75 .. 460.75 GiB) 430 GiB persistent APFS Data volume
 */
#define MEIZU_ADDON_UFS_SLOT_LBA    4194304ULL
#define MEIZU_ADDON_UFS_SLOT_BLOCKS 16384ULL

#ifdef __cplusplus
extern "C" {
#endif

int meizu21_ufs_gpu_addon(const uint8_t **data, uint64_t *bytes);
int meizu21_addon_get(const uint8_t **data, uint64_t *bytes);
int meizu21_addon_extract(const char *path, uint8_t **out_data, size_t *out_size);
void meizu21_addon_free(uint8_t *data, size_t size);

#ifdef __cplusplus
}
#endif

#endif /* MEIZU_ADDON_UFS_H */
