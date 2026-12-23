/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Baldur USB CDC-ACM early console — SM8850P TB323FU DWC3 at 0x0A600000.
 *
 * Wired into XNU by patches/xnu/core (guarded by -DXNU_BALDUR_USB_CDC=1):
 *   arm_init()    -> baldur_usb_cdc_init()
 *   cnputc()      -> baldur_usb_cdc_putc(c)
 *   panic paths   -> baldur_usb_cdc_panic()
 */
#ifndef BALDUR_USB_CDC_H
#define BALDUR_USB_CDC_H

#ifndef __ASSEMBLER__

/* Bring up the inherited DWC3 as a polled CDC-ACM port (VID 0x1209,
 * PID 0x323f).  Idempotent; honours boot-arg `baldur-usb-cdc=0`. */
void baldur_usb_cdc_init (void);

/* Queue one console byte.  On a newline the boot CPU polls the DWC3 for a
 * small budget so the ring drains even before the poll thread starts. */
void baldur_usb_cdc_putc (int c);

void baldur_usb_cdc_write (const char *s, unsigned long len);
void baldur_usb_cdc_poll (void);
void baldur_usb_cdc_flush (void);

/* Drain the ring to the host from a panic context (bounded). */
void baldur_usb_cdc_panic (void);

/* Optional 1 ms poll thread (call from kernel_bootstrap_thread). */
void baldur_usb_cdc_thread_start (void);

int baldur_usb_cdc_ready (void);
const char *baldur_usb_cdc_error (void);
void baldur_usb_cdc_diag (unsigned int *out_ev, unsigned int *out_a, unsigned int *out_b);

/* Nonzero while CDC is active and a PC host is attached (DTR/configured or active SOF). */
int baldur_usb_cdc_pc_connected (void);

/* Nonzero when the user sent the 'host' command over USB CDC to hand off to BaldurUsbHost. */
int baldur_usb_cdc_host_requested (void);

/* Stop DWC3 device activity and pause CDC poll_worker cleanly before host takeover. */
void baldur_usb_cdc_quiesce (void);

/* Flip the CDC-claimed SID 0x40 APPS SMMU Context Bank to SCTLR=0 (1:1 physical bypass).
 * Returns 0 on success, negative if CDC never claimed an SMMU bank. */
int baldur_usb_cdc_smmu_bypass (void);

#endif /* !__ASSEMBLER__ */

#endif /* BALDUR_USB_CDC_H */
