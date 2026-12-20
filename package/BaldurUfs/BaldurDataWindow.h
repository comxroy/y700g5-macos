// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stddef.h>
#include <stdint.h>

// Multi-unit Baldur Data tail verification and SCSI WRITE(10) gate.
// LBAs are in 4096-byte units on LUN 0; upper window bounds are exclusive.
constexpr uint64_t kBaldurDataBlockBytes = 4096;
constexpr uint64_t kBaldurDataRootGuardBlocks = 1024;  // 4 MiB guard band above SHNGROOT
constexpr uint32_t kBaldurGptHeaderSize = 92;
constexpr uint32_t kBaldurGptEntrySize = 128;
constexpr uint32_t kBaldurGptMaxEntries = 128;
constexpr uint32_t kBaldurGptMaxArrayBlocks = (kBaldurGptMaxEntries * kBaldurGptEntrySize + 4095U) / 4096U;
constexpr size_t kBaldurVerifyScratchBytes = 2U * kBaldurGptMaxArrayBlocks * kBaldurDataBlockBytes;

struct BaldurDataWindow {
  bool verified;
  uint64_t first;   // first absolute 4096-byte LBA on LUN 0
  uint64_t blocks;  // window length in 4096-byte blocks
};

struct BaldurStoreIdentitySpec {
  unsigned rootLun;
  uint64_t lunLastLba;
  uint64_t userdataFirst;
  uint64_t userdataLast;
  uint64_t imageBytes;
  uint64_t entriesLba;
  uint32_t headerCrc;
  uint32_t entriesCrc;
  uint32_t entryCount;
  const char *partitionName;
};

static inline uint32_t baldurLe32(const uint8_t *at) {
  return uint32_t(at[0]) | (uint32_t(at[1]) << 8) | (uint32_t(at[2]) << 16) | (uint32_t(at[3]) << 24);
}

static inline uint64_t baldurLe64(const uint8_t *at) {
  return uint64_t(baldurLe32(at)) | (uint64_t(baldurLe32(at + 4)) << 32);
}

static inline bool baldurBytesEqual(const uint8_t *a, const uint8_t *b, size_t bytes) {
  uint8_t diff = 0;
  for (size_t i = 0; i < bytes; ++i) diff |= static_cast<uint8_t>(a[i] ^ b[i]);
  return diff == 0;
}

// Reflected IEEE 802.3 CRC32 (GPT). When header is true, bytes [16, 20) are zeroed.
static inline uint32_t baldurCrc32(const uint8_t *data, size_t bytes, bool header = false) {
  uint32_t crc = 0xffffffffU;
  for (size_t i = 0; i < bytes; ++i) {
    crc ^= (header && i >= 16 && i < 20) ? 0U : static_cast<uint32_t>(data[i]);
    for (unsigned bit = 0; bit < 8; ++bit)
      crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1)));
  }
  return ~crc;
}

static inline bool baldurGptEntryUsed(const uint8_t *entry) {
  uint8_t used = 0;
  for (unsigned i = 0; i < 16; ++i) used |= entry[i];
  return used != 0;
}

static inline bool baldurDataWindowMatches(const BaldurDataWindow &window, uint64_t first, uint64_t blocks) {
  return window.verified && window.blocks > 0 && first == window.first && blocks == window.blocks &&
         first <= 0xffffffffULL && blocks <= 0xffffffffULL - first;
}

// Invariant 3: compute and validate the non-overlapping Data tail window at the end of userdata
// (below reserveBlocks, and at least 4 MiB above the SHNGROOT image).
static inline bool baldurComputeDataWindow(uint64_t userdataFirst, uint64_t userdataLast, uint64_t imageBytes,
                                          uint64_t reserveBlocks, uint64_t requestBlocks,
                                          BaldurDataWindow *out, const char **why = nullptr) {
  if (out) *out = {false, 0, 0};
  auto fail = [&](const char *reason) {
    if (why) *why = reason;
    return false;
  };
  if (userdataLast < userdataFirst || userdataLast >= 0xffffffffULL) return fail("partition bounds");
  if (imageBytes < kBaldurDataBlockBytes || (imageBytes & (kBaldurDataBlockBytes - 1)) != 0)
    return fail("root image size");
  const uint64_t partition = userdataLast - userdataFirst + 1;
  const uint64_t imageBlocks = imageBytes / kBaldurDataBlockBytes;
  if (imageBlocks > partition || partition - imageBlocks < kBaldurDataRootGuardBlocks)
    return fail("overlaps the root image");
  if (!requestBlocks || reserveBlocks >= partition || requestBlocks > partition - reserveBlocks)
    return fail("size");
  if (partition - requestBlocks - reserveBlocks < imageBlocks + kBaldurDataRootGuardBlocks)
    return fail("overlaps the root image");
  const uint64_t tailEnd = userdataLast + 1 - reserveBlocks;
  const uint64_t first = tailEnd - requestBlocks;
  if (first < userdataFirst + imageBlocks + kBaldurDataRootGuardBlocks ||
      first > 0xffffffffULL || requestBlocks > 0xffffffffULL - first ||
      first + requestBlocks > tailEnd)
    return fail("window bounds");
  if (out) {
    out->verified = false;
    out->first = first;
    out->blocks = requestBlocks;
  }
  if (why) *why = "";
  return true;
}

