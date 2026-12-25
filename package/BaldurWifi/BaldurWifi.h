/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef BALDUR_WIFI_H
#define BALDUR_WIFI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Launch WCN7860 ("Peach", PCI 17cb:110e) Wi-Fi bring-up thread when baldur-wifi > 0.
 *   baldur-wifi=0 (default): disabled
 *   baldur-wifi=1: full bring-up (PCIe0 + SMMU + MHI + WLFW + WMI/HTT/SRNG + en1)
 *   baldur-wifi=2: Phase 1-4 hardware probe only (PMIC rails + CESTA + PCIe0 Gen3 + 17cb:110e + SMMU SID 0x1401)
 */
void native_baldur_wifi_start(void);

/* Diagnostics & interactive COM5 control hooks (weak-imported by BaldurUsbCdc). */
void baldur_wifi_diag(int *out_mode, unsigned *out_phase, const char **out_step,
                      int *out_err, unsigned *out_net_state, unsigned *out_bss_count,
                      char *out_iface, size_t iface_cap,
                      uint64_t *out_rx_ok, uint64_t *out_tx_ok);
int baldur_wifi_cmd_scan(void);
int baldur_wifi_cmd_bss(unsigned index, char *ssid_out, size_t ssid_cap,
                        uint32_t *freq_out, int32_t *rssi_out, uint32_t *priv_out);
int baldur_wifi_cmd_join(const char *ssid, const char *passphrase);
int baldur_wifi_cmd_leave(void);

/* Internal macOS 27.3 platform memory/MMIO helpers (BaldurWifiCore.c + BaldurWifiPlat.cpp). */
uintptr_t baldur_wifi_map_io(uint64_t pa, size_t bytes);
uintptr_t baldur_wifi_alloc_dma_raw(size_t bytes, uint64_t *pa_out);
uintptr_t baldur_wifi_alloc_dma(size_t bytes, uint64_t *pa_out, int write_combine);
void baldur_wifi_clean_dcache(uintptr_t va, size_t bytes);
void baldur_wifi_get_board_mac(unsigned char out[6]);

#ifdef __cplusplus
}
#endif

#endif /* BALDUR_WIFI_H */
