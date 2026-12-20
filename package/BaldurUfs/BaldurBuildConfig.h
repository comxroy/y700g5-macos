// SPDX-License-Identifier: BSD-2-Clause-Patent
// Baldur (TB323FU, SM8850P) build selection for the arm64e source-storage path.
// scripts/build-baldur-source-storage.py passes only the source-API defines, so
// the board switches live here.
#ifndef BALDUR_BUILD_CONFIG_H
#define BALDUR_BUILD_CONFIG_H
#ifndef NATIVE_UFS_SM8850
#define NATIVE_UFS_SM8850 1          // SM8850 GCC branches, LUN discovery, link wake
#endif
#ifndef NATIVE_UFS_READ_ONLY
#define NATIVE_UFS_READ_ONLY 1       // before the verified Baldur Data window opens, only read-side commands are admitted
#endif
#define BALDUR_UFS_DATA_TAIL 1
#ifndef NATIVE_UFS_PROBE_ONLY
#define NATIVE_UFS_PROBE_ONLY 0
#endif
#ifndef BALDUR_INHERITED_UFS_DMA
#define BALDUR_INHERITED_UFS_DMA 1    // keep firmware's SID 0x60 identity route; no SMMU writes
#endif
#ifndef BALDUR_ROOT_PARTITION
#ifndef UFS_ROOT_PARTITION
#define BALDUR_ROOT_PARTITION "unixnu"
#else
#define BALDUR_ROOT_PARTITION UFS_ROOT_PARTITION
#endif
#endif
#ifndef UFS_ROOT_PARTITION
#define UFS_ROOT_PARTITION BALDUR_ROOT_PARTITION
#endif
#endif
