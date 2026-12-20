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
constexpr uint32_t kMaxFwBytes = 8u * 1024u * 1024u;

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

}  // namespace

extern "C" int baldur_addon_fw_load(const char *path, uint32_t expected_len,
                                     const uint8_t expected_sha256[32],
                                     uint8_t **out_data, uint32_t *out_len)
{
    if (!path || !expected_len || expected_len > kMaxFwBytes || !expected_sha256 || !out_data || !out_len) {
        return -22;
    }
    *out_data = nullptr;
    *out_len = 0;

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
    if (rawBytes != expected_len || !packedBytes || packedBytes > kMaxFwBytes) {
        IOLog("BALDUR AddonFw: entry %s size mismatch (%llu != %u)\n",
              path, (unsigned long long)rawBytes, expected_len);
        return -22;
    }

    uint8_t *buf = static_cast<uint8_t *>(IOMallocData(expected_len));
    if (!buf) {
        return -12;
    }

    z_stream s;
    bzero(&s, sizeof(s));
    s.next_in = const_cast<Bytef *>(packedPtr);
    s.avail_in = uInt(packedBytes);
    s.next_out = buf;
    s.avail_out = uInt(expected_len);
    s.zalloc = zlibAlloc;
    s.zfree = zlibFree;
    s.opaque = nullptr;

    int zrc = inflateInit(&s);
    if (zrc == Z_OK) {
        zrc = inflate(&s, Z_FINISH);
        const bool ok = (zrc == Z_STREAM_END && s.total_out == expected_len && s.avail_in == 0);
        inflateEnd(&s);
        if (!ok) {
            IOFreeData(buf, expected_len);
            IOLog("BALDUR AddonFw: inflate failed for %s (zrc=%d out=%lu)\n",
                  path, zrc, (unsigned long)s.total_out);
            return -5;
        }
    } else {
        IOFreeData(buf, expected_len);
        return -5;
    }

    uint8_t digest[32];
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    SHA256_Update(&ctx, buf, expected_len);
    SHA256_Final(digest, &ctx);
    if (memcmp(digest, expected_sha256, 32u) != 0) {
        IOFreeData(buf, expected_len);
        IOLog("BALDUR AddonFw: SHA-256 mismatch for %s\n", path);
        return -1;
    }

    *out_data = buf;
    *out_len = expected_len;
    IOLog("BALDUR AddonFw: loaded %s (%u bytes, SHA-256 verified)\n", path, expected_len);
    return 0;
}