// Invariants 1 & 2: verify LUN 0 Dual-GPT integrity (primary & backup headers + entry arrays),
// exact partition entry match against userdataFirst..userdataLast with zero overlaps, and an
// intact UniXNU SHNGROOT manifest at userdataFirst.
template <typename ReadBlocks, typename HashSha256>
static inline bool baldurVerifyStoreIdentity(const BaldurStoreIdentitySpec &spec, ReadBlocks read4k,
                                            HashSha256 sha256, uint8_t *scratch, size_t scratchBytes,
                                            const char **why = nullptr) {
  auto fail = [&](const char *reason) {
    if (why) *why = reason;
    return false;
  };
  if (!scratch || scratchBytes < kBaldurVerifyScratchBytes) return fail("scratch buffer");
  if (spec.rootLun != 0) return fail("root LUN must be 0");
  if (spec.lunLastLba < 6 || spec.lunLastLba >= 0xffffffffULL) return fail("LUN 0 capacity");
  if (!spec.partitionName) return fail("partition name");
  size_t nameLen = 0;
  while (nameLen < 36 && spec.partitionName[nameLen]) ++nameLen;
  if (!nameLen || nameLen == 36) return fail("partition name");
  if (spec.userdataLast < spec.userdataFirst || spec.userdataLast >= spec.lunLastLba)
    return fail("userdata bounds");
  if (spec.imageBytes < kBaldurDataBlockBytes || (spec.imageBytes & (kBaldurDataBlockBytes - 1)) != 0)
    return fail("root image size");
  if (!spec.entryCount || spec.entryCount > kBaldurGptMaxEntries) return fail("GPT entry count");

  uint8_t *pri = scratch;
  uint8_t *bak = scratch + kBaldurGptMaxArrayBlocks * kBaldurDataBlockBytes;

  // Read and validate Primary GPT Header (LBA 1).
  if (!read4k(0, 1, 1, pri)) return fail("primary GPT header read");
  if (baldurLe32(pri) != 0x20494645U || baldurLe32(pri + 4) != 0x54524150U)
    return fail("primary GPT signature");
  if (baldurLe32(pri + 8) != 0x00010000U || baldurLe32(pri + 12) != kBaldurGptHeaderSize ||
      baldurLe32(pri + 20) != 0)
    return fail("primary GPT header size/revision");
  const uint32_t priHdrCrc = baldurLe32(pri + 16);
  if (baldurCrc32(pri, kBaldurGptHeaderSize, true) != priHdrCrc) return fail("primary GPT header CRC");
  if (baldurLe64(pri + 24) != 1 || baldurLe64(pri + 32) != spec.lunLastLba)
    return fail("primary GPT LBA links");

  const uint64_t priFirstUsable = baldurLe64(pri + 40);
  const uint64_t priLastUsable = baldurLe64(pri + 48);
  const uint64_t priEntriesLba = baldurLe64(pri + 72);
  const uint32_t priCount = baldurLe32(pri + 80);
  const uint32_t priEntrySize = baldurLe32(pri + 84);
  const uint32_t priEntriesCrc = baldurLe32(pri + 88);
  if (priEntrySize != kBaldurGptEntrySize || !priCount || priCount > kBaldurGptMaxEntries ||
      priEntriesLba < 2 || priEntriesLba > 64)
    return fail("primary GPT geometry");
  const uint32_t entryBytes = priCount * kBaldurGptEntrySize;
  const uint32_t entryBlocks = (entryBytes + 4095U) / 4096U;
  if (priFirstUsable < priEntriesLba + entryBlocks || priLastUsable < priFirstUsable ||
      priLastUsable >= spec.lunLastLba || spec.lunLastLba - priLastUsable <= entryBlocks)
    return fail("primary GPT usable range");
  if (priHdrCrc != spec.headerCrc || priEntriesCrc != spec.entriesCrc ||
      priEntriesLba != spec.entriesLba || priCount != spec.entryCount)
    return fail("primary GPT changed since boot");

  // Read and validate Backup GPT Header (LBA lunLastLba).
  if (!read4k(0, spec.lunLastLba, 1, bak)) return fail("backup GPT header read");
  if (baldurLe32(bak) != 0x20494645U || baldurLe32(bak + 4) != 0x54524150U)
    return fail("backup GPT signature");
  if (baldurLe32(bak + 8) != 0x00010000U || baldurLe32(bak + 12) != kBaldurGptHeaderSize ||
      baldurLe32(bak + 20) != 0)
    return fail("backup GPT header size/revision");
  if (baldurCrc32(bak, kBaldurGptHeaderSize, true) != baldurLe32(bak + 16))
    return fail("backup GPT header CRC");
  if (baldurLe64(bak + 24) != spec.lunLastLba || baldurLe64(bak + 32) != 1)
    return fail("backup GPT LBA links");
  if (baldurLe64(bak + 40) != priFirstUsable || baldurLe64(bak + 48) != priLastUsable ||
      !baldurBytesEqual(pri + 56, bak + 56, 16) ||
      baldurLe32(bak + 80) != priCount || baldurLe32(bak + 84) != priEntrySize ||
      baldurLe32(bak + 88) != priEntriesCrc)
    return fail("primary/backup GPT header mismatch");

  const uint64_t bakEntriesLba = baldurLe64(bak + 72);
  if (bakEntriesLba <= priLastUsable || bakEntriesLba >= spec.lunLastLba ||
      entryBlocks > spec.lunLastLba - bakEntriesLba)
    return fail("backup GPT entries LBA");

  // Read and verify BOTH primary and backup partition entry arrays on disk.
  if (!read4k(0, priEntriesLba, entryBlocks, pri)) return fail("primary GPT entries read");
  if (baldurCrc32(pri, entryBytes) != priEntriesCrc) return fail("primary GPT entries CRC");
  if (!read4k(0, bakEntriesLba, entryBlocks, bak)) return fail("backup GPT entries read");
  if (baldurCrc32(bak, entryBytes) != priEntriesCrc) return fail("backup GPT entries CRC");
  if (!baldurBytesEqual(pri, bak, entryBytes)) return fail("primary/backup GPT entries mismatch");

  // Invariant 2a: verify all partition entries are valid/non-overlapping and partitionName matches userdataFirst..userdataLast.
  bool found = false;
  uint64_t matchedFirst = 0, matchedLast = 0;
  for (uint32_t i = 0; i < priCount; ++i) {
    const uint8_t *entry = pri + size_t(i) * kBaldurGptEntrySize;
    if (!baldurGptEntryUsed(entry)) continue;
    const uint64_t eFirst = baldurLe64(entry + 32);
    const uint64_t eLast = baldurLe64(entry + 40);
    if (eFirst < priFirstUsable || eLast < eFirst || eLast > priLastUsable)
      return fail("GPT partition bounds");
    for (uint32_t j = 0; j < i; ++j) {
      const uint8_t *other = pri + size_t(j) * kBaldurGptEntrySize;
      if (baldurGptEntryUsed(other) && eFirst <= baldurLe64(other + 40) && baldurLe64(other + 32) <= eLast)
        return fail("GPT partition overlap");
    }
    bool match = true;
    for (size_t c = 0; c <= nameLen; ++c) {
      if (entry[56 + 2 * c] != static_cast<uint8_t>(spec.partitionName[c]) || entry[57 + 2 * c] != 0) {
        match = false;
        break;
      }
    }
    if (match) {
      if (found) return fail("duplicate root partition");
      matchedFirst = eFirst;
      matchedLast = eLast;
      found = true;
    }
  }
  if (!found || matchedFirst != spec.userdataFirst || matchedLast != spec.userdataLast)
    return fail("GPT userdata partition mismatch");

  // Invariant 2b: verify LBA userdataFirst carries an intact UniXNU SHNGROOT manifest matching imageBytes.
  if (!read4k(0, spec.userdataFirst, 1, pri)) return fail("SHNGROOT block read");
  if (baldurLe32(pri) != 0x474e4853U || baldurLe32(pri + 4) != 0x544f4f52U)
    return fail("missing SHNGROOT magic");
  const uint32_t version = baldurLe32(pri + 8);
  const uint32_t manifestCount = baldurLe32(pri + 12);
  if (!((version == 1 && manifestCount >= 1 && manifestCount <= 4) ||
        (version == 2 && manifestCount >= 1 && manifestCount <= 8)))
    return fail("SHNGROOT version/count");
  const uint64_t imageBytes = baldurLe64(pri + 16);
  const uint64_t partitionBytes = (spec.userdataLast - spec.userdataFirst + 1) * kBaldurDataBlockBytes;
  if (imageBytes < kBaldurDataBlockBytes || (imageBytes & (kBaldurDataBlockBytes - 1)) != 0 ||
      imageBytes > partitionBytes || imageBytes != spec.imageBytes)
    return fail("SHNGROOT image size mismatch");
  uint8_t digest[32] = {};
  sha256(pri, 4064, digest);
  if (!baldurBytesEqual(digest, pri + 4064, 32)) return fail("SHNGROOT manifest SHA-256 mismatch");

  if (why) *why = "";
  return true;
}

