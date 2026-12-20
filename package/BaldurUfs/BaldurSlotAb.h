// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

// Dynamic Android A/B slot detection from LUN 4 GPT (`boot_a` / `boot_b`).
// Matches Qualcomm A/B GPT attribute active flag ((attr >> 50) & 1 == entry[54] & 0x04),
// bit-exact with BaldurSlotSwitch.c:7, 203.
constexpr uint8_t kBaldurAbGptLun = 4u;
constexpr uint8_t kBaldurAbSlotActiveBit = 0x04u;

#ifdef __cplusplus
extern "C" {
#endif
char native_ufs_active_slot_suffix(void);
int native_ufs_part_find_ab(const char *baseName, uint32_t *lun, uint64_t *first, uint64_t *blocks);
#ifdef __cplusplus
}
#endif

static inline bool baldurAbGptNameEquals(const uint8_t *entry, const char *name) {
  if (!entry || !name || !name[0]) return false;
  const size_t len = strlen(name);
  if (len > 36u) return false;
  for (size_t n = 0; n < len; ++n) {
    if (entry[56u + 2u * n] != static_cast<uint8_t>(name[n]) || entry[57u + 2u * n] != 0u) return false;
  }
  return len == 36u || (entry[56u + 2u * len] == 0u && entry[57u + 2u * len] == 0u);
}

// Inspect LUN 4 GPT for `boot_a` and `boot_b` active flags.
// Returns 'b' if `boot_b` is marked active and `boot_a` is not; otherwise returns 'a'.
template <typename Read4k>
static inline char baldurDetectActiveSlotFromGpt(Read4k read4k, uint8_t *buf4k) {
  if (!buf4k) return 'a';
  if (!read4k(kBaldurAbGptLun, 1u, 1u, buf4k) || memcmp(buf4k, "EFI PART", 8u) != 0) return 'a';

  uint64_t entriesLba = 0;
  uint32_t count = 0, size = 0;
  memcpy(&entriesLba, buf4k + 72u, 8u);
  memcpy(&count, buf4k + 80u, 4u);
  memcpy(&size, buf4k + 84u, 4u);
  if (size < 128u || size > 4096u || count == 0u || count > 512u || entriesLba < 2u) return 'a';

  bool seenBootA = false, activeBootA = false;
  bool seenBootB = false, activeBootB = false;
  uint64_t loadedLba = UINT64_MAX;

  for (uint32_t i = 0; i < count; ++i) {
    const uint64_t at = static_cast<uint64_t>(i) * size;
    const uint64_t blockLba = entriesLba + (at / 4096u);
    const size_t off = static_cast<size_t>(at % 4096u);
    if (off + 128u > 4096u) continue;
    if (blockLba != loadedLba) {
      if (!read4k(kBaldurAbGptLun, blockLba, 1u, buf4k)) break;
      loadedLba = blockLba;
    }
    const uint8_t *entry = buf4k + off;
    uint64_t firstLba = 0, lastLba = 0;
    memcpy(&firstLba, entry + 32u, 8u);
    memcpy(&lastLba, entry + 40u, 8u);
    if (!firstLba || lastLba < firstLba) continue;

    if (!seenBootA && baldurAbGptNameEquals(entry, "boot_a")) {
      seenBootA = true;
      activeBootA = (entry[54u] & kBaldurAbSlotActiveBit) != 0u;
    } else if (!seenBootB && baldurAbGptNameEquals(entry, "boot_b")) {
      seenBootB = true;
      activeBootB = (entry[54u] & kBaldurAbSlotActiveBit) != 0u;
    }
    if (seenBootA && seenBootB) break;
  }

  return (seenBootB && activeBootB && !activeBootA) ? 'b' : 'a';
}

// Lookup `<baseName>_<active>` first, then fallback to `<baseName>_<inactive>`.
template <typename FindPart>
static inline int baldurFindAbPartition(const char *baseName, char activeSlot, FindPart findPart,
                                       uint32_t *lun, uint64_t *first, uint64_t *blocks,
                                       char *chosenSlotOut = nullptr) {
  if (!baseName || !baseName[0] || !lun || !first || !blocks) return 0;
  const size_t baseLen = strlen(baseName);
  if (baseLen > 33u) return 0;

  char cand[40];
  memcpy(cand, baseName, baseLen);
  cand[baseLen] = '_';
  cand[baseLen + 2u] = '\0';

  const char order[2] = {
      (activeSlot == 'b') ? 'b' : 'a',
      (activeSlot == 'b') ? 'a' : 'b',
  };
  for (unsigned i = 0; i < 2u; ++i) {
    cand[baseLen + 1u] = order[i];
    if (findPart(cand, lun, first, blocks)) {
      if (chosenSlotOut) *chosenSlotOut = order[i];
      return 1;
    }
  }
  return 0;
}
