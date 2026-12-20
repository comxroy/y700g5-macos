/*
 * Lenovo Legion Y700 Gen 5 (TB323FU / baldur, SM8850P) BootShim
 *
 * Standard relocatable ARM64 Linux kernel Image header (text_offset = 0,
 * flags = 0xa) matching stock TB323FU Android 16 boot_a. Preserves incoming x0
 * (live ABL FDT pointer) across overlap-safe copies before jumping to FD_BASE.
 *
 * Phase 1 (EMBEDDED_PAYLOAD_SIZE undefined):
 *   image_size = FD_SIZE + (_Payload - _Head)
 *   Copies FD -> FD_BASE; sets x2 = 0, x3 = 0.
 *
 * Phase 2 (EMBEDDED_PAYLOAD_SIZE defined):
 *   image_size = FD_SIZE + EMBEDDED_PAYLOAD_SIZE + (_Payload - _Head)
 *   Copies FD -> FD_BASE (0xC6900000) AND relocates the embedded payload
 *   (<= 92 MiB) into the dedicated 256 MiB reserved "Kernel" DDR region
 *   (0xC7800000..0xD7800000, mapped Reserv WRITE_BACK_XN in MemoryMapLib.c).
 *   Chooses 0xC7800000 or 0xCF800000 so the executing BootShim is never
 *   overwritten, and orders the FD/payload copies to avoid any overlap.
 *   Passes x0 = ABL FDT (untouched), x2 = relocated payload base, x3 = size.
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
#ifdef EMBEDDED_PAYLOAD_SIZE
  /* Pick payload destination inside Kernel (0xC7800000..0xD7800000, 256 MiB)
     that cannot overlap the currently executing BootShim (_Head). */
  adr   x8, _Head
  ldr   x9, =0xC7800000
  ldr   x10, =0xCF800000
  cmp   x8, x9
  b.lo  _DstReady
  cmp   x8, x10
  b.hs  _DstReady
  mov   x9, x10
_DstReady:
  /* If src_fd (x1) < FD_BASE + FD_SIZE, src_payload could overlap FD_BASE,
     so relocate payload first, then FD. Otherwise copy FD first, then payload. */
  ldr   x10, =FD_BASE
  ldr   x11, =FD_SIZE
  add   x12, x10, x11
  cmp   x1, x12
  b.hs  _FdFirst

  /* Payload first -> x9 */
  add   x4, x1, x11
  mov   x5, x9
  ldr   x6, =EMBEDDED_PAYLOAD_SIZE
  bl    _CopyRange

  /* Then FD -> FD_BASE */
  mov   x4, x1
  ldr   x5, =FD_BASE
  ldr   x6, =FD_SIZE
  bl    _CopyRange
  b     _Entry

_FdFirst:
  /* FD first -> FD_BASE */
  mov   x4, x1
  ldr   x5, =FD_BASE
  ldr   x6, =FD_SIZE
  bl    _CopyRange

  /* Then payload -> x9 */
  ldr   x11, =FD_SIZE
  add   x4, x1, x11
  mov   x5, x9
  ldr   x6, =EMBEDDED_PAYLOAD_SIZE
  bl    _CopyRange
  b     _Entry
#else
  mov   x4, x1
  ldr   x5, =FD_BASE
  ldr   x6, =FD_SIZE
  bl    _CopyRange
#endif

_Entry:
  dsb   sy
  isb
  ldr   x5, =FD_BASE
#ifdef EMBEDDED_PAYLOAD_SIZE
  mov   x2, x9
  ldr   x3, =EMBEDDED_PAYLOAD_SIZE
#else
  mov   x2, xzr         /* Phase 1: no embedded payload */
  mov   x3, xzr
#endif
  br    x5

/*
 * Overlap-safe 16-byte copy: x4 = src, x5 = dst, x6 = len (multiple of 16).
 * Preserves x0, x1, x8, x9, x10, x11, x12.
 */
_CopyRange:
  cbz   x6, _CopyDone
  cmp   x4, x5
  beq   _CopyDone
  b.hs  _CopyFwd
  add   x7, x4, x6
  cmp   x5, x7
  b.hs  _CopyFwd

  /* Forward overlap (src < dst < src + len): copy backwards */
  add   x4, x4, x6
  add   x5, x5, x6
_CopyBwd:
  ldp   x2, x3, [x4, #-16]!
  stp   x2, x3, [x5, #-16]!
  subs  x6, x6, #16
  b.ne  _CopyBwd
  ret

_CopyFwd:
  ldp   x2, x3, [x4], #16
  stp   x2, x3, [x5], #16
  subs  x6, x6, #16
  b.ne  _CopyFwd
_CopyDone:
  ret

_Dead:
  b     _Dead

  .ltorg

.text
.align 4

  .balign 4096

_Payload:
