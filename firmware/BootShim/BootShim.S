/*
 * Lenovo Legion Y700 Gen 5 (TB323FU / baldur, SM8850P) BootShim
 *
 * Standard relocatable ARM64 Linux kernel Image header (text_offset = 0,
 * flags = 0xa) matching stock TB323FU Android 16 boot_a. Preserves incoming x0
 * (live ABL FDT pointer) across an overlap-safe copy of the UEFI FD to FD_BASE.
 *
 * Phase 1 (EMBEDDED_PAYLOAD_SIZE undefined):
 *   image_size = FD_SIZE + (_Payload - _Head)
 *   x0 = ABL FDT, x2 = 0, x3 = 0
 *
 * Phase 2 (EMBEDDED_PAYLOAD_SIZE defined):
 *   image_size = FD_SIZE + EMBEDDED_PAYLOAD_SIZE + (_Payload - _Head)
 *   Only the FD (FD_SIZE bytes) is copied to FD_BASE; the payload stays in
 *   place in RAM, right after the FD.  x0 is left untouched (ABL FDT),
 *   x2 = x1 + FD_SIZE (payload physical base), x3 = EMBEDDED_PAYLOAD_SIZE.
 *
 * _Payload is 4 KiB aligned so that, for a page-aligned load address, the
 * payload (at _Payload + FD_SIZE) is always 4 KiB aligned as required by the
 * Phase 2 boot_a layout.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

_Head:
  adr   x1, _Payload    /* x1 = physical address of appended UEFI FD */
  b     _Start

_TextOffset:
  .quad 0               /* Relocatable ARM64 Image (matches stock boot_a) */

_ImageSize:
#ifdef EMBEDDED_PAYLOAD_SIZE
  .quad FD_SIZE + (EMBEDDED_PAYLOAD_SIZE) + (_Payload - _Head)
#else
  .quad FD_SIZE + (_Payload - _Head)
#endif

_Flags:
  .quad 0xa             /* 4 KiB pages, anywhere in physical RAM */

  .quad 0               /* res2 */
  .quad 0               /* res3 */
  .quad 0               /* res4 */
  .ascii "ARM\x64"      /* ARM64 Linux kernel magic */
  .long 0               /* res5 */

_Start:
  /* Preserve x0 (live ABL FDT pointer) untouched throughout. */
  mov   x4, x1          /* src = _Payload */
  ldr   x5, =FD_BASE    /* dst = FD_BASE */
  cmp   x4, x5
  beq   _Entry
  ldr   x6, =FD_SIZE    /* len = FD_SIZE (multiple of 16); payload is NOT copied */

  /* Check for forward overlap: src < dst < src + len -> copy backwards */
  cmp   x4, x5
  b.hs  _CopyFwd
  add   x7, x4, x6
  cmp   x5, x7
  b.hs  _CopyFwd

  /* Backward copy */
  add   x4, x4, x6
  add   x5, x5, x6
_CopyBwd:
  ldp   x2, x3, [x4, #-16]!
  stp   x2, x3, [x5, #-16]!
  subs  x6, x6, #16
  b.ne  _CopyBwd
  ldr   x5, =FD_BASE
  b     _Entry

_CopyFwd:
  ldp   x2, x3, [x4], #16
  stp   x2, x3, [x5], #16
  subs  x6, x6, #16
  b.ne  _CopyFwd
  ldr   x5, =FD_BASE

_Entry:
  dsb   sy
  isb
#ifdef EMBEDDED_PAYLOAD_SIZE
  /* x1 still points at the original image (== _Payload after relocation).
     Payload sits directly behind the FD, stays where the loader put it. */
  add   x2, x1, #FD_SIZE
  ldr   x3, =EMBEDDED_PAYLOAD_SIZE
#else
  mov   x2, xzr         /* Phase 1: no embedded payload */
  mov   x3, xzr
#endif
  br    x5

_Dead:
  b     _Dead

  .ltorg

.text
.align 4

  .balign 4096

_Payload:
