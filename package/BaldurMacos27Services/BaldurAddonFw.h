// SPDX-License-Identifier: BSD-2-Clause-Patent
// Runtime loader for zlib-compressed private BALDUR firmware blobs packed into NGPUADD2
// (kernel.macho.gpuaddon, exposed at /chosen/memory-map/GpuAddon). Consumes 0 bytes in XNU segments.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Loads entry `path` from /chosen/memory-map/GpuAddon, inflates it into an IOMallocData buffer,
// verifies exact size (`expected_len`) and SHA-256 (`expected_sha256`), and returns 0 on success.
// Caller frees `*out_data` with IOFreeData(*out_data, *out_len).
int baldur_addon_fw_load(const char *path, uint32_t expected_len,
                          const uint8_t expected_sha256[32],
                          uint8_t **out_data, uint32_t *out_len);

// Inflates `path` from /chosen/memory-map/GpuAddon (NGPUADD2) without requiring
// a compile-time SHA-256 (for device-signed stock firmware injected at local pack time).
// Caller frees *out_data with IOFreeData(*out_data, *out_len).
int baldur_addon_fw_load_any(const char *path, uint8_t **out_data, uint32_t *out_len);

// Pre-caches the 4 Adreno 840v2 firmware blobs from NGPUADD2 into kernel memory.
// MUST be called synchronously in native_baldur_services_start() BEFORE
// native_owner_macos_data_prepare() invokes native_gpu_addon_release().
// Returns count of blobs cached (0..4).
unsigned baldur_addon_fw_precache_a840(void);

// Returns a borrowed pointer to a pre-cached blob (by basename e.g. "gen80200_gmu.bin"
// or full path "firmware/gen80200_gmu.bin"). Returns 0 on hit, -2 on miss.
int baldur_addon_fw_get_cached(const char *name, const uint8_t **out_data, uint32_t *out_len);

#ifdef __cplusplus
}
#endif
