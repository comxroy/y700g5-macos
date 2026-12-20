# BaldurEarlyConsole

Write-Combine GOP framebuffer early console for the Lenovo Legion Tab Y700
Gen 5 (`TB323FU` / `baldur`, SM8850P).

Built as `libBaldurEarlyConsole.a` by `scripts/build-baldur-early-console.py`
at `{tree}/build/baldur-early-console/libBaldurEarlyConsole.a`.

## Framebuffer contract (M2 contract section 1)

| Field | Value |
| --- | --- |
| Physical base | `0xFC800000` |
| Aperture | `0x2B00000` (43 MiB) |
| Mode | `1904 x 3040` |
| Stride | `7616` bytes (`1904 x 4`) |
| Format | `a8r8g8b8` (32-bit XRGB, `0x00RRGGBB`) |
| Mapping | `ml_io_map_wcomb()` → `VM_WIMG_WCOMB` (write-combine) |

Writing this 23 MiB surface through a Device-nGnRnE mapping stalls the CPU
for tens of milliseconds per line; the console therefore maps the aperture
with `ml_io_map_wcomb(pa, size)` (fallback `ml_io_map_unmappable(pa, size,
VM_WIMG_WCOMB)`), stores two pixels per 64-bit write and ends each update
with `dsb sy`.  It never reads the framebuffer back: text lives in a cached
shadow grid and scrolling redraws from that grid.

## Rendering

* XNU `iso_font` 8x16 cell at **2x scale** → 16x32 px glyphs.
* 117 columns x 91 rows of text below a 96 px header.
* Auto-scroll (`memmove` + whole-area redraw) when the cursor reaches the
  last row.
* Header band: title, stage caption, and a **coloured progress bar**
  (`baldur_early_console_progress(step, total, label)`, six stage colours).
* **Panic red band**: `baldur_early_console_panic(msg)` paints a red header,
  red border and bottom band, then normal text keeps flowing below.

## Exported symbols

```c
void baldur_early_console_init(void);          /* serial_init() */
void baldur_early_console_putc(int c);         /* cnputc() */
void baldur_early_console_write(const char *s, unsigned long len);
void baldur_early_console_puts(const char *s);
void baldur_early_console_clear(void);
void baldur_early_console_progress(unsigned int step, unsigned int total, const char *label);
void baldur_early_console_panic(const char *message);
int  baldur_early_console_ready(void);
```

The XNU source patch in `patches/xnu/core/` calls `baldur_early_console_init()`
from `serial_init()` and `baldur_early_console_putc()` from `cnputc()`, both
guarded by `-DXNU_BALDUR_EARLY_CONSOLE=1` (see `configs/baldur_macos_defconfig`).
`baldur-early-console=0` on the kernel command line disables it.

SPDX-License-Identifier: BSD-2-Clause-Patent (see `LICENSE`).
