/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* UFS-backed NGPUADD2 addon loader for Meizu 21 (SM8650). */
#include "MeizuAddonUfs.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <string.h>

extern "C" {
int native_ram_block_gpu_addon(const uint8_t **data, uint64_t *bytes) __attribute__((weak_import));
int native_ufs_part_find(const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks) __attribute__((weak_import));
int native_ufs_part_read(uint32_t lun, uint64_t lba, uint32_t blocks, void *dst) __attribute__((weak_import));
}

namespace {

IOLock *gAddonLock;
uint8_t *gAddonBuf;
uint64_t gAddonBytes;
uint64_t gAddonAlloc;
int gAddonState; /* 0 = untried, 1 = loaded, -1 = absent/invalid */

IOLock *ensureLock() {
    IOLock *l = __atomic_load_n(&gAddonLock, __ATOMIC_ACQUIRE);
    if (l) return l;
    IOLock *created = IOLockAlloc();
    IOLock *empty = nullptr;
    if (!__atomic_compare_exchange_n(&gAddonLock, &empty, created, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        if (created) IOLockFree(created);
        return empty;
    }
    return created;
}

inline uint32_t rdLe32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

inline uint64_t rdLe64(const uint8_t *p) {
    return static_cast<uint64_t>(rdLe32(p)) | (static_cast<uint64_t>(rdLe32(p + 4)) << 32);
}

} // namespace

extern "C" int meizu21_ufs_gpu_addon(const uint8_t **data, uint64_t *bytes) {
    if (!data || !bytes) return 0;
    *data = nullptr;
    *bytes = 0;

    if (__atomic_load_n(&gAddonState, __ATOMIC_ACQUIRE) == 1) {
        *data = gAddonBuf;
        *bytes = gAddonBytes;
        return 1;
    }
    if (__atomic_load_n(&gAddonState, __ATOMIC_ACQUIRE) < 0) return 0;

    IOLock *lock = ensureLock();
    if (lock) IOLockLock(lock);
    if (gAddonState == 1) {
        *data = gAddonBuf;
        *bytes = gAddonBytes;
        if (lock) IOLockUnlock(lock);
        return 1;
    }
    if (gAddonState < 0) {
        if (lock) IOLockUnlock(lock);
        return 0;
    }

    if (!native_ufs_part_find || !native_ufs_part_read) {
        if (lock) IOLockUnlock(lock);
        return 0;
    }

    uint32_t lun = 0;
    uint64_t first = 0, partBlocks = 0;
    if (!native_ufs_part_find("userdata", &lun, &first, &partBlocks)) {
        /* UFS may not be online yet; do not permanently latch failure. */
        if (lock) IOLockUnlock(lock);
        return 0;
    }
    if (partBlocks < MEIZU_ADDON_UFS_SLOT_LBA + MEIZU_ADDON_UFS_SLOT_BLOCKS) {
        printf("meizu21-addon: userdata too small (%llu blocks)\n", (unsigned long long)partBlocks);
        __atomic_store_n(&gAddonState, -1, __ATOMIC_RELEASE);
        if (lock) IOLockUnlock(lock);
        return 0;
    }

    uint8_t *hdr = static_cast<uint8_t *>(IOMallocData(4096));
    if (!hdr) {
        if (lock) IOLockUnlock(lock);
        return 0;
    }
    const uint64_t slotLba = first + MEIZU_ADDON_UFS_SLOT_LBA;
    const int hdrOk = native_ufs_part_read(lun, slotLba, 1u, hdr);
    if (!hdrOk) {
        IOFreeData(hdr, 4096);
        if (lock) IOLockUnlock(lock);
        return 0;
    }

    const uint32_t count = rdLe32(hdr + 8);
    const uint32_t reserved = rdLe32(hdr + 12);
    const uint64_t total = rdLe64(hdr + 16);
    const bool valid = memcmp(hdr, MEIZU_ADDON_MAGIC, 8) == 0 &&
                       reserved == 0u &&
                       count <= MEIZU_ADDON_MAX_ENTRIES &&
                       total >= MEIZU_ADDON_HEADER_BYTES &&
                       total <= MEIZU_ADDON_MAX_BYTES;
    IOFreeData(hdr, 4096);

    if (!valid) {
        printf("meizu21-addon: no NGPUADD2 header at userdata+16GiB (count=%u total=%llu)\n",
               count, (unsigned long long)total);
        __atomic_store_n(&gAddonState, -1, __ATOMIC_RELEASE);
        if (lock) IOLockUnlock(lock);
        return 0;
    }

    const uint64_t allocBytes = (total + 4095ULL) & ~4095ULL;
    const uint64_t totalBlocks = allocBytes / 4096ULL;
    uint8_t *buf = static_cast<uint8_t *>(IOMallocData(static_cast<size_t>(allocBytes)));
    if (!buf) {
        printf("meizu21-addon: IOMallocData(%llu) failed\n", (unsigned long long)allocBytes);
        if (lock) IOLockUnlock(lock);
        return 0;
    }

    bool readOk = true;
    for (uint64_t done = 0; done < totalBlocks; ) {
        const uint32_t chunk = (totalBlocks - done > 256ULL) ? 256u : static_cast<uint32_t>(totalBlocks - done);
        if (!native_ufs_part_read(lun, slotLba + done, chunk, buf + done * 4096ULL)) {
            readOk = false;
            break;
        }
        done += chunk;
    }
    if (!readOk) {
        IOFreeData(buf, static_cast<size_t>(allocBytes));
        printf("meizu21-addon: UFS read failed at userdata+16GiB\n");
        if (lock) IOLockUnlock(lock);
        return 0;
    }

    gAddonBuf = buf;
    gAddonBytes = total;
    gAddonAlloc = allocBytes;
    __atomic_store_n(&gAddonState, 1, __ATOMIC_RELEASE);
    printf("meizu21-addon: loaded %llu bytes (%u entries) from userdata UFS slot @16GiB\n",
           (unsigned long long)total, count);

    *data = gAddonBuf;
    *bytes = gAddonBytes;
    if (lock) IOLockUnlock(lock);
    return 1;
}

extern "C" int meizu21_addon_get(const uint8_t **data, uint64_t *bytes) {
    if (native_ram_block_gpu_addon && native_ram_block_gpu_addon(data, bytes)) return 1;
    return meizu21_ufs_gpu_addon(data, bytes);
}
