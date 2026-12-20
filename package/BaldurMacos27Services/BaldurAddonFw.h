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

#ifdef __cplusplus
}
#endif
