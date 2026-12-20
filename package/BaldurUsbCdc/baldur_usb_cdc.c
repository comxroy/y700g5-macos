/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Baldur USB CDC-ACM early console (Lenovo Legion Tab Y700 Gen 5 / TB323FU).
 *
 * The SM8850P DWC3 controller has already been left clocked and in device
 * role by the bootloader (ABL), so the early XNU kernel can reuse it as a
 * polled USB CDC-ACM serial port for bring-up logs over the short-edge
 * USB-C connector (no interrupts, no IOKit, no allocation).
 *
 * Hardware (docs/M2-CONTRACT.md section 1 + board.toml):
 *   DWC3 core     0x0A600000 .. 0x0A60E000 (core registers at +0xC000)
 *   QSCRATCH      0x0A6F8800
 *   GCC USB page  0x00139000
 *   APPS SMMU     0x15000000 (0x200000), USB SID 0x40
 *
 * Boot-args:
 *   baldur-usb-cdc=0       disable (default: enabled when the kernel calls init)
 *   baldur-usb-cdc=1       enable
 *
 * Exported (see baldur_usb_cdc.h):
 *   baldur_usb_cdc_init(void)        from arm_init() (XNU_BALDUR_USB_CDC=1)
 *   baldur_usb_cdc_putc(int c)       from serial_console cnputc()
 *   baldur_usb_cdc_write / flush / poll / panic / thread_start
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <kern/clock.h>
#include <kern/cpu_number.h>
#include <kern/processor.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <vm/pmap.h>

#include "Dwc3.h"
#include "baldur_usb_cdc.h"

#define BALDUR_USB_GCC_PHYS        0x00139000ULL
#define BALDUR_USB_GCC_BYTES       0x1000U
#define BALDUR_USB_GDSCR           0x04U
#define BALDUR_USB_CLK_CORE        0x18U
#define BALDUR_USB_DWC_PHYS        0x0A600000ULL
#define BALDUR_USB_DWC_BYTES       0xE000U
#define BALDUR_USB_SMMU_PHYS       0x15000000ULL
#define BALDUR_USB_SMMU_BYTES      0x200000U
#define BALDUR_USB_SID             0x40U
#define BALDUR_USB_QSCRATCH_PHYS   0x0A6F8800ULL

#define BALDUR_USB_RING_BYTES      (256u * 1024u)

#define BALDUR_USB_VID             0x1209
#define BALDUR_USB_PID             0x323F

static uint8_t ring[BALDUR_USB_RING_BYTES];
static uint64_t ring_end, tx_cursor, ring_lost;
static volatile uint32_t ring_lock, dev_lock, panic_once;
static volatile uint32_t capture, active, thread_running;
static uint64_t freq;

static uintptr_t gcc, regs, smmu, qs;
static uint64_t dma_phys;
static uint64_t ctx[DWC3_CONTEXT_BYTES / 8];
static uint8_t dma_buf[DWC3_DMA_BYTES] __attribute__((aligned(4096)));
static const char *hw_err;
static uint32_t trace_ev, trace_a, trace_b;
static uint32_t diag_gcc_bcr, diag_gcc_gdscr, diag_smmu_cr0, diag_smmu_id0, diag_smmu_id1, diag_dwc3_id;
static uint32_t smmu_slot = 0xffffffffu;
static uint32_t smmu_bank = 0xffffffffu;
static uint32_t smmu_pages;
static uint32_t smmu_claim_state;   /* 1 claimed, 2 reused, 3 CLIENTPD bypass */

static uint64_t
ticks (void)
{
  uint64_t v;
  __asm__ volatile ("isb\n\tmrs %0, cntvct_el0" : "=r" (v));
  return v;
}

static uint32_t
rd (uintptr_t b, uint32_t o)
{
  uint32_t v = *(volatile uint32_t *)(b + o);
  __asm__ volatile ("dmb oshld" ::: "memory");
  return v;
}

static void
wr (uintptr_t b, uint32_t o, uint32_t v)
{
  __asm__ volatile ("str %w0, [%1]\n\tdsb sy" :: "r" (v), "r" (b + o) : "memory");
}

