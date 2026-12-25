// SPDX-License-Identifier: BSD-2-Clause-Patent
// Runtime loader for zlib-compressed private BALDUR firmware blobs in NGPUADD2 (/chosen/memory-map/GpuAddon).
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IORegistryEntry.h>
#include <libkern/c++/OSData.h>
#include <libkern/crypto/sha2.h>
#include <libkern/zlib.h>
#include <machine/machine_routines.h>
#include <stdint.h>
#include <string.h>

#include "BaldurAddonFw.h"

namespace {

constexpr uint32_t kHeaderBytes = 24u;
constexpr uint32_t kEntryBytes = 24u;
constexpr uint32_t kPrefixBytes = 16u;
constexpr uint32_t kMaxFwBytes = 12u * 1024u * 1024u;

inline uint32_t le32(const uint8_t *p)
{
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

inline uint64_t le64(const uint8_t *p)
{
    return uint64_t(le32(p)) | (uint64_t(le32(p + 4u)) << 32);
}

inline uint64_t pad8(uint64_t n)
{
    return (n + 7ull) & ~7ull;
}

voidpf zlibAlloc(voidpf, uInt items, uInt size)
{
    const uint64_t bytes = uint64_t(items) * uint64_t(size);
    if (!bytes || bytes > kMaxFwBytes) {
        return Z_NULL;
    }
    uint8_t *p = static_cast<uint8_t *>(IOMallocData(size_t(bytes + kPrefixBytes)));
    if (!p) {
        return Z_NULL;
    }
    memcpy(p, &bytes, sizeof(bytes));
    return p + kPrefixBytes;
}

void zlibFree(voidpf, voidpf addr)
{
    if (!addr) {
        return;
    }
    uint8_t *p = static_cast<uint8_t *>(addr) - kPrefixBytes;
    uint64_t bytes = 0;
    memcpy(&bytes, p, sizeof(bytes));
    IOFreeData(p, size_t(bytes + kPrefixBytes));
}

bool locateAddon(const uint8_t **outPtr, uint64_t *outLen)
{
    IORegistryEntry *map = IORegistryEntry::fromPath("/chosen/memory-map", gIODTPlane);
    if (!map) {
        return false;
    }
    OSData *range = OSDynamicCast(OSData, map->getProperty("GpuAddon"));
    uint64_t phys = 0;
    uint64_t bytes = 0;
    if (range && range->getLength() == 16u) {
        const uint8_t *raw = static_cast<const uint8_t *>(range->getBytesNoCopy());
        memcpy(&phys, raw, 8u);
        memcpy(&bytes, raw + 8u, 8u);
    }
    map->release();
    if (!phys || bytes < kHeaderBytes || bytes > 64ull * 1024ull * 1024ull) {
        return false;
    }
    const vm_offset_t va = ml_static_ptovirt(vm_offset_t(phys));
    if (!va) {
        return false;
    }
    *outPtr = reinterpret_cast<const uint8_t *>(va);
    *outLen = bytes;
    return true;
}

int loadAddonEntry(const char *path, bool hasExpectedLen, uint32_t expectedLen,
                   const uint8_t expectedSha256[32], uint8_t **outData, uint32_t *outLen)
{
    if (!path || !outData || !outLen) {
        return -22;
    }
    if (hasExpectedLen && (!expectedLen || expectedLen > kMaxFwBytes || !expectedSha256)) {
        return -22;
    }
    *outData = nullptr;
    *outLen = 0;

    const uint8_t *addon = nullptr;
    uint64_t addonBytes = 0;
    if (!locateAddon(&addon, &addonBytes)) {
        IOLog("BALDUR AddonFw: /chosen/memory-map/GpuAddon unavailable for %s\n", path);
        return -19;
    }
    if (memcmp(addon, "NGPUADD2", 8u) != 0 || le32(addon + 12u) != 0u || le64(addon + 16u) != addonBytes) {
        IOLog("BALDUR AddonFw: invalid NGPUADD2 header\n");
        return -5;
    }
    const uint32_t count = le32(addon + 8u);
    if (count > 4096u) {
        return -5;
    }

    const size_t wantLen = strlen(path) + 1u;
    uint64_t at = kHeaderBytes;
    const uint8_t *packedPtr = nullptr;
    uint64_t packedBytes = 0;
    uint64_t rawBytes = 0;

    for (uint32_t i = 0; i < count; ++i) {
        if (addonBytes - at < kEntryBytes) {
            return -5;
        }
        const uint8_t *e = addon + at;
        const uint32_t nameBytes = le32(e + 0u);
        const uint64_t size = le64(e + 8u);
        const uint64_t packed = le64(e + 16u);
        const uint64_t namePad = pad8(nameBytes);
        const uint64_t dataPad = pad8(packed);
        if (!nameBytes || nameBytes > 160u || namePad > addonBytes - at - kEntryBytes) {
            return -5;
        }
        const uint64_t dataOff = at + kEntryBytes + namePad;
        if (dataPad > addonBytes - dataOff) {
            return -5;
        }
        const char *entryName = reinterpret_cast<const char *>(addon + at + kEntryBytes);
        if (entryName[nameBytes - 1u] != '\0') {
            return -5;
        }
        if (nameBytes == wantLen && memcmp(entryName, path, wantLen) == 0) {
            packedPtr = addon + dataOff;
            packedBytes = packed;
            rawBytes = size;
            break;
        }
        at = dataOff + dataPad;
    }

    if (!packedPtr) {
        IOLog("BALDUR AddonFw: entry %s not found in GpuAddon\n", path);
        return -2;
    }
    if (hasExpectedLen) {
        if (rawBytes != expectedLen || !packedBytes || packedBytes > kMaxFwBytes) {
            IOLog("BALDUR AddonFw: entry %s size mismatch (%llu != %u)\n",
                  path, (unsigned long long)rawBytes, expectedLen);
            return -22;
        }
    } else if (!rawBytes || rawBytes > kMaxFwBytes || !packedBytes || packedBytes > kMaxFwBytes) {
        IOLog("BALDUR AddonFw: entry %s invalid size (%llu)\n",
              path, (unsigned long long)rawBytes);
        return -22;
    }

    const uint32_t outSize = uint32_t(rawBytes);
    uint8_t *buf = static_cast<uint8_t *>(IOMallocData(outSize));
    if (!buf) {
        return -12;
    }

    z_stream s;
    bzero(&s, sizeof(s));
    s.next_in = const_cast<Bytef *>(packedPtr);
    s.avail_in = uInt(packedBytes);
    s.next_out = buf;
    s.avail_out = uInt(outSize);
    s.zalloc = zlibAlloc;
    s.zfree = zlibFree;
    s.opaque = nullptr;

    int zrc = inflateInit(&s);
    if (zrc == Z_OK) {
        zrc = inflate(&s, Z_FINISH);
        const bool ok = (zrc == Z_STREAM_END && s.total_out == outSize && s.avail_in == 0);
        inflateEnd(&s);
        if (!ok) {
            IOFreeData(buf, outSize);
            IOLog("BALDUR AddonFw: inflate failed for %s (zrc=%d out=%lu)\n",
                  path, zrc, (unsigned long)s.total_out);
            return -5;
        }
    } else {
        IOFreeData(buf, outSize);
        return -5;
    }

    if (expectedSha256) {
        uint8_t digest[32];
        SHA256_CTX ctx;
        SHA256_Init(&ctx);
        SHA256_Update(&ctx, buf, outSize);
        SHA256_Final(digest, &ctx);
        if (memcmp(digest, expectedSha256, 32u) != 0) {
            IOFreeData(buf, outSize);
            IOLog("BALDUR AddonFw: SHA-256 mismatch for %s\n", path);
            return -1;
        }
    }

    *outData = buf;
    *outLen = outSize;
    IOLog("BALDUR AddonFw: loaded %s (%u bytes%s)\n",
          path, outSize, expectedSha256 ? ", SHA-256 verified" : "");
    return 0;
}

struct CachedA840Blob {
    const char *fullPath;
    const char *baseName;
    uint8_t *data;
    uint32_t len;
};

CachedA840Blob gA840Cache[11] = {
    {"firmware/gen80200_gmu.bin", "gen80200_gmu.bin", nullptr, 0},
    {"firmware/gen80200_sqe.fw", "gen80200_sqe.fw", nullptr, 0},
    {"firmware/gen80200_aqe.fw", "gen80200_aqe.fw", nullptr, 0},
    {"firmware/gen80200_zap.mbn", "gen80200_zap.mbn", nullptr, 0},
    {"firmware/novatek_ts_fw.bin", "novatek_ts_fw.bin", nullptr, 0},
    {"firmware/wcn7860/amss.bin", "amss.bin", nullptr, 0},
    {"firmware/wcn7860/m3.bin", "m3.bin", nullptr, 0},
    {"firmware/wcn7860/bdwlan.elf", "bdwlan.elf", nullptr, 0},
    {"firmware/wcn7860/aux_ucode.bin", "aux_ucode.bin", nullptr, 0},
    {"firmware/wcn7860/regdb.bin", "regdb.bin", nullptr, 0},
    {"firmware/wcn7860/qdss.cfg", "qdss.cfg", nullptr, 0},
};
uint32_t gA840PrecacheStarted = 0;

}  // namespace

extern "C" int baldur_addon_fw_load(const char *path, uint32_t expected_len,
                                     const uint8_t expected_sha256[32],
                                     uint8_t **out_data, uint32_t *out_len)
{
    return loadAddonEntry(path, true, expected_len, expected_sha256, out_data, out_len);
}

extern "C" int baldur_addon_fw_load_any(const char *path, uint8_t **out_data, uint32_t *out_len)
{
    return loadAddonEntry(path, false, 0u, nullptr, out_data, out_len);
}

extern "C" unsigned baldur_addon_fw_precache_a840(void)
{
    if (__atomic_exchange_n(&gA840PrecacheStarted, 1u, __ATOMIC_ACQ_REL)) {
        unsigned cached = 0;
        for (const auto &slot : gA840Cache) {
            if (__atomic_load_n(&slot.data, __ATOMIC_ACQUIRE) != nullptr) {
                ++cached;
            }
        }
        return cached;
    }

    unsigned count = 0;
    for (auto &slot : gA840Cache) {
        uint8_t *data = nullptr;
        uint32_t len = 0;
        if (baldur_addon_fw_load_any(slot.fullPath, &data, &len) == 0 && data && len) {
            slot.len = len;
            __atomic_store_n(&slot.data, data, __ATOMIC_RELEASE);
            ++count;
        }
    }
    IOLog("BALDUR AddonFw: precached %u/11 blobs (gmu=%u sqe=%u aqe=%u zap=%u touch=%u wifi_amss=%u m3=%u bdf=%u)\n",
          count,
          gA840Cache[0].len,
          gA840Cache[1].len,
          gA840Cache[2].len,
          gA840Cache[3].len,
          gA840Cache[4].len,
          gA840Cache[5].len,
          gA840Cache[6].len,
          gA840Cache[7].len);
    return count;
}

extern "C" int baldur_addon_fw_get_cached(const char *name, const uint8_t **out_data, uint32_t *out_len)
{
    if (out_data) {
        *out_data = nullptr;
    }
    if (out_len) {
        *out_len = 0;
    }
    if (!name || !out_data || !out_len) {
        return -22;
    }
    for (const auto &slot : gA840Cache) {
        if (strcmp(name, slot.fullPath) == 0 || strcmp(name, slot.baseName) == 0) {
            const uint8_t *data = __atomic_load_n(&slot.data, __ATOMIC_ACQUIRE);
            if (data && slot.len > 0u) {
                *out_data = data;
                *out_len = slot.len;
                return 0;
            }
            return -2;
        }
    }
    return -2;
}
