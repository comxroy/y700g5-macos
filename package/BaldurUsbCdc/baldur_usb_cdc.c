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

/* ---- SMMUv2 identity check (read-only, no SMMU writes) ------------------- */

static const char *
smmu_identity (uint64_t dma, uint64_t bytes)
{
  static const uint32_t widths[] = { 32, 36, 40, 42, 44, 48 };
  uint32_t cr0 = rd (smmu, 0), id0 = rd (smmu, 0x20), id1 = rd (smmu, 0x24), id2 = rd (smmu, 0x28);
  uint32_t streams = id0 & 255, banks = id1 & 255, stage2 = (id1 >> 16) & 255;
  uint32_t pages = 1u << (((id1 >> 28) & 7) + 1), ias = id2 & 15, oas = (id2 >> 4) & 15;
  uint32_t smr = 0, slot = 0, matches = 0, s2cr, type, bank;
  if ((cr0 & 9u) || (id0 & 0x48000000u) != 0x48000000u || !(id2 & 0x1000) || (id1 & 0x80000000u) ||
      !streams || !banks || banks > pages || stage2 > banks || pages * 8192u > BALDUR_USB_SMMU_BYTES) {
    return "smmu-id";
  }
  if (ias > 5 || oas > 5 || dma + bytes > (1ULL << widths[ias]) || dma + bytes > (1ULL << widths[oas])) {
    return "smmu-width";
  }
  for (uint32_t i = 0; i < streams; i++) {
    uint32_t v = rd (smmu, 0x800 + 4 * i), mask = (v >> 16) & 0x7fff;
    if ((v & 0x80000000u) && !(((v ^ BALDUR_USB_SID) & 0xffff) & ~mask)) {
      matches++; slot = i; smr = v;
    }
  }
  if (matches != 1 || (smr & 0xffff) != BALDUR_USB_SID || ((smr >> 16) & 0x7fff)) {
    return "smmu-stream";
  }
  s2cr = rd (smmu, 0xc00 + 4 * slot);
  type = (s2cr >> 16) & 3;
  if (type == 1) {
    return NULL;                    /* bypass */
  }
  bank = s2cr & 255;
  if (type != 0 || bank >= banks || bank < stage2 ||
      ((rd (smmu, 0x1000 + 4 * bank) >> 16) & 3) != 1 || !(rd (smmu, 0x1800 + 4 * bank) & 1) ||
      (rd (smmu, (pages + bank) * 4096) & 1)) {
    return "smmu-bank";
  }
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
  power = rd (gcc, BALDUR_USB_GDSCR);
  if ((power & 0x80000000u) == 0 || (power & 1u) != 0 ||
      (rd (gcc, BALDUR_USB_CLK_CORE) & 0x80000000u) != 0) {
    return "inherited-power";
  }
  regs = ml_io_map (BALDUR_USB_DWC_PHYS, BALDUR_USB_DWC_BYTES);
  smmu = ml_io_map (BALDUR_USB_SMMU_PHYS, BALDUR_USB_SMMU_BYTES);
  if (regs == 0 || smmu == 0) {
    return "dwc3-map";
  }
  qs = ml_io_map (BALDUR_USB_QSCRATCH_PHYS & ~0xfffULL, 0x1000) +
       (BALDUR_USB_QSCRATCH_PHYS & 0xfff);

  /* DWC3 core registers sit at +0xC000 (same Qualcomm wrapper as SM8750). */
  id = rd (regs, 0xc120);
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
    const char *m = smmu_identity (dma_phys, DWC3_DMA_BYTES);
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