static int
trylock (volatile uint32_t *l)
{
  uint32_t zero = 0;
  return __atomic_compare_exchange_n (l, &zero, 1u, 0u, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

static void
unlock (volatile uint32_t *l)
{
  __atomic_store_n (l, 0u, __ATOMIC_RELEASE);
}

static void
spin_us (uint64_t us)
{
  uint64_t start = ticks ();
  uint64_t want = us * freq / 1000000u;
  while (ticks () - start < want) {
    __asm__ volatile ("yield");
  }
}

static void
ring_put (uint8_t b)
{
  if (!trylock (&ring_lock)) {
    __atomic_fetch_add (&ring_lost, 1, __ATOMIC_RELAXED);
    return;
  }
  ring[ring_end % BALDUR_USB_RING_BYTES] = b;
  ring_end++;
  unlock (&ring_lock);
}

static void
ring_puts (const char *s)
{
  while (*s) {
    ring_put ((uint8_t)*s++);
  }
}

static void
ring_hex (uint32_t v)
{
  static const char digits[] = "0123456789abcdef";
  char out[11];
  unsigned i;

  out[0] = '0';
  out[1] = 'x';
  for (i = 0u; i < 8u; i++) {
    out[2u + i] = digits[(v >> (28u - 4u * i)) & 15u];
  }
  out[10] = 0;
  ring_puts (out);
}

/* One compact line with the three IDs the bring-up report needs:
 * GCC BCR/GDSCR, APPS SMMU CR0/IDR0/IDR1 and the DWC3 GSNPSID, plus the
 * stream-match slot and context bank claimed for USB SID 0x40. */
static void
diag_log (void)
{
  ring_puts ("BALDUR_USB: diag gcc bcr=");
  ring_hex (diag_gcc_bcr);
  ring_puts (" gdscr=");
  ring_hex (diag_gcc_gdscr);
  ring_puts (" smmu cr0=");
  ring_hex (diag_smmu_cr0);
  ring_puts (" id0=");
  ring_hex (diag_smmu_id0);
  ring_puts (" id1=");
  ring_hex (diag_smmu_id1);
  ring_puts (" dwc3 id=");
  ring_hex (diag_dwc3_id);
  ring_puts (" sid=0x40 smr=");
  ring_hex (smmu_slot);
  ring_puts (" bank=");
  ring_hex (smmu_bank);
  ring_puts (" pages=");
  ring_hex (smmu_pages);
  ring_puts (" claim=");
  ring_hex (smmu_claim_state);
  ring_puts ("\r\n");
}

static size_t
ring_take (uint8_t *out, size_t cap)
{
  size_t n = 0;
  if (!trylock (&ring_lock)) {
    return 0;
  }
  if (ring_end - tx_cursor > BALDUR_USB_RING_BYTES) {
    ring_lost += ring_end - tx_cursor - BALDUR_USB_RING_BYTES;
    tx_cursor = ring_end - BALDUR_USB_RING_BYTES;
  }
  while (tx_cursor < ring_end && n < cap) {
    out[n++] = ring[tx_cursor++ % BALDUR_USB_RING_BYTES];
  }
  unlock (&ring_lock);
  return n;
}

/* ---- DWC3 platform callbacks --------------------------------------------- */

static uint32_t
io_rd (void *c, uint32_t o)
{
  (void)c;
  return o < BALDUR_USB_DWC_BYTES && !(o & 3) ? rd (regs, o) : 0;
}

static void
io_wr (void *c, uint32_t o, uint32_t v)
{
  (void)c;
  if (o < BALDUR_USB_DWC_BYTES && !(o & 3)) {
    wr (regs, o, v);
  }
}

static void
io_delay (void *c, uint32_t us)
{
  (void)c;
  spin_us (us);
}

static void
io_barrier (void *c)
{
  (void)c;
  __asm__ volatile ("dsb sy" ::: "memory");
}

static void
io_sync (void *c, void *cpu, size_t bytes, enum dwc3_sync_direction d)
{
  uintptr_t p = (uintptr_t)cpu, base = (uintptr_t)dma_buf, end;
  (void)c;
  if (p < base || p > base + DWC3_DMA_BYTES || bytes > base + DWC3_DMA_BYTES - p) {
    return;
  }
  end = (p + bytes + 63) & ~(uintptr_t)63;
  for (p &= ~(uintptr_t)63; p < end; p += 64) {
    if (d == DWC3_TO_DEVICE) {
      __asm__ volatile ("dc cvac, %0" :: "r" (p) : "memory");
    } else {
      __asm__ volatile ("dc civac, %0" :: "r" (p) : "memory");
    }
  }
  __asm__ volatile ("dsb sy" ::: "memory");
}

static void
io_trace (void *c, enum dwc3_trace e, uint32_t a, uint32_t b)
{
  (void)c;
  trace_ev = (uint32_t)e;
  trace_a = a;
  trace_b = b;
}

static struct dwc3 *
dev (void)
{
  return (struct dwc3 *)(void *)ctx;
}

/* ---- APPS SMMU (qsmmu-v500): claim a bypass context for USB SID 0x40 -----
 *
 * ABL hands off with SID 0x40 unmatched: no valid SMR covers it and the SMMU
 * is live (CLIENTPD=0).  Claim the first free SMR slot and a context bank no
 * other valid stream selects (UFS SID 0x60 and its bank stay untouched), then
 * leave the bank translating nothing: SCTLR.M=0, CBAR.TYPE=S1_TRANS_S2_BYPASS
 * (0x10000) with CBA2R.VA64=1, and the stream pointing at the bank with an
 * ordinary TYPE=TRANSLATE S2CR.  This firmware never reads a TYPE=BYPASS S2CR
 * back as bypass (it reads as FAULT), so the context-bank bypass is the path.
 */

#define BALDUR_SMMU_SMR(i)       (0x800u + 4u * (i))
#define BALDUR_SMMU_S2CR(i)      (0xc00u + 4u * (i))
#define BALDUR_SMMU_CBAR(i)      (0x1000u + 4u * (i))
#define BALDUR_SMMU_CBA2R(i)     (0x1800u + 4u * (i))
#define BALDUR_SMMU_SCTLR(p, i)  (((p) + (i)) * 4096u)
#define BALDUR_SMMU_BYPASS_CBAR  0x10000u

static uint32_t
smmu_addr_bits (uint32_t code)
{
  static const uint8_t bits[] = { 32, 36, 40, 42, 44, 48 };
  return code < 6u ? (uint32_t)bits[code] : 0u;
}

static const char *
smmu_claim (uint64_t dma, uint64_t bytes)
{
  uint32_t cr0 = rd (smmu, 0), id0 = rd (smmu, 0x20), id1 = rd (smmu, 0x24), id2 = rd (smmu, 0x28);
  uint32_t streams = id0 & 255u, banks = id1 & 255u, stage2 = (id1 >> 16) & 255u;
  uint32_t pages = 1u << (((id1 >> 28) & 7u) + 1u);
  uint32_t i, shift, slot = 0xffffffffu, free_slot = 0xffffffffu, matches = 0u, match_mask = 0u;
  uint32_t s2cr = 0u, mask, type, bank = 0xffffffffu;
  uint32_t sctlr, cbar, cba2r;
  uint8_t used[128];

  if ((cr0 & 9u) != 0u || (id0 & 0x48000000u) != 0x48000000u || (id2 & 0x1000u) == 0u ||
      (id1 & 0x80000000u) != 0u || streams == 0u || banks == 0u || banks > pages ||
      stage2 > banks || pages * 8192u > BALDUR_USB_SMMU_BYTES) {
    return "smmu-id";
  }
  for (shift = 0u; shift <= 8u; shift += 4u) {
    uint32_t bits = smmu_addr_bits ((id2 >> shift) & 15u);
    if (bits == 0u || dma >= (1ULL << bits) || bytes > (1ULL << bits) - dma) {
      return "smmu-width";
    }
  }
  smmu_pages = pages;

  for (i = 0u; i < streams; i++) {
    uint32_t v = rd (smmu, BALDUR_SMMU_SMR (i));
    if ((v & 0x80000000u) == 0u) {
      if (free_slot == 0xffffffffu) {
        free_slot = i;
      }
      continue;
    }
    mask = (v >> 16) & 0x7fffu;
    if ((((v ^ BALDUR_USB_SID) & 0xffffu) & ~mask) != 0u) {
      continue;
    }
    matches++;
    slot = i;
    match_mask = mask;
    s2cr = rd (smmu, BALDUR_SMMU_S2CR (i));
  }
  if (matches > 1u) {
    return "smmu-multi";
  }
  if (matches == 1u && match_mask != 0u) {
    return "smmu-shared";
  }
  if (matches == 0u) {
    if (free_slot == 0xffffffffu) {
      return "smmu-noslot";
    }
    slot = free_slot;
    s2cr = 0u;
  }
  type = (s2cr >> 16) & 3u;
  if (matches == 1u && type == 1u) {
    smmu_slot = slot;               /* a real TYPE=BYPASS S2CR: already done */
    smmu_claim_state = 2u;
    return NULL;
  }
  if (matches == 1u && type != 0u) {
    return "smmu-type";
  }

  /* Banks referenced by another valid stream are off limits. */
  memset (used, 0, sizeof (used));
  for (i = 0u; i < streams; i++) {
    uint32_t v, c;
    if (i == slot) {
      continue;
    }
    v = rd (smmu, BALDUR_SMMU_SMR (i));
    if ((v & 0x80000000u) == 0u) {
      continue;
    }
    c = rd (smmu, BALDUR_SMMU_S2CR (i));
    if (((c >> 16) & 3u) == 0u && (c & 0xffu) < banks) {
      used[c & 0xffu] = 1u;
    }
  }

  if (matches == 1u) {
    bank = s2cr & 0xffu;
    if (bank >= banks || bank < stage2 || used[bank] != 0u) {
      return "smmu-bank";
    }
  } else {
    for (i = 1u; i < banks; i++) {
      uint32_t candidate = banks - i;   /* banks-1 down to 1; bank 0 stays for GPI */
      if (used[candidate] != 0u || candidate < stage2) {
        continue;
      }
      if ((rd (smmu, BALDUR_SMMU_SCTLR (pages, candidate)) & 1u) != 0u) {
        continue;                       /* translation enabled: a live bank */
      }
      bank = candidate;
      break;
    }
    if (bank == 0xffffffffu) {
      return "smmu-nobank";
    }
  }

  sctlr = rd (smmu, BALDUR_SMMU_SCTLR (pages, bank));
  cbar = rd (smmu, BALDUR_SMMU_CBAR (bank));
  cba2r = rd (smmu, BALDUR_SMMU_CBA2R (bank));
  if ((sctlr & 1u) != 0u) {
    return "smmu-bank";             /* a live S1 translation, not a bypass */
  }
  if (cba2r != 1u) {
    wr (smmu, BALDUR_SMMU_CBA2R (bank), 1u);              /* VA64: full address range */
  }
  if (((cbar >> 16) & 3u) != 1u) {
    wr (smmu, BALDUR_SMMU_CBAR (bank), BALDUR_SMMU_BYPASS_CBAR);  /* S1_TRANS_S2_BYPASS */
  }
  if (matches == 0u) {
    wr (smmu, BALDUR_SMMU_S2CR (slot), bank);              /* TYPE=TRANSLATE -> bypass bank */
    wr (smmu, BALDUR_SMMU_SMR (slot), 0x80000000u | BALDUR_USB_SID);
  }
  __asm__ volatile ("dsb sy" ::: "memory");

  smmu_slot = slot;
  smmu_bank = bank;
  smmu_claim_state = matches == 1u ? 2u : 1u;
  return NULL;
}

/* ---- hardware bring-up --------------------------------------------------- */

static const char *
hw_init (void)
{
  uint64_t ctr;
  uint32_t power, id, ctl, width;

  __asm__ volatile ("mrs %0, ctr_el0" : "=r" (ctr));
  if ((4u << ((ctr >> 16) & 15)) != 64) {
    return "cache-line";
  }
  gcc = ml_io_map (BALDUR_USB_GCC_PHYS, BALDUR_USB_GCC_BYTES);
  if (gcc == 0) {
    return "gcc-map";
  }
  diag_gcc_bcr = rd (gcc, 0);
  power = rd (gcc, BALDUR_USB_GDSCR);
  diag_gcc_gdscr = power;
  if ((power & 0x80000000u) == 0 || (power & 1u) != 0 ||
      (rd (gcc, BALDUR_USB_CLK_CORE) & 0x80000000u) != 0) {
    return "inherited-power";
  }
  regs = ml_io_map (BALDUR_USB_DWC_PHYS, BALDUR_USB_DWC_BYTES);
  smmu = ml_io_map (BALDUR_USB_SMMU_PHYS, BALDUR_USB_SMMU_BYTES);
  if (regs == 0 || smmu == 0) {
    return "dwc3-map";
  }
  diag_smmu_cr0 = rd (smmu, 0);
  diag_smmu_id0 = rd (smmu, 0x20);
  diag_smmu_id1 = rd (smmu, 0x24);
  qs = ml_io_map (BALDUR_USB_QSCRATCH_PHYS & ~0xfffULL, 0x1000) +
       (BALDUR_USB_QSCRATCH_PHYS & 0xfff);

  /* DWC3 core registers sit at +0xC000 (the same Qualcomm wrapper as the
   * previous generation; core register offsets are unchanged). */
  id = rd (regs, 0xc120);
  diag_dwc3_id = id;
  ctl = rd (regs, 0xc110);
  width = rd (regs, 0xc140) >> 24;
  if (((id >> 16) != 0x5533 && (id >> 16) != 0x3331) || ((ctl >> 12) & 3) != 2 ||
      width < 32 || width > 64) {
    return "device-role";
  }
  dma_phys = ml_static_vtop ((vm_offset_t)dma_buf);
  if ((dma_phys & 4095u) ||
      ml_static_vtop ((vm_offset_t)dma_buf + DWC3_DMA_BYTES - 1) != dma_phys + DWC3_DMA_BYTES - 1 ||
      (width < 64 && dma_phys + DWC3_DMA_BYTES > (1ULL << width))) {
    return "dma-contiguity";
  }
  {
    const char *m = smmu_claim (dma_phys, DWC3_DMA_BYTES);
    if (m != NULL) {
      return m;
    }
  }
  if (dwc3_context_bytes () > sizeof (ctx)) {
    return "context";
  }
  static const struct dwc3_platform io = {
    NULL, io_rd, io_wr, io_delay, io_sync, io_barrier, io_trace
  };
  static const struct dwc3_identity ident = {
    BALDUR_USB_VID, BALDUR_USB_PID, "Baldur Lab", "TB323FU XNU Debug", "BALDUR-MACOS"
  };
  /* The SID 0x40 bypass is in place: dwc3_init stops the controller, soft
   * resets it (DCTL.CSFTRST) and dwc3_start sets RUN_STOP=1, so the host
   * re-enumerates 1209:323f with the bypass mapping active. */
  if (dwc3_init (ctx, sizeof (ctx), &io, &ident, dma_buf, dma_phys, DWC3_DMA_BYTES)) {
    return "dwc3-init";
  }
  /* Qualcomm VBUS/session-valid override, other fields preserved. */
  wr (qs, 0x10, rd (qs, 0x10) | (1u << 20) | (1u << 28));
  wr (qs, 0x30, rd (qs, 0x30) | (1u << 24));
  if (dwc3_start (dev ())) {
    return "dwc3-start";
  }
  return NULL;
}

/* ---- polling engine ------------------------------------------------------ */

/* Caller holds dev_lock. */
static void
pump (unsigned budget)
{
  uint8_t buf[512];

  if (!active || dwc3_poll (dev (), budget) < 0) {
    return;
  }
  if (dwc3_ready (dev ())) {
    size_t room = DWC3_TX_BYTES - dwc3_queued (dev ());
    size_t n = room < sizeof (buf) ? room : sizeof (buf);
    n = ring_take (buf, n);
    if (n != 0) {
      (void)dwc3_queue (dev (), buf, n);
    }
  }
}

/* Drain for at most us microseconds; returns after the queue is empty. */
static void
drain (uint64_t us)
{
  uint64_t end = ticks () + us * freq / 1000000u;

  while (active && dwc3_ready (dev ()) && ticks () < end) {
    struct dwc3_snapshot s;
    pump (16);
    dwc3_snapshot (dev (), &s);
    if (!s.queued && !(s.active_endpoints & (1u << 5)) && ring_end == tx_cursor) {
      return;
    }
    spin_us (200);
  }
}

void
baldur_usb_cdc_poll (void)
{
  if (!capture || !trylock (&dev_lock)) {
    return;
  }
  pump (64);
  unlock (&dev_lock);
}

void
baldur_usb_cdc_flush (void)
{
  if (!capture) {
    return;
  }
  if (!trylock (&dev_lock)) {
    return;
  }
  drain (200000u);
  unlock (&dev_lock);
}

/* Driven by the console hook: one small pump per newline on the boot CPU,
 * plus the poll thread when it is running. */
void
baldur_usb_cdc_putc (int c)
{
  if (!capture) {
    return;
  }
  ring_put ((uint8_t)c);
  if (c != '\n' || panic_once) {
    return;
  }
  if (cpu_number () == ml_get_boot_cpu_number () && trylock (&dev_lock)) {
    pump (16);
    unlock (&dev_lock);
  }
}

void
baldur_usb_cdc_write (const char *s, unsigned long len)
{
  unsigned long i;

  if (s == NULL) {
    return;
  }
  for (i = 0; i < len; i++) {
    baldur_usb_cdc_putc ((int)(unsigned char)s[i]);
  }
}

/* ---- init ---------------------------------------------------------------- */

void
baldur_usb_cdc_init (void)
{
  uint32_t on = 1u;
  const char *err;

  if (__atomic_load_n (&capture, __ATOMIC_ACQUIRE) != 0u) {
    return;
  }
  if (PE_parse_boot_argn ("baldur-usb-cdc", &on, sizeof (on)) && on == 0u) {
    return;
  }
  __asm__ volatile ("mrs %0, cntfrq_el0" : "=r" (freq));
  if (freq == 0) {
    return;
  }
  capture = 1u;
  ring_puts ("BALDUR_USB: early CDC console from arm_init\r\n");

  err = hw_init ();
  hw_err = err;
  diag_log ();
  if (err != NULL) {
    ring_puts ("BALDUR_USB: unavailable: ");
    ring_puts (err);
    ring_puts ("\r\n");
    return;
  }
  active = 1u;
  ring_puts ("BALDUR_USB: SM8850P DWC3 CDC-ACM 1209:323f active (polled)\r\n");
}

static void __attribute__((noreturn))
poll_worker (void *arg, wait_result_t wr_)
{
  (void)arg;
  (void)wr_;
  thread_bind (master_processor);
  thread_block (THREAD_CONTINUE_NULL);   /* migrate to the boot CPU */
  thread_running = 1u;
  for (;;) {
    if (trylock (&dev_lock)) {
      pump (64);
      unlock (&dev_lock);
    }
    assert_wait_timeout ((event_t)(uintptr_t)&thread_running, THREAD_UNINT, 1, NSEC_PER_MSEC);
    thread_block (THREAD_CONTINUE_NULL);
  }
}

void
baldur_usb_cdc_thread_start (void)
{
  thread_t t = THREAD_NULL;

  if (!capture) {
    return;
  }
  if (kernel_thread_start (poll_worker, NULL, &t) == KERN_SUCCESS) {
    thread_deallocate (t);
  } else {
    ring_puts ("BALDUR_USB: poll thread not started\r\n");
  }
}

/* ---- panic drain --------------------------------------------------------- */

/* Called from panic_spin_forever()/kdp_machine_reboot_type(); other CPUs halted. */
void
baldur_usb_cdc_panic (void)
{
  static const char begin[] = "\r\nBALDUR PANIC BEGIN\r\n";
  static const char end[] = "\r\nBALDUR PANIC END\r\n";

  if (__atomic_exchange_n (&panic_once, 1u, __ATOMIC_ACQ_REL) != 0u) {
    return;
  }
  (void)ml_set_interrupts_enabled (FALSE);
  if (!capture) {
    return;
  }
  for (unsigned i = 0; i < 1000 && !trylock (&dev_lock); i++) {
    spin_us (100);                /* a halted CPU may hold it; take over after 100 ms */
  }
  if (!active) {
    return;
  }
  drain (3000000u);
  (void)dwc3_queue (dev (), begin, sizeof (begin) - 1);
  drain (1000000u);
  (void)dwc3_queue (dev (), end, sizeof (end) - 1);
  drain (1000000u);

  /* Give the host time to read the framed panic before the watchdog bites. */
  for (unsigned i = 0; i < 5000u; i++) {
    if (trylock (&dev_lock)) {
      pump (16);
      unlock (&dev_lock);
    }
    spin_us (1000u);
  }
}

/* ---- status for the bring-up report -------------------------------------- */

int
baldur_usb_cdc_ready (void)
{
  return __atomic_load_n (&active, __ATOMIC_ACQUIRE) != 0;
}

const char *
baldur_usb_cdc_error (void)
{
  return hw_err;
}
