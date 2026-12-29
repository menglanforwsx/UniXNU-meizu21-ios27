/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Bounds-checked NGPUADD2 parser & zlib inflater for Meizu 21 Stage 3B firmware.
 * Compiled with the BSD C compile record so <libkern/zlib.h> stays isolated from IOKit. */
#include "MeizuAddonUfs.h"

#include <kern/kalloc.h>
#include <libkern/zlib.h>
#include <string.h>

#define MEIZU_ZALLOC_PREFIX 16u

static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t le64(const uint8_t *p) {
    return (uint64_t)le32(p) | ((uint64_t)le32(p + 4) << 32);
}

static uint64_t pad8(uint64_t n) {
    return (n + 7u) & ~(uint64_t)7u;
}

static voidpf mz_zalloc(voidpf opaque, uInt items, uInt size) {
    (void)opaque;
    const uint64_t bytes = (uint64_t)items * size;
    if (!bytes || bytes > MEIZU_ADDON_MAX_BYTES) return Z_NULL;
    const size_t total = (size_t)bytes + MEIZU_ZALLOC_PREFIX;
    uint8_t *p = (uint8_t *)kalloc_data(total, Z_WAITOK | Z_ZERO);
    if (!p) return Z_NULL;
    memcpy(p, &total, sizeof(total));
    return p + MEIZU_ZALLOC_PREFIX;
}

static void mz_zfree(voidpf opaque, voidpf address) {
    (void)opaque;
    if (!address) return;
    uint8_t *p = (uint8_t *)address - MEIZU_ZALLOC_PREFIX;
    size_t total = 0;
    memcpy(&total, p, sizeof(total));
    kfree_data(p, total);
}

int meizu21_addon_extract(const char *path, uint8_t **out_data, size_t *out_size) {
    if (!path || !out_data || !out_size) return -22;
    *out_data = NULL;
    *out_size = 0;

    const uint8_t *addon = NULL;
    uint64_t bytes = 0;
    if (!meizu21_addon_get(&addon, &bytes) || !addon || bytes < MEIZU_ADDON_HEADER_BYTES ||
        bytes > MEIZU_ADDON_MAX_BYTES || memcmp(addon, MEIZU_ADDON_MAGIC, 8) != 0 ||
        le32(addon + 12) != 0u || le64(addon + 16) != bytes) {
        return -2;
    }

    const uint32_t count = le32(addon + 8);
    if (count > MEIZU_ADDON_MAX_ENTRIES) return -22;

    const size_t want_len = strlen(path);
    uint64_t at = MEIZU_ADDON_HEADER_BYTES;
    const uint8_t *packed = NULL;
    uint64_t packed_len = 0, raw_len = 0;

    for (uint32_t i = 0; i < count; ++i) {
        if (bytes - at < MEIZU_ADDON_ENTRY_BYTES) return -22;
        const uint8_t *e = addon + at;
        const uint32_t name_bytes = le32(e);
        const uint64_t size = le64(e + 8);
        const uint64_t plen = le64(e + 16);
        if (name_bytes < 2u || name_bytes > MEIZU_ADDON_PATH_MAX || plen > bytes) return -22;
        const uint64_t name_at = at + MEIZU_ADDON_ENTRY_BYTES;
        const uint64_t data_at = name_at + pad8(name_bytes);
        if (data_at > bytes || pad8(plen) > bytes - data_at) return -22;
        const char *name = (const char *)(addon + name_at);
        if (name[name_bytes - 1u] != '\0') return -22;
        if (!packed && (size_t)(name_bytes - 1u) == want_len && memcmp(name, path, want_len) == 0) {
            packed = addon + data_at;
            packed_len = plen;
            raw_len = size;
        }
        at = data_at + pad8(plen);
    }
    if (at != bytes) return -22;
    if (!packed) return -2;
    if (!raw_len || raw_len > MEIZU_ADDON_MAX_BYTES) return -22;

    uint8_t *buf = (uint8_t *)kalloc_data((size_t)raw_len, Z_WAITOK);
    if (!buf) return -12;

    z_stream s;
    memset(&s, 0, sizeof(s));
    s.next_in = (Bytef *)(uintptr_t)packed;
    s.avail_in = (uInt)packed_len;
    s.next_out = buf;
    s.avail_out = (uInt)raw_len;
    s.zalloc = mz_zalloc;
    s.zfree = mz_zfree;
    if (inflateInit(&s) != Z_OK) {
        kfree_data(buf, (size_t)raw_len);
        return -5;
    }
    const int rc = inflate(&s, Z_FINISH);
    const int ok = (rc == Z_STREAM_END && s.total_out == raw_len && s.avail_in == 0);
    inflateEnd(&s);
    if (!ok) {
        kfree_data(buf, (size_t)raw_len);
        return -5;
    }

    *out_data = buf;
    *out_size = (size_t)raw_len;
    return 0;
}

void meizu21_addon_free(uint8_t *data, size_t size) {
    if (data && size) kfree_data(data, size);
}
