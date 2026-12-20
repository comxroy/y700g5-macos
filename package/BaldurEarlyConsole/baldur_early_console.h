/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Baldur early console — SM8850P TB323FU Write-Combine GOP framebuffer console.
 *
 * Wired into XNU by patches/xnu/core (guarded by -DXNU_BALDUR_EARLY_CONSOLE=1):
 *   serial_init()  -> baldur_early_console_init()
 *   cnputc()       -> baldur_early_console_putc(c)
 */
#ifndef BALDUR_EARLY_CONSOLE_H
#define BALDUR_EARLY_CONSOLE_H

#ifndef __ASSEMBLER__

/* Map the GOP framebuffer (0xFC800000, 1904x3040, stride 7616, a8r8g8b8) as
 * write-combined and draw the initial header.  Idempotent; safe to call from
 * serial_init() on any core.  Honours boot-arg `baldur-early-console=0`. */
void baldur_early_console_init (void);

/* Emit one console byte (10 = newline, 13 = carriage return, 9 = tab,
 * 8 = backspace).  Safe from an IPI/exception context: drops the byte if
 * the console lock is held. */
void baldur_early_console_putc (int c);

void baldur_early_console_write (const char *s, unsigned long len);
void baldur_early_console_puts (const char *s);
void baldur_early_console_clear (void);

/* Coloured progress bar in the header: step of total with a stage caption. */
void baldur_early_console_progress (unsigned int step, unsigned int total,
                                    const char *label);

/* Red "PANIC" band and border; further putc() output continues below. */
void baldur_early_console_panic (const char *message);

/* 1 once the framebuffer is mapped and usable. */
int baldur_early_console_ready (void);

#endif /* !__ASSEMBLER__ */

#endif /* BALDUR_EARLY_CONSOLE_H */