// Runtime SCSI write gate: admits ONLY LUN 0 WRITE(10) with FUA=0 (0x00, write-back paired with
// SYNCHRONIZE CACHE(10) barriers) or FUA=1 (0x08, write-through) strictly inside the verified
// runtime [windowFirst, windowFirst + windowBlocks) window and LUN 0 SYNCHRONIZE CACHE(10) (0x35).
static inline bool baldurDataWriteCommand(bool open, uint64_t windowFirst, uint64_t windowBlocks,
                                         uint8_t lun, const uint8_t *cdb, unsigned length,
                                         unsigned direction, uint32_t bytes) {
  if (!open || !windowBlocks || windowFirst > 0xffffffffULL ||
      windowBlocks > 0xffffffffULL - windowFirst || lun || !cdb || length != 10)
    return false;
  if (cdb[0] == 0x35 && !direction && !bytes) {
    for (unsigned i = 1; i < length; ++i) if (cdb[i]) return false;
    return true;
  }
  if (cdb[0] != 0x2a || (cdb[1] != 0x00 && cdb[1] != 0x08) || cdb[6] || cdb[9] || direction != 1) return false;
  const uint64_t first = (uint64_t(cdb[2]) << 24) | (uint64_t(cdb[3]) << 16) |
                         (uint64_t(cdb[4]) << 8) | uint64_t(cdb[5]);
  const uint64_t blocks = (uint64_t(cdb[7]) << 8) | uint64_t(cdb[8]);
  const uint64_t windowEnd = windowFirst + windowBlocks;
  return blocks > 0 && bytes == blocks * kBaldurDataBlockBytes &&
         first >= windowFirst && first < windowEnd && blocks <= windowEnd - first;
}
