/* SPDX-License-Identifier: GPL-2.0-only */
/* Nezha/SM8850 Peach: board power, CESTA v3, PCIe0 and isolated firmware DMA.
 * Register sequences follow Qualcomm's pci-msm.c, crm-v2.c, clk-rpmh.c and
 * rpmh-regulator.c, plus this phone's captured DT. No Linux module ABI.
 * Opt-in nezha_wifi=1; en0 is discovered after firmware initialization.
 * Its data link stays down until actual association/security completion.
 * All buffers and mappings live until reboot, including on failure. */
/* Pudding (Xiaomi 17, SM8850, iPadOS 17.7.11 21H461) WCN7860 Peach v2 Wi-Fi driver.
 * Ported from u0er/unixnu-wcn7860-wifidriver (rev 0452).
 * Hardware-verified 100% DT match against Xiaomi 17 live.dts:
 *   pcie@1c00000 (199/199 PHY seq, 13/13 SM seq, 7/7 branch seq),
 *   qcom,cnss-peach (PCI 17cb:110e, SMMU SID 0x1401, 7 PMIC rails, C1A_E0, lmx.lvl),
 *   TLMM GPIO 16/18/19/102/103/104/204/205, apps RSC DRV2 @ 0x18920000, cmd-db @ 0x81c60000.
 * Boot-arg:
 *   pudding_wifi=0  (default) disabled
 *   pudding_wifi=1  full bringup (or hardware-only through phase 4 if firmware not packed)
 *   pudding_wifi=2  Phase 1-4 PCIe0 + WCN7860 17cb:110e + SMMU SID 0x1401 hardware probe only
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/random.h>
#include <sys/fcntl.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <stdarg.h>
#include <libkern/libkern.h>
#include "BaldurWifi.h"
#include "BaldurAddonFw.h"
#include "ArmSmmu4KStreams.h"
#include "vendor/PeachMhiFirmware.h"
#include "vendor/PeachMhiHost.h"
#include "vendor/PeachWlfw.h"
#include "vendor/PeachCe.h"
#include "vendor/PeachHtc.h"
#include "vendor/PeachHtt.h"
#include "vendor/PeachWmi.h"
#include "vendor/PeachSrng.h"
#include "vendor/PeachRx.h"
#include "vendor/PeachTx.h"
#include "vendor/PeachStation.h"
#include "vendor/PeachRsn.h"
#include "vendor/PeachNet.h"
#include "vendor/NezhaPcieData.h"

extern kern_return_t thread_terminate(thread_t);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, unsigned int);
extern vnode_t rootvnode;

uintptr_t
baldur_wifi_map_io(uint64_t pa, size_t bytes)
{
	if (!bytes) {
		return 0;
	}
	uint64_t base_pa = pa & ~UINT64_C(4095);
	uint64_t lead = pa - base_pa;
	size_t map_bytes = (size_t)((bytes + lead + 4095ull) & ~UINT64_C(4095));
	vm_offset_t va = ml_io_map_unmappable((vm_offset_t)base_pa, (vm_size_t)map_bytes, VM_WIMG_IO);
	return va ? (uintptr_t)(va + lead) : 0;
}

uintptr_t
baldur_wifi_alloc_dma(size_t bytes, uint64_t *pa_out, int write_combine)
{
	uintptr_t virt = baldur_wifi_alloc_dma_raw(bytes, pa_out);
	if (!virt || !write_combine) {
		return virt;
	}
	size_t alloc_bytes = (bytes + 4095u) & ~((size_t)4095u);
	vm_offset_t wc_va = ml_io_map_unmappable((vm_offset_t)(*pa_out), (vm_size_t)alloc_bytes, VM_WIMG_WCOMB);
	if (!wc_va) {
		*pa_out = 0;
		return 0;
	}
	return (uintptr_t)wc_va;
}

static int wifi_boot_mode;
static volatile int wifi_last_err;
static uint32_t wifi_started_once;
static LCK_GRP_DECLARE(wifi_plat_grp, "baldur-wifi-plat");
static LCK_MTX_DECLARE(wifi_smmu_mtx, &wifi_plat_grp);
static LCK_MTX_DECLARE(wifi_rpmh_mtx, &wifi_plat_grp);

#define wifi_log printf
static inline void pudding_log_pump(void) {}

/* Direct MMIO helper with full ordering barrier (matches pudding_gpu/usb/touch). */
static unsigned
fuxi_gpu_access(uintptr_t va, uint64_t *value, unsigned write, unsigned wide)
{
	if (!va || !value) {
		return 1u;
	}
	if (write) {
		__asm__ volatile("dsb st" ::: "memory");
		if (wide) {
			*(volatile uint64_t *)va = *value;
		} else {
			*(volatile uint32_t *)va = (uint32_t)*value;
		}
		__asm__ volatile("dsb sy" ::: "memory");
	} else {
		if (wide) {
			*value = *(volatile uint64_t *)va;
		} else {
			*value = *(volatile uint32_t *)va;
		}
		__asm__ volatile("dsb ld" ::: "memory");
	}
	return 0u;
}

static void
pandora_apps_smmu_lock(void)
{
	lck_mtx_lock(&wifi_smmu_mtx);
}

static void
pandora_apps_smmu_unlock(void)
{
	lck_mtx_unlock(&wifi_smmu_mtx);
}

/* ---- SM8850 RPMh VRM & ARC voting via apps RSC DRV2 (0x18920000) + cmd-db (0x81c60000) ---- */
#define PW_RSC_PA       0x18920000ull
#define PW_RSC_SIZE     0x10000u
#define PW_CMDDB_PA     0x81c60000ull
#define PW_CMDDB_SIZE   0x20000u
#define PW_CMDDB_MAGIC  0x0c0330dbu
#define PW_TCS_OFF      0xd00u
#define PW_TCS_STRIDE   0x2a0u
#define PW_ACTIVE_N     3u

static vm_offset_t pw_rsc_va, pw_db_va;
static int pw_rpmh_state; /* 0 uninit, 1 ok, -1 failed */

static inline uint32_t
pw_rd32(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile("dsb ld" ::: "memory");
	return v;
}

static inline void
pw_wr32(vm_offset_t base, uint32_t off, uint32_t v)
{
	__asm__ volatile("dsb st" ::: "memory");
	*(volatile uint32_t *)(base + off) = v;
	__asm__ volatile("dsb sy" ::: "memory");
}

static uint16_t
pw_db16(uint32_t off)
{
	return (uint16_t)(pw_rd32(pw_db_va, off & ~3u) >> (8u * (off & 3u)));
}

static int
pw_rpmh_init_locked(void)
{
	if (pw_rpmh_state != 0) {
		return pw_rpmh_state > 0 ? 0 : ENODEV;
	}
	pw_rsc_va = ml_io_map_unmappable((vm_offset_t)PW_RSC_PA, PW_RSC_SIZE, VM_WIMG_IO);
	pw_db_va = ml_io_map_unmappable((vm_offset_t)PW_CMDDB_PA, PW_CMDDB_SIZE, VM_WIMG_IO);
	if (!pw_rsc_va || !pw_db_va) {
		pw_rpmh_state = -1;
		return ENOMEM;
	}
	uint32_t magic = pw_rd32(pw_db_va, 4);
	uint32_t id = pw_rd32(pw_rsc_va, 0);
	unsigned major = (id >> 16) & 0xffu;
	if (magic != PW_CMDDB_MAGIC || major < 3u) {
		wifi_log("[BALDUR-WIFI] RPMh init mismatch id=%#x magic=%#x\n", id, magic);
		pw_rpmh_state = -1;
		return ENODEV;
	}
	pw_rpmh_state = 1;
	return 0;
}

static int
pw_cmddb_find(const char *res, uint32_t *addr, uint32_t *aux, uint32_t *auxlen, unsigned *slave_out)
{
	uint32_t key[2] = {0, 0};
	for (unsigned i = 0; i < 8u && res[i]; i++) {
		key[i / 4u] |= (uint32_t)(uint8_t)res[i] << (8u * (i % 4u));
	}
	for (unsigned i = 0; i < 8u; i++) {
		uint32_t h = 8u + 16u * i;
		unsigned slave = pw_db16(h);
		if (!slave) {
			break;
		}
		uint32_t entries = 144u + pw_db16(h + 2u);
		uint32_t data = 144u + pw_db16(h + 4u);
		unsigned count = pw_db16(h + 6u);
		for (unsigned j = 0; j < count && entries + 24u * (j + 1u) <= PW_CMDDB_SIZE; j++) {
			uint32_t e = entries + 24u * j;
			if (pw_rd32(pw_db_va, e) == key[0] && pw_rd32(pw_db_va, e + 4u) == key[1]) {
				*addr = pw_rd32(pw_db_va, e + 16u);
				if (auxlen) *auxlen = pw_db16(e + 20u);
				if (aux) *aux = data + pw_db16(e + 22u);
				if (slave_out) *slave_out = slave;
				return 0;
			}
		}
	}
	return ENOENT;
}

static int
pw_rpmh_write1_locked(uint32_t addr, uint32_t data)
{
	int chosen = -1;
	for (unsigned t = 0; t < PW_ACTIVE_N && chosen < 0; t++) {
		uint32_t b = PW_TCS_OFF + t * PW_TCS_STRIDE;
		if (pw_rd32(pw_rsc_va, b + 0x28u) != 0u &&
		    pw_rd32(pw_rsc_va, b + 0x24u) == 0u &&
		    pw_rd32(pw_rsc_va, b + 0x2cu) == 0u &&
		    pw_rd32(pw_rsc_va, b + 0x20u) == 0u) {
			chosen = (int)t;
		}
	}
	if (chosen < 0) {
		return EBUSY;
	}
	uint32_t b = PW_TCS_OFF + (uint32_t)chosen * PW_TCS_STRIDE;
	uint32_t bit = 1u << (uint32_t)chosen;
	uint32_t irq_en = pw_rd32(pw_rsc_va, PW_TCS_OFF + 0u);
	pw_wr32(pw_rsc_va, PW_TCS_OFF + 0u, irq_en & ~bit);
	pw_wr32(pw_rsc_va, b + 0x34u, 8u | (1u << 8) | (1u << 16));
	pw_wr32(pw_rsc_va, b + 0x38u, addr);
	pw_wr32(pw_rsc_va, b + 0x3cu, data);
	pw_wr32(pw_rsc_va, b + 0x20u, 1u);
	pw_wr32(pw_rsc_va, b + 0x2cu, 1u);
	pw_wr32(pw_rsc_va, b + 0x24u, 0u);
	pw_wr32(pw_rsc_va, b + 0x24u, 1u << 16);
	pw_wr32(pw_rsc_va, b + 0x24u, (1u << 16) | (1u << 24));
	bool done = false;
	for (int us = 0; us < 100000 && !done; us++) {
		uint32_t cs = pw_rd32(pw_rsc_va, b + 0x40u);
		done = (cs & 0x10100u) == 0x10100u && pw_rd32(pw_rsc_va, b + 0x28u) != 0u;
		if (!done) {
			delay(1);
		}
	}
	pw_wr32(pw_rsc_va, b + 0x24u, 1u << 16);
	pw_wr32(pw_rsc_va, b + 0x24u, 0u);
	pw_wr32(pw_rsc_va, b + 0x2cu, 0u);
	pw_wr32(pw_rsc_va, b + 0x20u, 0u);
	pw_wr32(pw_rsc_va, PW_TCS_OFF + 8u, bit);
	pw_wr32(pw_rsc_va, PW_TCS_OFF + 0u, irq_en);
	return done ? 0 : ETIMEDOUT;
}

static int
pandora_rpmh_resource(const char *name, uint32_t off, uint32_t val)
{
	lck_mtx_lock(&wifi_rpmh_mtx);
	int err = pw_rpmh_init_locked();
	uint32_t addr = 0;
	unsigned slave = 0;
	if (!err) err = pw_cmddb_find(name, &addr, NULL, NULL, &slave);
	if (!err && slave != 4u) err = EINVAL;
	if (!err) err = pw_rpmh_write1_locked(addr + off, val);
	lck_mtx_unlock(&wifi_rpmh_mtx);
	if (err) {
		wifi_log("[BALDUR-WIFI] RPMh VRM %s+%#x=%u failed: %d\n", name, off, val, err);
	}
	return err;
}

static int
pandora_rpmh_arc(const char *name, uint32_t vlvl)
{
	lck_mtx_lock(&wifi_rpmh_mtx);
	int err = pw_rpmh_init_locked();
	uint32_t addr = 0, aux = 0, len = 0;
	unsigned slave = 0;
	if (!err) err = pw_cmddb_find(name, &addr, &aux, &len, &slave);
	if (!err && (slave != 3u || len < 2u)) err = EINVAL;
	if (!err) {
		uint32_t hlvl = 0, n = len / 2u;
		for (; hlvl < n; hlvl++) {
			if (pw_db16(aux + 2u * hlvl) >= vlvl) {
				break;
			}
		}
		if (hlvl == n) hlvl = n - 1u;
		err = pw_rpmh_write1_locked(addr, hlvl);
	}
	lck_mtx_unlock(&wifi_rpmh_mtx);
	if (err) {
		wifi_log("[BALDUR-WIFI] RPMh ARC %s=%u failed: %d\n", name, vlvl, err);
	}
	return err;
}

/* ---- Dual firmware reader: pre-cached NGPUADD2 (BaldurAddonFw) first, VFS fallback ---- */
static const char *
baldur_map_cached_fw_name(const char *name)
{
	if (!name) return NULL;
	if (strcmp(name, "peach/amss20.bin") == 0) return "amss.bin";
	if (strcmp(name, "peach/phy_ucode20.elf") == 0) return "m3.bin";
	if (strcmp(name, "peach/aux_ucode20.elf") == 0) return "aux_ucode.bin";
	if (strcmp(name, "peach/bdwlan.elf") == 0) return "bdwlan.elf";
	if (strcmp(name, "peach/regdb.bin") == 0) return "regdb.bin";
	if (strcmp(name, "peach/qdss_trace_config_v2.cfg") == 0) return "qdss.cfg";
	return NULL;
}

static int
pandora_firmware_pread(const char *name, uint64_t off, void *buf, size_t len, uint64_t *size_out)
{
	static const char *const roots[] = {
		"/private/var/ngpu/wcn7860",
		"/private/var/ngpu/firmware/wcn7860",
		"/private/var/nfw",
		"/System/Library/Firmware/WiFi",
	};
	if (!name || !name[0] || name[0] == '/' || strnstr(name, "..", 192) != NULL) {
		return EINVAL;
	}
	const char *cached_name = baldur_map_cached_fw_name(name);
	if (cached_name) {
		const uint8_t *blob = NULL;
		uint32_t blob_len = 0;
		if (baldur_addon_fw_get_cached(cached_name, &blob, &blob_len) == 0 && blob && blob_len) {
			if (size_out) *size_out = (uint64_t)blob_len;
			if (len > 0u) {
				if (!buf || off > blob_len || len > blob_len - off) return EINVAL;
				memcpy(buf, blob + off, len);
			}
			return 0;
		}
	}
	if (rootvnode == NULLVP) {
		return ENOENT;
	}
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp = NULLVP;
	int err = ENOENT;
	char path[256];
	for (unsigned i = 0; i < sizeof(roots) / sizeof(roots[0]); i++) {
		snprintf(path, sizeof(path), "%s/%s", roots[i], name);
		err = vnode_open(path, FREAD, 0, 0, &vp, ctx);
		if (err == 0 && vp != NULLVP) {
			break;
		}
		vp = NULLVP;
	}
	if (err || vp == NULLVP) {
		return err ? err : ENOENT;
	}
	struct vnode_attr va;
	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_data_size);
	err = vnode_getattr(vp, &va, ctx);
	uint64_t fsize = (!err && VATTR_IS_SUPPORTED(&va, va_data_size)) ? va.va_data_size : 0ULL;
	if (!err && size_out) {
		*size_out = fsize;
	}
	if (!err && len > 0u) {
		if (!buf || off > fsize || len > fsize - off || len > (size_t)INT32_MAX) {
			err = EINVAL;
		} else {
			int resid = 0;
			err = vn_rdwr(UIO_READ, vp, (caddr_t)buf, (int)len, (off_t)off,
			    UIO_SYSSPACE, IO_NOAUTH | IO_UNIT, vfs_context_ucred(ctx),
			    &resid, vfs_context_proc(ctx));
			if (!err && resid != 0) {
				err = EIO;
			}
		}
	}
	(void)vnode_close(vp, FREAD, ctx);
	return err;
}

static uint8_t *
pandora_fbdump_begin(uint32_t *cap)
{
	if (cap) *cap = 0;
	return NULL;
}

static void
pandora_fbdump_commit(uint32_t bytes)
{
	(void)bytes;
}

static void
pw_get_mac(unsigned char out[6])
{
	baldur_wifi_get_board_mac(out);
}

enum { W_GCC, W_PARF, W_PHY, W_SM, W_CRM, W_COMMON, W_CRMC, W_DBI,
       W_ATU, W_CFG, W_BAR, W_SMMU, W_EN, W_SW, W_PERST, W_SOL, W_NWIN };
struct wifi_window { uint64_t pa; size_t bytes; vm_offset_t va; };
static struct wifi_window wifi_windows[W_NWIN] = {
    {0x00100000, 0xb0000, 0}, {0x01c00000, 0x3000, 0},
    {0x01c06000, 0x2000, 0}, {0x01d07000, 0x7000, 0},
    {0x01d01000, 0x2000, 0}, {NEZHA_PCIE_CRM_COMMON_PA, NEZHA_PCIE_CRM_COMMON_BYTES, 0},
    {0x01d03800, 0x2000, 0}, {0x400000000, 0x10000, 0},
    {0x410000000, 0x1000, 0}, {0x400100000, 0x4000, 0},
    {0x40400000, 0x200000, 0}, {0x15000000, 0x100000, 0},
    {0x0f110000, 0x1000, 0}, {0x0f112000, 0x2000, 0},
    {0x0f166000, 0x3000, 0}, {0x0f1cc000, 0x2000, 0},
};
static int wifi_fault, wifi_wait;
static unsigned wifi_phase, wifi_bank, wifi_slot, wifi_msi_cap;
static const char *wifi_step = "init";
static uint64_t wifi_arena_pa, wifi_tables_pa;
static vm_offset_t wifi_arena, wifi_tables;
static ArmSmmu4KIo wifi_smmu_io;
static ArmSmmu4KConfig wifi_table_config;
static ArmSmmu4KResult wifi_table_result;
static ArmSmmu4KContextConfig wifi_context;
static ArmSmmu4KStreamState wifi_stream;
static ArmSmmu4KStreamResult wifi_stream_result;
static PeachMhiFirmware wifi_firmware;
static PeachMhiDma wifi_rddm;
static uint32_t wifi_rddm_session;
static PeachMhiHost wifi_host;
static PeachWlfw wifi_wlfw;
static PeachCe wifi_ce;
static PeachHtc wifi_htc;
static PeachHtt wifi_htt;
static PeachWmi wifi_wmi;
static PeachSrng wifi_srng[PeachSrngKinds];
static PeachHttRing wifi_rxmac[2];
static unsigned wifi_rxmac_count;
static PeachRx wifi_rx;
static PeachTx wifi_tx;
static PeachStation wifi_station;
static PeachRsn wifi_rsn;
static PeachNetRequest wifi_request;
static unsigned wifi_net_attached, wifi_net_state = PeachNetStarting;
static uint32_t wifi_target_window = 0xffffffffu;
static uint64_t wifi_context_offset, wifi_dma_next, wifi_check_at;
static uint32_t wifi_context_control;
static unsigned wifi_table_next, wifi_allocations;
#define WIFI_RECOVERIES 3u
#define WIFI_DMA_ALLOCATIONS ((PEACH_WLFW_SEGMENTS + PEACH_WMI_MEMORY_REQUESTS + 12) * (WIFI_RECOVERIES + 1))
static vm_offset_t wifi_owned_dma[WIFI_DMA_ALLOCATIONS];
#define WIFI_IOVA 0x20000000ull
#define WIFI_DMA_BYTES 0x920000u
#define WIFI_DMA_LIMIT 0x30000000ull
/* Peach firmware validates the DDR geometry through the IPA window's end,
 * as CNSS host_cap does on this phone. This publishes an address range;
 * allocations stay capped above and SMMU entries exist only for owned pages. */
#define WIFI_IOVA_LIMIT 0xb0010000ull
#define WIFI_TABLE_BYTES 0x90000u
#define WIFI_MSI_OFFSET 0x808000u
static uint64_t wifi_arena_iova = WIFI_IOVA;
static unsigned wifi_recoveries;
#define WIFI_TRY(expr) do { int err_ = (expr); if (err_) return err_; } while (0)
static int wifi_dma_health(void);

static void
wifi_sleep(void *unused, unsigned us)
{
    (void)unused;
    uint64_t deadline;
    clock_interval_to_deadline(us, NSEC_PER_USEC, &deadline);
    (void)assert_wait_deadline(&wifi_wait, THREAD_UNINT, deadline);
    thread_block(THREAD_CONTINUE_NULL);
}

static uint64_t
wifi_now(void *unused)
{
    (void)unused;
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000;
}

/* Use kernel_map rather than the small shared io_map submap. Merely mapping
 * an unpowered window performs no device access. Partial mappings are retained. */
static int
wifi_map(unsigned index)
{
    struct wifi_window *w = &wifi_windows[index];
    if (w->va) return 0;
    uintptr_t va = baldur_wifi_map_io(w->pa, w->bytes);
    if (!va) return ENOMEM;
    w->va = (vm_offset_t)va;
    return 0;
}

static int
wifi_access(unsigned window, size_t off, uint64_t *value, unsigned write, unsigned wide)
{
    struct wifi_window *w = &wifi_windows[window];
    size_t bytes = wide ? 8 : 4;
    if (wifi_fault) return EIO;
    if (!w->va || (off & (bytes - 1)) || off > w->bytes - bytes) return EINVAL;
    if (fuxi_gpu_access(w->va + off, value, write, wide)) {
        wifi_fault = 1;
        printf("[BALDUR-WIFI] MMIO fault in %s at %#llx (%s); stopping\n",
            wifi_step, w->pa + off, write ? "write" : "read");
        return EIO;
    }
    return 0;
}

static int wifi_rd(unsigned w, size_t o, uint32_t *v)
{
    uint64_t value = 0;
    int err = wifi_access(w, o, &value, 0, 0);
    *v = (uint32_t)value;
    return err;
}
static int wifi_wr(unsigned w, size_t o, uint32_t v)
{
    uint64_t value = v;
    return wifi_access(w, o, &value, 1, 0);
}
static int wifi_modify(unsigned w, size_t o, uint32_t clear, uint32_t set)
{
    uint32_t value;
    WIFI_TRY(wifi_rd(w, o, &value));
    return wifi_wr(w, o, (value & ~clear) | set);
}
static int wifi_poll(unsigned w, size_t o, uint32_t mask, uint32_t want, unsigned ms)
{
    uint64_t end = wifi_now(NULL) + ms * 1000ull;
    do {
        uint32_t value;
        if (w == W_BAR) WIFI_TRY(wifi_dma_health());
        WIFI_TRY(wifi_rd(w, o, &value));
        if (value != 0xffffffffu && (value & mask) == want) return 0;
        wifi_sleep(NULL, 1000);
    } while (wifi_now(NULL) < end);
    return ETIMEDOUT;
}

/* All pin settings below are from the captured pinctrl states. The pinctrl-
 * canoe source gives mux selector 1 for gpio18/19/103's requested functions. */
static int wifi_pin(unsigned w, size_t off, unsigned mux, unsigned pull,
                    unsigned drive, int output)
{
    if (output >= 0) WIFI_TRY(wifi_modify(w, off + 4, 2, output ? 2 : 0));
    return wifi_modify(w, off, 0x3ff, pull | mux << 2 | drive << 6 |
        (output >= 0 ? 1u << 9 : 0));
}

static int
wifi_power(void)
{
    /* CNSS vreg list order with this board's DT voltage/load overrides.
     * Mode is sent only when the provider defines it; 5 is PMIC7 LDO OPM.
     * wcal-pbs is a calibration trigger, not a rail in cnss_vreg_list. */
    static const struct { const char *name; uint16_t mv; uint8_t mode; } rails[] = {
        {"L3G_E0", 1200, 5}, {"L3K_E1", 1200, 7}, {"L2G_E0", 1800, 5},
        {"S2J_E1", 892, 0}, {"S8F_E0", 1876, 0}, {"S7F_E0", 1328, 7},
        {"S1J_E1", 892, 0},
    };
    wifi_step = "board power";
    WIFI_TRY(wifi_pin(W_PERST, 0, 0, 1, 0, 0));
    WIFI_TRY(wifi_pin(W_EN, 0, 0, 1, 0, 0));
    wifi_sleep(NULL, 5000);
    for (unsigned i = 0; i < sizeof(rails) / sizeof(rails[0]); i++) {
        WIFI_TRY(pandora_rpmh_resource(rails[i].name, 0, rails[i].mv));
        if (rails[i].mode) WIFI_TRY(pandora_rpmh_resource(rails[i].name, 8, rails[i].mode));
        WIFI_TRY(pandora_rpmh_resource(rails[i].name, 4, 1));
    }
    WIFI_TRY(pandora_rpmh_resource("C1A_E0", 4, 1));
    WIFI_TRY(wifi_modify(W_SW, 0, 0x3c, 1u << 2));
    WIFI_TRY(wifi_modify(W_SW, 0x1000, 0x3c, 1u << 2));
    WIFI_TRY(wifi_pin(W_SOL, 0, 0, 1, 1, 0));
    WIFI_TRY(wifi_pin(W_SOL, 0x1000, 0, 0, 0, -1));
    WIFI_TRY(wifi_pin(W_PERST, 0x1000, 1, 3, 0, -1));
    WIFI_TRY(wifi_pin(W_PERST, 0x2000, 0, 3, 0, -1));
    WIFI_TRY(wifi_pin(W_EN, 0, 0, 3, 7, 1));
    wifi_sleep(NULL, 1000);
    wifi_phase = 1;
    return 0;
}

static int
wifi_cesta(unsigned perf)
{
    uint32_t cfg, enabled, update, busy;
    wifi_step = "CESTA v3";
    WIFI_TRY(wifi_rd(W_COMMON, 0x0c, &enabled));
    WIFI_TRY(wifi_rd(W_COMMON, 4, &cfg));
    printf("[BALDUR-WIFI] CESTA enabled %#x config %#x\n", enabled, cfg);
    unsigned resources = (cfg >> 6) & 15, nodes = (cfg >> 26) & 31;
    unsigned states = cfg & 15, channels = (cfg >> 4) & 3;
    if (!enabled || enabled == 0xffffffffu || channels != 2 || states < 2 || states > 5 ||
        resources < 1 || resources > 2 || nodes > 16 || perf > 5 ||
        (nodes && 0xb0 + (nodes - 1) * 0x2c + 0x14 + states * 4 > 0x370)) return ENOTSUP;
    WIFI_TRY(wifi_rd(W_CRM, 0x374, &update));
    WIFI_TRY(wifi_rd(W_CRM, 0x370, &busy));
    if (update & ~3u || update == 3 || (busy & ~3u)) return EBUSY;
    unsigned old = update == 2 ? 1 : 0, target = update ? old ^ 1 : 0;
    /* Preserve every other resource and passthrough vote in HW DRV0. Only
     * RC0 PERF_OL state 0/1 belongs to this driver. Do not touch HW DRV1. */
    for (unsigned type = 0; type < 2; type++) {
        unsigned n = type ? nodes : resources, base = type ? 0xb0 : 0;
        for (unsigned r = 0; r < n; r++) for (unsigned s = 0; s < states; s++) {
            uint32_t value;
            size_t off = base + r * 0x2c + s * 4;
            WIFI_TRY(wifi_rd(W_CRM, off + old * 0x14, &value));
            if (!type && !r && s < 2) value = perf;
            WIFI_TRY(wifi_wr(W_CRM, off + target * 0x14, value));
        }
    }
    WIFI_TRY(wifi_wr(W_CRM, 0x374, 1u << target));
    WIFI_TRY(wifi_poll(W_CRM, 0x370, 1u << target, 1u << target, 10));
    return 0;
}

static int
wifi_pcie_resources(void)
{
    wifi_step = "PCIe state manager";
    WIFI_TRY(wifi_wr(W_SM, 0x1040, 0));
    WIFI_TRY(wifi_wr(W_SM, 0x1048, 0));
    for (unsigned i = 0; i < sizeof(wifi_sm_seq) / 4; i++)
        WIFI_TRY(wifi_wr(W_SM, 4 * i, wifi_sm_seq[i]));
    for (unsigned i = 0; i < sizeof(wifi_sm_branch) / 4; i++)
        WIFI_TRY(wifi_wr(W_SM, 0x1000 + 4 * i, wifi_sm_branch[i]));
    WIFI_TRY(wifi_modify(W_SM, 0x1090, 0, 1));
    /* GCC's captured mx provider has init-voltage-level=384. */
    WIFI_TRY(pandora_rpmh_arc("lmx.lvl", 384));
    wifi_step = "PCIe PHY GDSC";
    WIFI_TRY(wifi_modify(W_GCC, 0x6c000, 0xfff002, 0x222000));
    WIFI_TRY(wifi_modify(W_GCC, 0x5214c, 4, 0));
    WIFI_TRY(wifi_poll(W_GCC, 0x6c004, 1u << 16, 1u << 16, 10));
    WIFI_TRY(wifi_modify(W_GCC, 0x6c000, 0, 1u << 11));
    WIFI_TRY(wifi_cesta(4)); /* DT target Gen3 -> performance level 4. */
    wifi_phase = 2;
    return 0;
}

static int
wifi_atu(unsigned region, uint32_t type, uint64_t base, uint64_t end, uint64_t target)
{
    unsigned off = region * 0x200;
    WIFI_TRY(wifi_wr(W_ATU, off, type));
    WIFI_TRY(wifi_wr(W_ATU, off + 8, (uint32_t)base));
    WIFI_TRY(wifi_wr(W_ATU, off + 12, (uint32_t)(base >> 32)));
    WIFI_TRY(wifi_wr(W_ATU, off + 16, (uint32_t)end));
    WIFI_TRY(wifi_wr(W_ATU, off + 20, (uint32_t)target));
    WIFI_TRY(wifi_wr(W_ATU, off + 24, (uint32_t)(target >> 32)));
    WIFI_TRY(wifi_wr(W_ATU, off + 4, 1u << 31));
    return wifi_poll(W_ATU, off + 4, 1u << 31, 1u << 31, 10);
}

/* The controller's hardware BDF-to-SID table uses the PCIe CRC8 hash. This
 * computes that required register index, not a file-integrity check. */
static unsigned wifi_sid_hash(unsigned bdf)
{
    unsigned crc = 0;
    for (int shift = 8; shift >= 0; shift -= 8) {
        crc ^= (bdf >> shift) & 255;
        for (unsigned i = 0; i < 8; i++) crc = (crc << 1) ^ ((crc & 128) ? 7 : 0);
        crc &= 255;
    }
    return crc;
}

static int
wifi_core_preset(uint32_t capability)
{
    /* Extended capability offsets vary with Synopsys IP revision. */
    unsigned offset = 0x100, gen = capability & 15, lanes = (capability >> 4) & 63;
    WIFI_TRY(wifi_modify(W_DBI, 0x8bc, 0, 1));
    for (unsigned visited = 0; offset && visited < 64; visited++) {
        uint32_t header;
        if ((offset & 3) || offset < 0x100 || offset > 0xfc0) return EINVAL;
        WIFI_TRY(wifi_rd(W_DBI, offset, &header));
        if (!header || header == 0xffffffffu) break;
        unsigned id = header & 65535;
        if ((id == 0x19 && gen >= 3) || (id == 0x26 && gen >= 4)) {
            unsigned first = id == 0x19 ? 12 : 32, step = id == 0x19 ? 2 : 4;
            for (unsigned i = 0; i < lanes; i += step)
                WIFI_TRY(wifi_wr(W_DBI, offset + first + i / step * 4, 0x55555555));
        }
        unsigned next = header >> 20;
        if (next && next <= offset) return EINVAL;
        offset = next;
    }
    return wifi_modify(W_DBI, 0x8bc, 1, 0);
}

/* Polling must suppress interrupts at the endpoint, not just at PARF.
 * Never enable bus mastering before every discovered MSI/MSI-X is disabled
 * and legacy INTx is masked. Capability offsets come from this endpoint. */
static int
wifi_mask_interrupts(void)
{
    uint32_t value, next;
    WIFI_TRY(wifi_rd(W_CFG, 4, &value));
    WIFI_TRY(wifi_wr(W_CFG, 4, (value & 0xfffbu) | 0x400));
    /* A checked endpoint reset invalidates the previous enumeration. Keep
     * duplicate MSI detection local to this walk, including calibration restart. */
    wifi_msi_cap = 0;
    if (value & 0x100000) {
        WIFI_TRY(wifi_rd(W_CFG, 0x34, &next));
        next &= 255;
        uint64_t visited = 0;
        for (unsigned n = 0; next && n < 48; n++) {
            if ((next & 3) || next < 0x40 || next > 0xfc || visited & 1ull << (next / 4))
                return EINVAL;
            visited |= 1ull << (next / 4);
            WIFI_TRY(wifi_rd(W_CFG, next, &value));
            uint32_t masked = value;
            if ((value & 255) == 5) {
                if (wifi_msi_cap) return EINVAL;
                wifi_msi_cap = next;
                masked &= ~(1u << 16);
            }
            if ((value & 255) == 0x11) masked = (masked & ~(1u << 31)) | 1u << 30;
            if (masked != value) {
                WIFI_TRY(wifi_wr(W_CFG, next, masked));
                uint32_t check;
                WIFI_TRY(wifi_rd(W_CFG, next, &check));
                if (check != masked) return EIO;
            }
            next = (value >> 8) & 255;
        }
        if (next) return EINVAL;
    }
    WIFI_TRY(wifi_rd(W_CFG, 4, &value));
    return (value & 0x404) == 0x400 ? 0 : EIO;
}

static int
wifi_pcie_link(void)
{
    uint32_t value;
    wifi_step = "PCIe core reset";
    WIFI_TRY(wifi_modify(W_GCC, 0x6b000, 0, 1));
    WIFI_TRY(wifi_modify(W_GCC, 0x6c01c, 0, 1));
    wifi_sleep(NULL, 1000);
    WIFI_TRY(wifi_modify(W_GCC, 0x6c01c, 1, 0));
    WIFI_TRY(wifi_modify(W_GCC, 0x6b000, 1, 0));
    wifi_sleep(NULL, 1000);
    wifi_step = "PCIe PARF";
    WIFI_TRY(wifi_wr(W_PARF, 0x1000, 4));
    WIFI_TRY(wifi_modify(W_PARF, 0x40, 1, 0));
    WIFI_TRY(wifi_wr(W_PARF, 0, 0x365e));
    WIFI_TRY(wifi_modify(W_PARF, 0x174, 0, 1u << 4));
    WIFI_TRY(wifi_wr(W_PARF, 0x22c, 0)); /* Ring polling; no unhandled IRQs. */
    WIFI_TRY(wifi_wr(W_PARF, 0x508, 0));
    WIFI_TRY(wifi_wr(W_PARF, 0x350, 0));
    WIFI_TRY(wifi_wr(W_PARF, 0x354, 4));
    WIFI_TRY(wifi_wr(W_PARF, 0x634, 0x10000000));
    WIFI_TRY(wifi_wr(W_PARF, 0x638, 4));
    WIFI_TRY(wifi_wr(W_PARF, 0x358, 0));
    WIFI_TRY(wifi_wr(W_PARF, 0x35c, 0x80000000));
    WIFI_TRY(wifi_modify(W_PARF, 0x1a8, 1u << 31, 0));
    WIFI_TRY(wifi_modify(W_PARF, 0x1a4, 1, 0));
    WIFI_TRY(wifi_modify(W_PARF, 0x4a0, 1, 0));
    wifi_step = "PCIe PHY sequence";
    WIFI_TRY(wifi_wr(W_PHY, 0x440, 3));
    for (unsigned i = 0; i < sizeof(wifi_phy_seq) / sizeof(wifi_phy_seq[0]); i++) {
        WIFI_TRY(wifi_wr(W_PHY, wifi_phy_seq[i][0], wifi_phy_seq[i][1]));
        if (wifi_phy_seq[i][2]) wifi_sleep(NULL, wifi_phy_seq[i][2]);
    }
    wifi_sleep(NULL, 1000);
    WIFI_TRY(wifi_poll(W_PHY, 0x414, 1u << 7, 0, 100));
    wifi_sleep(NULL, 10000); /* DT qcom,ep-latency=10 ms. */
    WIFI_TRY(wifi_modify(W_DBI, 0x714, 0, 1u << 5));
    WIFI_TRY(wifi_modify(W_DBI, 0x80c, 0x1f00, 1u << 8));
    WIFI_TRY(wifi_rd(W_DBI, 0x7c, &value));
    for (unsigned gen = 3; gen <= (value & 15) && gen <= 4; gen++) {
        WIFI_TRY(wifi_modify(W_DBI, 0x890, 3u << 24, (gen - 3) << 24));
        WIFI_TRY(wifi_modify(W_DBI, 0x8a8, 0xffff00, 0));
        WIFI_TRY(wifi_modify(W_DBI, 0x890, 1, 0));
        WIFI_TRY(wifi_modify(W_DBI, 0x8ac, 31, 0));
    }
    WIFI_TRY(wifi_core_preset(value));
    WIFI_TRY(wifi_modify(W_DBI, 0x9c, 15, 3));
    WIFI_TRY(wifi_rd(W_DBI, 0x78, &value));
    WIFI_TRY(wifi_wr(W_DBI, 0x78, (value & 0x8fff) | 0x5000));
    WIFI_TRY(wifi_modify(W_PARF, 0x2c4, 1, 0));
    WIFI_TRY(wifi_pin(W_PERST, 0, 0, 1, 0, 1));
    wifi_sleep(NULL, 1000);
    wifi_step = "PCIe link training";
    WIFI_TRY(wifi_modify(W_PARF, 0x1b0, 0, 1u << 8));
    WIFI_TRY(wifi_poll(W_DBI, 0xf28, 0x400, 0x400, 100));
    WIFI_TRY(wifi_poll(W_DBI, 0x80, 1u << 29, 1u << 29, 100));
    WIFI_TRY(wifi_rd(W_DBI, 0x80, &value));
    printf("[BALDUR-WIFI] PCIe Gen%u x%u\n", (value >> 16) & 15, (value >> 20) & 63);
    WIFI_TRY(wifi_modify(W_DBI, 0x80, 0xffff0003u, 0)); /* No ASPM until MHI PM exists. */
    WIFI_TRY(wifi_wr(W_DBI, 0xb40, 20));
    WIFI_TRY(wifi_modify(W_PARF, 0x2c48, 0, 9));
    for (unsigned i = 0; i < 256; i++) WIFI_TRY(wifi_wr(W_PARF, 0x2000 + 4 * i, 0));
    WIFI_TRY(wifi_wr(W_PARF, 0x2000 + 4 * wifi_sid_hash(0x100), 0x01000100));
    WIFI_TRY(wifi_modify(W_PARF, 0x2c00, 1, 0));
    /* CFG0 only bus 1. Region 2 maps the captured 32-bit MEM range. */
    WIFI_TRY(wifi_atu(0, 4, 0x400100000, 0x40010ffff, 0x01000000));
    WIFI_TRY(wifi_atu(2, 0, 0x40300000, 0x43ffffff, 0x40300000));
    wifi_step = "Peach endpoint";
    WIFI_TRY(wifi_rd(W_CFG, 0, &value));
    if (value != 0x110e17cb) return ENODEV;
    WIFI_TRY(wifi_mask_interrupts());
    WIFI_TRY(wifi_rd(W_CFG, 4, &value));
    WIFI_TRY(wifi_wr(W_CFG, 4, value & 0xfff8));
    uint32_t bar, size;
    WIFI_TRY(wifi_rd(W_CFG, 0x10, &bar));
    if ((bar & 7) != 4) return ENOTSUP;
    WIFI_TRY(wifi_wr(W_CFG, 0x10, 0xffffffffu));
    WIFI_TRY(wifi_rd(W_CFG, 0x10, &size));
    WIFI_TRY(wifi_wr(W_CFG, 0x10, bar));
    if ((size & ~15u) != 0xffe00000u) return ENOTSUP;
    WIFI_TRY(wifi_wr(W_CFG, 0x10, 0x40400000 | (bar & 15)));
    WIFI_TRY(wifi_wr(W_CFG, 0x14, 0));
    WIFI_TRY(wifi_rd(W_CFG, 0x18, &bar));
    if (bar & 1) return ENOTSUP;
    WIFI_TRY(wifi_wr(W_CFG, 0x18, 0x40300000 | (bar & 15)));
    if ((bar & 6) == 4) WIFI_TRY(wifi_wr(W_CFG, 0x1c, 0));
    WIFI_TRY(wifi_wr(W_DBI, 0x18, 0x00010100));
    WIFI_TRY(wifi_wr(W_DBI, 0x20, 0x43f04030));
    WIFI_TRY(wifi_wr(W_DBI, 0x24, 0x0000fff0));
    WIFI_TRY(wifi_rd(W_DBI, 4, &value));
    WIFI_TRY(wifi_wr(W_DBI, 4, (value & 0xffff) | 6));
    WIFI_TRY(wifi_rd(W_CFG, 4, &value));
    WIFI_TRY(wifi_wr(W_CFG, 4, (value & 0xfffb) | 2));
    wifi_phase = 3;
    return 0;
}

static int wifi_smmu_read32(void *c, size_t o, uint32_t *v)
{ (void)c; return wifi_rd(W_SMMU, o, v); }
static int wifi_smmu_write32(void *c, size_t o, uint32_t v)
{ (void)c; return wifi_wr(W_SMMU, o, v); }
static int wifi_smmu_read64(void *c, size_t o, uint64_t *v)
{ (void)c; return wifi_access(W_SMMU, o, v, 0, 1); }
static int wifi_smmu_write64(void *c, size_t o, uint64_t v)
{ (void)c; return wifi_access(W_SMMU, o, &v, 1, 1); }
static int wifi_smmu_barrier(void *c)
{ (void)c; __asm__ volatile("dsb sy" ::: "memory"); return wifi_fault ? EIO : 0; }

static vm_offset_t wifi_contig_ex(size_t bytes, uint64_t *pa, int wc)
{
    return (vm_offset_t)baldur_wifi_alloc_dma(bytes, pa, wc);
}

static int
wifi_dma_locked(void)
{
    uint32_t id0, id1, id2;
    WIFI_TRY(wifi_rd(W_SMMU, 0x20, &id0));
    WIFI_TRY(wifi_rd(W_SMMU, 0x24, &id1));
    WIFI_TRY(wifi_rd(W_SMMU, 0x28, &id2));
    unsigned slots = id0 & 255, banks = id1 & 255, s2banks = (id1 >> 16) & 255;
    uint64_t page = id1 & (1u << 31) ? 0x10000 : 0x1000;
    uint64_t cbbase = page << (((id1 >> 28) & 7) + 1);
    if (!(id0 & 1u << 27) || !slots || !banks || banks > 128 || s2banks >= banks ||
        cbbase + banks * page > wifi_windows[W_SMMU].bytes || id0 & 1u << 8) return ENOTSUP;
    bool used[128] = {false}, asid_used[256] = {false};
    wifi_slot = ~0u;
    for (unsigned s = 0; s < slots; s++) {
        uint32_t smr, route;
        WIFI_TRY(wifi_rd(W_SMMU, 0x800 + s * 4, &smr));
        WIFI_TRY(wifi_rd(W_SMMU, 0xc00 + s * 4, &route));
        if (!(smr & 1u << 31)) { if (wifi_slot == ~0u) wifi_slot = s; continue; }
        if (((0x1401u ^ smr) & ~(smr >> 16) & 0x7fff) == 0) return EBUSY;
        if (((route >> 16) & 3) == 0 && (route & 255) < banks) used[route & 255] = true;
    }
    /* Only inspect NS banks referenced by valid S2CRs (avoid QHEE/TZ low banks on Pudding). */
    for (unsigned b = s2banks; b < banks; b++) {
        if (!used[b]) continue;
        uint32_t ctl;
        WIFI_TRY(wifi_rd(W_SMMU, cbbase + b * page, &ctl));
        if (ctl & 1) {
            uint64_t ttbr;
            WIFI_TRY(wifi_access(W_SMMU, cbbase + b * page + 0x20, &ttbr, 0, 1));
            if ((ttbr >> 48) < 256) asid_used[ttbr >> 48] = true;
        }
    }
    /* Scan downward from banks-2 (leaving top bank for UFS and bank 0 for GPI; USB uses bank 79). */
    wifi_bank = ~0u;
    if (banks > s2banks + 1u) {
        for (unsigned b = banks - 1u; b-- > s2banks;) {
            if (b == 0u || used[b]) continue;
            uint32_t ctl;
            WIFI_TRY(wifi_rd(W_SMMU, cbbase + b * page, &ctl));
            if (!(ctl & 1)) { wifi_bank = b; break; }
        }
    }
    unsigned asid = 1;
    while (asid < 256 && asid_used[asid]) asid++;
    if (wifi_slot == ~0u || wifi_bank == ~0u || asid == 256) return EBUSY;
    wifi_smmu_io = (ArmSmmu4KIo){NULL, wifi_windows[W_SMMU].bytes,
        wifi_smmu_read32, wifi_smmu_read64, wifi_smmu_write32, wifi_smmu_write64, wifi_smmu_barrier};
    /* The endpoint is still in PBL with PCI_COMMAND_MASTER clear. Only a free
     * exact stream slot and a disabled unreferenced stage-1 bank are claimed. */
    WIFI_TRY(wifi_wr(W_SMMU, 0xc00 + wifi_slot * 4, 2u << 16));
    ArmSmmu4KStream route = {wifi_slot, 0x1401};
    if (ArmSmmu4KCheckFaultedStreams(&wifi_smmu_io, &route, 1, wifi_bank,
        &wifi_stream_result) != ArmSmmu4KSuccess) return EBUSY;
    wifi_arena = wifi_contig_ex(WIFI_DMA_BYTES, &wifi_arena_pa, 1);
    wifi_tables = wifi_contig_ex(WIFI_TABLE_BYTES, &wifi_tables_pa, 0);
    if (!wifi_arena || !wifi_tables) return ENOMEM;
    static const uint8_t widths[] = {32, 36, 40, 42, 44, 48};
    unsigned encoding = (id2 >> 4) & 15;
    if (encoding >= sizeof(widths) || (wifi_arena_pa + WIFI_DMA_BYTES) >> widths[encoding] ||
        (wifi_tables_pa + WIFI_TABLE_BYTES) >> widths[encoding]) return ENOTSUP;
    wifi_table_config = (ArmSmmu4KConfig){32, widths[encoding], wifi_tables_pa,
        (WIFI_DMA_LIMIT - WIFI_IOVA) / 0x1000};
    ArmSmmu4KRange range = {WIFI_IOVA, wifi_arena_pa, WIFI_DMA_BYTES,
        ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2};
    if (ArmSmmu4KBuild(&wifi_table_config, &range, 1, (uint64_t *)wifi_tables,
        WIFI_TABLE_BYTES / 0x1000, &wifi_table_result) != ArmSmmu4KSuccess) return ENOTSUP;
    baldur_wifi_clean_dcache((uintptr_t)wifi_tables, WIFI_TABLE_BYTES);
    wifi_context = (ArmSmmu4KContextConfig){&wifi_table_config, NULL, &wifi_table_result,
        NULL, id0, id2, asid, 0, 0, 0};
    /* No qcom,actlr entry in the captured apps SMMU DT matches SID 0x1401. */
    WIFI_TRY(wifi_wr(W_SMMU, cbbase + wifi_bank * page + 4, 0));
    uint32_t actlr;
    WIFI_TRY(wifi_rd(W_SMMU, cbbase + wifi_bank * page + 4, &actlr));
    if (actlr) return EIO;
    ArmSmmu4KProgramResult result;
    if (ArmSmmu4KProgramDisabledContext(&wifi_smmu_io, wifi_bank, &wifi_context,
        1000, &result) != ArmSmmu4KSuccess) return EIO;
    if (ArmSmmu4KAttachStreams(&wifi_smmu_io, &wifi_stream, &route, 1, wifi_bank,
        &wifi_context, &wifi_stream_result) != ArmSmmu4KSuccess) return EIO;
    wifi_context_offset = cbbase + wifi_bank * page;
    /* The common programming/attachment helpers run while bus mastering is
     * off. From here the owned bank uses bounded FSR polling, with CFIE clear;
     * do not send faults to an IRQ for which this port has no dispatcher. */
    WIFI_TRY(wifi_rd(W_SMMU, wifi_context_offset, &wifi_context_control));
    wifi_context_control &= ~(1u << 6);
    WIFI_TRY(wifi_wr(W_SMMU, wifi_context_offset, wifi_context_control));
    uint32_t control;
    WIFI_TRY(wifi_rd(W_SMMU, wifi_context_offset, &control));
    if (control != wifi_context_control) return EIO;
    wifi_table_next = (unsigned)wifi_table_result.table_pages;
    wifi_dma_next = WIFI_IOVA + WIFI_DMA_BYTES;
    printf("[BALDUR-WIFI] SID 0x1401 -> bank %u slot %u ASID %u, IOVA %#llx/%#x\n",
        wifi_bank, wifi_slot, asid, WIFI_IOVA, WIFI_DMA_BYTES);
    wifi_phase = 4;
    return 0;
}

static int
wifi_dma_health(void)
{
    if (!wifi_context_offset) return 0;
    uint64_t now = wifi_now(NULL);
    if (now < wifi_check_at) return wifi_fault ? EIO : 0;
    wifi_check_at = now + 1000;
    uint32_t fsr, control, smr, s2cr;
    WIFI_TRY(wifi_rd(W_SMMU, wifi_context_offset + 0x58, &fsr));
    WIFI_TRY(wifi_rd(W_SMMU, wifi_context_offset, &control));
    WIFI_TRY(wifi_rd(W_SMMU, 0x800 + wifi_slot * 4, &smr));
    WIFI_TRY(wifi_rd(W_SMMU, 0xc00 + wifi_slot * 4, &s2cr));
    if ((fsr & 0xc00001feu) || control != wifi_context_control ||
        smr != 0x80001401u || s2cr != wifi_bank) {
        uint64_t far = 0;
        if (fsr & 0xc00001feu) (void)wifi_access(W_SMMU, wifi_context_offset + 0x60, &far, 0, 1);
        printf("[BALDUR-WIFI] own DMA fault/change FSR=%#x FAR=%#llx SCTLR=%#x SMR=%#x S2CR=%#x\n",
            fsr, far, control, smr, s2cr);
        wifi_fault = 1;
        return EIO;
    }
    return 0;
}

/* Append only previously invalid LPAE entries in our owned domain. IOVAs are
 * monotonic; no reuse, unmap, replacement or device-visible address is returned
 * on failure. Initial tables and every partially mapped allocation are kept.
 * As arm-smmu/io-pgtable-arm, new valid mappings need table clean + publication,
 * not invalidation of other contexts or the shared global SMMU. */
static int
wifi_allocate_dma(void *unused, size_t bytes, PeachMhiDma *out)
{
    (void)unused;
    size_t rounded = (bytes + 4095u) & ~(size_t)4095u;
    if (!out || !bytes || rounded < bytes || wifi_allocations >= WIFI_DMA_ALLOCATIONS ||
        wifi_dma_next >= WIFI_DMA_LIMIT || rounded > WIFI_DMA_LIMIT - wifi_dma_next) return ENOMEM;
    /* Match coherent IOVA allocation alignment. Q6 maps the firmware DDR
     * with large TLB pages; a merely 4K-aligned base exhausts that mapping. */
    uint64_t alignment = 4096u;
    while (alignment < rounded) alignment <<= 1;
    uint64_t iova = (wifi_dma_next + alignment - 1) & ~(alignment - 1);
    if (iova >= WIFI_DMA_LIMIT || rounded > WIFI_DMA_LIMIT - iova) return ENOMEM;
    uint64_t base_pa = 0;
    vm_offset_t va = wifi_contig_ex(rounded, &base_pa, 1);
    if (!va || !base_pa) return ENOMEM;
    wifi_owned_dma[wifi_allocations++] = va;
    pandora_apps_smmu_lock();
    int err = wifi_dma_health();
    for (size_t off = 0; !err && off < rounded; off += 0x1000) {
        uint64_t address = iova + off;
        uint64_t pa = base_pa + off;
        if (!pa || (pa & 0xfff) || pa >> wifi_table_config.output_bits) { err = EIO; break; }
        uint64_t *table = (uint64_t *)wifi_tables;
        for (unsigned level = wifi_table_result.start_level; level < 3; level++) {
            unsigned shift = 39 - 9 * level;
            unsigned width = level == wifi_table_result.start_level ? 32 - shift : 9;
            uint64_t *entry = &table[(address >> shift) & ((1u << width) - 1)];
            if (!*entry) {
                if (wifi_table_next >= WIFI_TABLE_BYTES / 0x1000) { err = ENOMEM; break; }
                *entry = (wifi_tables_pa + 0x1000ull * wifi_table_next++) | 3;
            }
            uint64_t page = *entry & 0xfffffffff000ull;
            if ((*entry & 3) != 3 || page < wifi_tables_pa || page - wifi_tables_pa >= WIFI_TABLE_BYTES) {
                err = EIO; break;
            }
            table = (uint64_t *)(wifi_tables + page - wifi_tables_pa);
        }
        if (err) break;
        uint64_t *leaf = &table[(address >> 12) & 511];
        if (*leaf) { err = EBUSY; break; }
        *leaf = pa | (3ull << 53) | 1u << 11 | 1u << 10 | 2u << 8 | 1u << 6 | 3;
    }
    baldur_wifi_clean_dcache((uintptr_t)wifi_tables, WIFI_TABLE_BYTES);
    __asm__ volatile("dsb sy" ::: "memory");
    if (!err) {
        *out = (PeachMhiDma){(void *)va, iova, bytes};
        wifi_dma_next = iova + rounded;
    }
    pandora_apps_smmu_unlock();
    return err;
}

static int wifi_dma(void)
{
    wifi_step = "isolated WLAN DMA";
    pandora_apps_smmu_lock();
    int err = wifi_dma_locked();
    pandora_apps_smmu_unlock();
    return err;
}

static PeachMhiDma wifi_dma_part(size_t offset, size_t bytes)
{
    return (PeachMhiDma){(void *)(wifi_arena + offset), wifi_arena_iova + offset, bytes};
}
static int wifi_firmware_read(void *c, uint64_t o, void *p, size_t n)
{ (void)c; return pandora_firmware_pread("peach/amss20.bin", o, p, n, NULL); }
static int wifi_bar_read(void *c, uint32_t o, uint32_t *v)
{ (void)c; WIFI_TRY(wifi_dma_health()); return wifi_rd(W_BAR, o, v); }
static int wifi_bar_write(void *c, uint32_t o, uint32_t v)
{ (void)c; WIFI_TRY(wifi_dma_health()); return wifi_wr(W_BAR, o, v); }
static void wifi_dma_sync(void *c, const PeachMhiDma *dma, size_t bytes)
{
    (void)c;
    (void)dma; (void)bytes; /* Shared DMA has only normal-NC CPU mappings. */
    __asm__ volatile("dsb sy" ::: "memory");
}
static PeachMhiIo wifi_mhi_io = {NULL, wifi_bar_read, wifi_bar_write, wifi_dma_sync,
    wifi_now, wifi_sleep, 0x200000, WIFI_IOVA, WIFI_DMA_LIMIT - WIFI_IOVA};
static void wifi_barrier(void *c)
{ (void)c; __asm__ volatile("dsb sy" ::: "memory"); }

/* MHI firmware still sends MSI when the host consumes rings by polling.
 * Keep INTx/MSI-X disabled; route MSI writes into an owned normal-NC word,
 * as an IOMMU-mapped MSI message, without targeting an unregistered GIC IRQ. */
static int wifi_enable_poll_msi(void)
{
    uint32_t cap, data, check;
    if (!wifi_msi_cap || !wifi_arena) return ENOTSUP;
    WIFI_TRY(wifi_rd(W_CFG, wifi_msi_cap, &cap));
    if ((cap & 255) != 5 || (cap & 1u << 16) || ((cap >> 17) & 7) != 5) return ENOTSUP;
    unsigned wide = !!(cap & 1u << 23), mask = !!(cap & 1u << 24);
    unsigned data_off = wifi_msi_cap + (wide ? 12 : 8);
    unsigned mask_off = wifi_msi_cap + (wide ? 16 : 12);
    uint32_t address = (uint32_t)(wifi_arena_iova + WIFI_MSI_OFFSET);
    *(volatile uint32_t *)(wifi_arena + WIFI_MSI_OFFSET) = 0;
    wifi_barrier(NULL);
    if (mask) WIFI_TRY(wifi_wr(W_CFG, mask_off, 0xffffffffu));
    WIFI_TRY(wifi_wr(W_CFG, wifi_msi_cap + 4, address));
    if (wide) WIFI_TRY(wifi_wr(W_CFG, wifi_msi_cap + 8, 0));
    WIFI_TRY(wifi_rd(W_CFG, data_off, &data));
    WIFI_TRY(wifi_wr(W_CFG, data_off, data & 0xffff0000u));
    cap = (cap & ~(7u << 20 | 1u << 26)) | 5u << 20 | 1u << 16;
    WIFI_TRY(wifi_wr(W_CFG, wifi_msi_cap, cap));
    WIFI_TRY(wifi_rd(W_CFG, wifi_msi_cap, &check));
    if (check != cap) return EIO;
    WIFI_TRY(wifi_rd(W_CFG, wifi_msi_cap + 4, &check));
    if (check != address) return EIO;
    if (mask) {
        WIFI_TRY(wifi_wr(W_CFG, mask_off, 0));
        WIFI_TRY(wifi_rd(W_CFG, mask_off, &check));
        if (check) return EIO;
    }
    printf("[BALDUR-WIFI] MSI 32 vectors -> owned IOVA %#x (polled)\n", address);
    return 0;
}

static int wifi_wlfw_file(void *c, const char *name, uint64_t o, void *p, size_t n, uint64_t *size)
{ (void)c; return pandora_firmware_pread(name, o, p, n, size); }
static void wifi_wlfw_log(void *c, const char *s, uint32_t a, uint32_t b)
{ (void)c; printf("[BALDUR-WIFI] %s %#x %#x\n", s, a, b); }
static const PeachWlfwOps wifi_wlfw_ops = {NULL, wifi_allocate_dma, wifi_wlfw_file,
    wifi_wlfw_log, WIFI_IOVA, WIFI_IOVA_LIMIT - WIFI_IOVA};

/* Peach cnss2/pci.c: target register window through BAR0+0x80000, selected
 * by BAR0+0x3278. One worker owns this selector; MHI uses only low BAR offsets. */
static int wifi_target_offset(uint32_t target, uint32_t *bar)
{
    if ((target & 3) || target >= 0x2000000) return EINVAL;
    WIFI_TRY(wifi_dma_health());
    if (target < 0x80000) { *bar = target; return 0; }
    uint32_t window = 0x40000000u | ((target >> 19) & 0x3f);
    if (window != wifi_target_window) {
        uint32_t check;
        WIFI_TRY(wifi_wr(W_BAR, 0x3278, window));
        WIFI_TRY(wifi_rd(W_BAR, 0x3278, &check));
        if (check != window) {
            printf("[BALDUR-WIFI] target window wanted %#x read %#x\n", window, check);
            return EIO;
        }
        wifi_target_window = window;
    }
    *bar = 0x80000 + (target & 0x7ffff);
    return 0;
}
static int wifi_target_read(void *c, uint32_t target, uint32_t *value)
{
    (void)c;
    uint32_t bar;
    WIFI_TRY(wifi_target_offset(target, &bar));
    return wifi_rd(W_BAR, bar, value);
}
static int wifi_target_write(void *c, uint32_t target, uint32_t value)
{
    (void)c;
    uint32_t bar;
    WIFI_TRY(wifi_target_offset(target, &bar));
    WIFI_TRY(wifi_wr(W_BAR, bar, value));
    wifi_barrier(NULL);
    return 0;
}
static int wifi_peer_metadata_diagnostic(void)
{
    int enabled = 0;
    (void)PE_parse_boot_argn("nezha_wifi_fw_diag", &enabled, sizeof(enabled));
    if (enabled == 2) {
        /* Stock mhi.ko:mhi_force_rddm_mode writes MHICTRL[15:8]=0xff,
         * then waits for EE=3. Capture the already armed dump after INIT;
         * no further CE/datapath accesses may run after this transition. */
        if (!wifi_rddm.bytes || !wifi_rddm_session) return EINVAL;
        uint32_t control;
        wifi_step = "V1A controlled firmware snapshot after READY";
        printf("[BALDUR-WIFI] V1A snapshot requested after READY; firmware stop is intentional\n");
        WIFI_TRY(wifi_rd(W_BAR, 0x38, &control));
        WIFI_TRY(wifi_wr(W_BAR, 0x38, (control & ~0xff00u) | 0xff00u));
        WIFI_TRY(wifi_poll(W_BAR, wifi_firmware.bhi + 0x28, 0xffffffffu, 3, 10000));
        return ECANCELED; /* existing failure path saves RDDM, then asserts PERST */
    }
    if (enabled != 1) return 0;
    /* Fixed to the collected Nezha amss20 image. A PCIe read of this SRAM
     * returned all ones followed by memss_security: never repeat that probe.
     * Ask the running firmware instead, after WMI READY. Stock ath_procfs.c
     * splits legacy addresses into an 8-bit memory type and 24-bit offset. */
    uint32_t getter = 0;
    const uint32_t address = 0x015598b4;
    int err = peach_wlfw_read_word(&wifi_wlfw, address & 0xffffff, address >> 24, &getter);
    if (err) {
        printf("[BALDUR-WIFI] V1A QMI readback unavailable %d result/error %u/%u; proof pending\n",
            err, wifi_wlfw.result, wifi_wlfw.remote_error);
        return wifi_fault || wifi_host.poisoned || wifi_wlfw.error ? err : 0;
    }
    printf("[BALDUR-WIFI] V1A QMI readback [0x015598b4]=%#x selected %u expected 0x01e2be08 match %u\n",
        getter, wifi_wmi.peer_metadata_version,
        wifi_wmi.peer_metadata_version == 2 && getter == 0x01e2be08);
    return 0;
}
static int wifi_packet_receive(void *c, const void *packet, size_t bytes, const PeachRxInfo *info)
{
    (void)c;
    if (wifi_station.security == PeachStationWpa2Psk) {
        if (peach_rsn_receive(&wifi_rsn, packet, bytes, info)) peach_net_receive(packet, bytes);
    } else if (wifi_station.phase == PeachStationOpenAssociated && wifi_tx.authorized &&
               !info->encrypted && !memcmp(info->transmitter, wifi_station.bssid, 6)) {
        const PeachHttPeer *p = peach_htt_peer(&wifi_htt, 0, wifi_station.bssid);
        if (p && p->generation == wifi_station.peer_generation && p->peer == info->peer)
            peach_net_receive(packet, bytes);
    }
    return 0;
}
static int wifi_protocol_progress(void *c)
{
    (void)c;
    int err = peach_wlfw_poll(&wifi_wlfw);
    /* RX only queues EAPOL/copies data. WMI waits may reenter this progress
     * callback; the RSN state machine runs solely in the outer worker. */
    if (!err) err = peach_wmi_poll_management(&wifi_wmi);
    if (!err) err = peach_rx_poll(&wifi_rx, wifi_packet_receive, NULL);
    if (!err) err = peach_tx_poll(&wifi_tx);
    /* AP rejection/deauthentication is connection state, not an HTC/CE
     * failure. The outer worker owns recovery and reports it to iOS. */
    if (!err) (void)peach_station_poll(&wifi_station);
    /* Passive scans wait on this callback. Continue draining authorized
     * BSD traffic while scanning instead of stalling DHCP/TCP until it ends. */
    if (!err && !wifi_station.error && wifi_tx.authorized)
        err = peach_net_transmit(&wifi_tx);
    return err;
}
static int wifi_service_receive(void *c, unsigned service, const void *p, size_t n)
{
    (void)c;
    int err;
    uint32_t message;
    if (service == 0x100) {
        peach_wmi_receive(&wifi_wmi, p, n);
        err = wifi_wmi.error; message = wifi_wmi.last_event;
    } else if (service == 0x300) {
        peach_htt_receive(&wifi_htt, p, n);
        err = wifi_htt.error; message = wifi_htt.last_message;
    } else return PeachCeProtocol;
    int capture = 0;
    (void)PE_parse_boot_argn("nezha_wifi_dump", &capture, sizeof(capture));
    if (err && capture == 1) {
        uint32_t capacity = 0, bytes = (uint32_t)n;
        uint8_t *saved = pandora_fbdump_begin(&capacity);
        if (saved && capacity >= 16 && n <= capacity - 16) {
            memcpy(saved, service == 0x100 ? "NEZWMI01" : "NEZHTT01", 8);
            memcpy(saved + 8, &bytes, 4);
            memcpy(saved + 12, &message, 4);
            memcpy(saved + 16, p, n);
            pandora_fbdump_commit(bytes + 16);
            printf("[BALDUR-WIFI] failed %s packet queued, %#x bytes message %#x\n",
                service == 0x100 ? "WMI" : "HTT", bytes, message);
        }
    }
    return err;
}
static const PeachCeOps wifi_ce_ops = {NULL, wifi_target_read, wifi_target_write,
    wifi_barrier, peach_htc_receive, &wifi_htc};
static const PeachHtcOps wifi_htc_ops = {NULL, wifi_protocol_progress, wifi_now,
    wifi_sleep, wifi_wlfw_log, wifi_service_receive};
static const PeachWmiOps wifi_wmi_ops = {NULL, wifi_allocate_dma, wifi_barrier,
    wifi_wlfw_log, WIFI_IOVA, WIFI_DMA_LIMIT - WIFI_IOVA};
static int wifi_srng_health(void *c) { (void)c; return wifi_dma_health(); }
static const PeachSrngOps wifi_srng_ops = {NULL, wifi_target_read, wifi_target_write,
    wifi_srng_health, wifi_barrier};
static int wifi_prepare_srng(void)
{
    /* Retained ring pool plus link/queue/packet memory. Prepare REO before
     * enabling rings; RX buffers are posted after the HTT layout command. */
    const unsigned entries[PeachSrngKinds] = {512, 128, 128, 512, 512, 128, 1024, 512, 128};
    size_t total = 0;
    for (unsigned i = 0; i < PeachSrngKinds; i++) total += peach_srng_bytes(i, entries[i]);
    PeachMhiDma memory;
    WIFI_TRY(wifi_allocate_dma(NULL, total, &memory));
    size_t offset = 0;
    for (unsigned i = 0; i < PeachSrngKinds; i++) {
        size_t bytes = peach_srng_bytes(i, entries[i]);
        PeachMhiDma part = {(unsigned char *)memory.bytes + offset, memory.iova + offset, bytes};
        WIFI_TRY(peach_srng_prepare(&wifi_srng[i], i, entries[i], part, &wifi_srng_ops));
        offset += bytes;
    }
    PeachMhiDma rx_memory;
    WIFI_TRY(wifi_allocate_dma(NULL, PEACH_RX_DMA_BYTES, &rx_memory));
    int rx_err = peach_rx_prepare(&wifi_rx, wifi_srng, rx_memory);
    if (rx_err) {
        printf("[BALDUR-WIFI] REO prepare failed %d at %#x value %#x\n", rx_err,
            wifi_rx.last_register, wifi_rx.last_value);
        return EIO;
    }
    PeachMhiDma tx_memory;
    WIFI_TRY(wifi_allocate_dma(NULL, PEACH_TX_DMA_BYTES, &tx_memory));
    WIFI_TRY(peach_tx_prepare(&wifi_tx, wifi_srng, &wifi_htt, tx_memory,
        wifi_wmi.radio.lmac, wifi_wmi.radio.pdev));
    /* dp_cmn_device_init precedes core_start/WMI INIT in the working
     * driver. That includes TCL, WBM completions and the seeded idle-link
     * pool, not only REO destinations. HTT configures LMAC rings later. */
    for (unsigned i = 0; i < PeachSrngKinds; i++) {
        if (wifi_srng[i].lmac) continue;
        WIFI_TRY(peach_srng_start_host(&wifi_srng[i]));
    }
    WIFI_TRY(peach_srng_seed_idle(&wifi_srng[PeachSrngIdleLink], wifi_rx.links, PEACH_RX_LINKS));
    printf("[BALDUR-WIFI] host REO/TCL/WBM rings and idle pool ready before WMI INIT\n");
    return 0;
}
/* Android's actual HTT stream configures HOST1/SW-to-SW and, separately,
 * RXDMA_HOST_BUF/SW-to-HW for each active PHY. The firmware moves
 * buffers between them. These intermediate rings remain firmware-owned;
 * the host neither seeds them nor consumes their entries. */
static int wifi_setup_rxmac(void)
{
    enum { entries = 4096, bytes = entries * 8 + 128 };
    /* Regulatory capabilities also describe inactive PHYs. The selected
     * SINGLE mode has exactly one PHY; do not configure the DBS sibling. */
    wifi_rxmac_count = 1;
    PeachMhiDma memory;
    WIFI_TRY(wifi_allocate_dma(NULL, bytes * wifi_rxmac_count, &memory));
    memset(memory.bytes, 0, bytes * wifi_rxmac_count);
    for (unsigned i = 0; i < wifi_rxmac_count; i++) {
        unsigned char *p = (unsigned char *)memory.bytes + i * bytes;
        uint64_t base = memory.iova + i * bytes;
        wifi_rxmac[i] = (PeachHttRing){
            {p, base, entries * 8}, {p + entries * 8, base + entries * 8, 4},
            {p + entries * 8 + 64, base + entries * 8 + 64, 4},
            i + 1, 0, PeachHttSwToHw, entries, 2
        };
        WIFI_TRY(peach_htt_setup_ring(&wifi_htt, &wifi_rxmac[i]));
    }
    printf("[BALDUR-WIFI] %u firmware-owned RXMAC ring setups submitted\n", wifi_rxmac_count);
    return 0;
}
static int wifi_setup_srng(void)
{
    int tx_err = peach_tx_start(&wifi_tx);
    if (tx_err) {
        printf("[BALDUR-WIFI] TX prepare failed %d\n", tx_err);
        return EIO;
    }
    /* Vendor QCA_HOST2FW_RXBUF_RING path: HOST1_TO_FW is software ring 5
     * in the single host-MAC slot 0. RXDMA destination uses target PDEV. */
    int err = peach_srng_start_lmac(&wifi_srng[PeachSrngRxBuffer], &wifi_htt,
        0, 5, PeachHttSwToSw);
    if (!err) err = wifi_setup_rxmac();
    if (!err) err = peach_srng_start_lmac(&wifi_srng[PeachSrngRxException], &wifi_htt,
        wifi_wmi.radio.pdev, 7, PeachHttHwToSw);
    if (err) {
        printf("[BALDUR-WIFI] HTT SRING_SETUP failed %d, pdev %u ring %u status %#x message %#x\n",
            err, wifi_htt.setup_pdev, wifi_htt.setup_id, wifi_htt.setup_status, wifi_htt.last_message);
        return EIO;
    }
    err = peach_rx_start(&wifi_rx, &wifi_htt, wifi_wmi.radio.pdev, wifi_wmi.peer_metadata_version);
    if (err) {
        printf("[BALDUR-WIFI] RX start failed %d, retained in-flight %u\n", err, wifi_rx.in_flight);
        return EIO;
    }
    return 0;
}

static int
wifi_stage_firmware(void)
{
    uint64_t bytes = 0;
    wifi_step = "stage Peach firmware";
    WIFI_TRY(pandora_firmware_pread("peach/amss20.bin", 0, NULL, 0, &bytes));
    if (bytes <= PEACH_MHI_SEGMENT_BYTES) return EINVAL;
    uint64_t amss = bytes - PEACH_MHI_SEGMENT_BYTES;
    unsigned count = (unsigned)((amss + PEACH_MHI_SEGMENT_BYTES - 1) / PEACH_MHI_SEGMENT_BYTES);
    if (count > PEACH_MHI_MAX_SEGMENTS || (count + 1ull) * PEACH_MHI_SEGMENT_BYTES > 0x800000) return EFBIG;
    wifi_firmware.sbl = wifi_dma_part(0, PEACH_MHI_SEGMENT_BYTES);
    for (unsigned i = 0; i < count; i++)
        wifi_firmware.amss[i] = wifi_dma_part((i + 1) * PEACH_MHI_SEGMENT_BYTES, PEACH_MHI_SEGMENT_BYTES);
    wifi_firmware.vectors = wifi_dma_part(0x800000, 0x1000);
    int err = peach_mhi_firmware_stage(&wifi_firmware, wifi_firmware_read, NULL, bytes);
    printf("[BALDUR-WIFI] firmware stage %d, %llu bytes\n", err, bytes);
    if (err) return EINVAL;
    wifi_phase = 5;
    return 0;
}

static int
wifi_rddm_reason(void)
{
    /* This phone's qcom,wlan-ramdump-dynamic is 6 MiB. The dump was prearmed
     * in SBL and remains in its isolated mapping through containment. */
    const size_t bytes = 0x600000;
    if (!wifi_rddm.bytes || !wifi_rddm_session) return ENOENT;
    wifi_check_at = 0;
    WIFI_TRY(wifi_dma_health());
    int err = peach_mhi_read_rddm(&wifi_firmware, &wifi_mhi_io, wifi_rddm_session);
    printf("[BALDUR-WIFI] RDDM result %d status %#x\n", err, wifi_firmware.last_status);
    if (err) return EIO;
    wifi_barrier(NULL);
    wifi_check_at = 0;
    WIFI_TRY(wifi_dma_health());
    int capture = 0;
    (void)PE_parse_boot_argn("nezha_wifi_dump", &capture, sizeof(capture));
    if (capture == 1 || capture == 2) {
        /* Reuse the pinned diagnostic slot; no new disk mapping or writer.
         * Disable frame captures for this diagnostic boot to retain it. */
        uint32_t capacity = 0;
        uint8_t *saved = pandora_fbdump_begin(&capacity);
        if (saved) {
            uint32_t length = capacity < bytes ? capacity : (uint32_t)bytes;
            uint32_t offset = capture == 2 ? (uint32_t)bytes - length : 0;
            memcpy(saved, (uint8_t *)wifi_rddm.bytes + offset, length);
            pandora_fbdump_commit(length);
            printf("[BALDUR-WIFI] RDDM diagnostic range offset %#x bytes %#x of %#lx\n", offset, length, bytes);
        }
    }
    /* cnss2 rddm_header: two u32s followed by at most twelve 64-byte entries.
     * File contents follow the header in table order, not at target PAs. */
    uint32_t header[2];
    memcpy(header, wifi_rddm.bytes, sizeof(header));
    printf("[BALDUR-WIFI] RDDM version %u header %#x\n", header[0], header[1]);
    if (header[1] < 8 || header[1] > 8 + 12 * 64 || (header[1] - 8) % 64) return EINVAL;
    size_t offset = header[1];
    for (unsigned i = 0; i < (header[1] - 8) / 64; i++) {
        const unsigned char *entry = (unsigned char *)wifi_rddm.bytes + 8 + i * 64;
        uint64_t size;
        memcpy(&size, entry + 16, sizeof(size));
        if (size > bytes - offset) return EINVAL;
        printf("[BALDUR-WIFI] RDDM file %.20s size %#llx offset %#lx (%.20s)\n",
            entry + 44, size, offset, entry + 24);
        if (!memcmp(entry + 44, "Q6-SFR.bin", 11)) {
            unsigned length = size > 1024 ? 1024 : (unsigned)size;
            printf("[BALDUR-WIFI] firmware reason %.*s\n", length, (char *)wifi_rddm.bytes + offset);
        }
        offset += (size_t)size;
    }
    return ENOENT;
}

static void wifi_mhi_failure(void)
{
    if (wifi_phase < 6 || wifi_fault) return;
    printf("[BALDUR-WIFI] layer errors CE/HTC/WMI/HTT/RX/TX %d/%d/%d/%d/%d/%d, events WMI %#x HTT %#x\n",
        wifi_ce.error, wifi_htc.error, wifi_wmi.error, wifi_htt.error,
        wifi_rx.error, wifi_tx.error, wifi_wmi.last_event, wifi_htt.last_message);
    if (wifi_tx.prepared && wifi_tx.ring->started && wifi_tx.completion->started) {
        wifi_barrier(NULL);
        printf("[BALDUR-WIFI] TX TCL published/consumed DWORDs %u/%u WBM head/tail %u/%u in-flight %u\n",
            wifi_tx.ring->wp * wifi_tx.ring->dwords,
            *(volatile uint32_t *)wifi_tx.ring->tail.bytes,
            *(volatile uint32_t *)wifi_tx.completion->head.bytes,
            wifi_tx.completion->rp * wifi_tx.completion->dwords, wifi_tx.in_flight);
    }
    if (wifi_tx.error) {
        const uint32_t *d = wifi_tx.last_descriptor;
        printf("[BALDUR-WIFI] TX last completion DWORDs0..1 %#x %#x\n", d[0], d[1]);
        printf("[BALDUR-WIFI] TX last completion DWORDs2..7 %#x %#x %#x %#x %#x %#x\n",
            d[2], d[3], d[4], d[5], d[6], d[7]);
    }
    if (wifi_rx.error) {
        const uint32_t *d = wifi_rx.last_descriptor;
        printf("[BALDUR-WIFI] RX last register/value %#x %#x descriptor0..3 %#x %#x %#x %#x\n",
            wifi_rx.last_register, wifi_rx.last_value, d[0], d[1], d[2], d[3]);
        printf("[BALDUR-WIFI] RX last descriptor4..7 %#x %#x %#x %#x\n",
            d[4], d[5], d[6], d[7]);
    }
    printf("[BALDUR-WIFI] last MSI data %#x\n",
        *(volatile uint32_t *)(wifi_arena + WIFI_MSI_OFFSET));
    uint32_t status = 0, debug[6] = {0};
    (void)wifi_rd(W_BAR, 0x48, &status);
    printf("[BALDUR-WIFI] MHI state %u EE %u status %#x ring %#llx event %#llx %#x %#x\n",
        wifi_host.state, wifi_host.environment, status,
        wifi_host.last_ring_pointer, wifi_host.last_event_pointer,
        wifi_host.last_event_data[0], wifi_host.last_event_data[1]);
    for (unsigned i = 0; i < 6; i++)
        if (wifi_rd(W_BAR, wifi_firmware.bhi + 0x28 + i * 4, &debug[i])) return;
    printf("[BALDUR-WIFI] BHI EE/status/error/debug %#x %#x %#x %#x %#x %#x, TX %u/%u RX %u/%u\n",
        debug[0], debug[1], debug[2], debug[3], debug[4], debug[5],
        wifi_host.tx_rp, wifi_host.tx_wp, wifi_host.rx_rp, wifi_host.rx_wp);
    if (wifi_host.memory.bytes) for (unsigned ch = 20; ch <= 21; ch++) {
        uint32_t ctx[11], tre[4] = {0};
        memcpy(ctx, (unsigned char *)wifi_host.memory.bytes + ch * 44, sizeof(ctx));
        if (ctx[3] >= wifi_host.memory.iova &&
            ctx[3] - wifi_host.memory.iova <= wifi_host.memory.capacity - sizeof(tre))
            memcpy(tre, (unsigned char *)wifi_host.memory.bytes + ctx[3] - wifi_host.memory.iova, sizeof(tre));
        printf("[BALDUR-WIFI] MHI ch%u cfg/type/er %#x/%#x/%#x base/len/rp/wp %#x/%#x/%#x/%#x first TRE %#x:%#x %#x %#x\n",
            ch, ctx[0], ctx[1], ctx[2], ctx[3], ctx[5], ctx[7], ctx[9],
            tre[1], tre[0], tre[2], tre[3]);
    }
    if (debug[0] == 3) (void)wifi_rddm_reason();
}

static int
wifi_boot_firmware(PeachMhiDma calibration)
{
    /* Only entered after initial hardware reset, or after CAL_DONE + OFF
     * and a second checked PERST/WLAN_EN/PCIe reset. Keep every DMA mapping. */
    wifi_firmware.phase = 0;
    WIFI_TRY(wifi_stage_firmware());
    wifi_step = "configure polled MSI delivery";
    WIFI_TRY(wifi_enable_poll_msi());
    wifi_step = "BHI SBL download";
    uint32_t command, session;
    read_random(&session, sizeof(session));
    session = (session & 0x3fffffffu) | 1;
    WIFI_TRY(wifi_rd(W_CFG, 4, &command));
    WIFI_TRY(wifi_wr(W_CFG, 4, (command & 0xffff) | 6));
    int err = peach_mhi_download_sbl(&wifi_firmware, &wifi_mhi_io, session);
    if (err) {
        printf("[BALDUR-WIFI] BHI result %d, status %#x\n", err, wifi_firmware.last_status);
        return EIO;
    }
    wifi_phase = 6;
    wifi_step = "MHI READY/M0";
    err = peach_mhi_host_start(&wifi_host, &wifi_mhi_io,
        wifi_dma_part(0x810000, PEACH_MHI_HOST_BYTES), wifi_barrier);
    if (err) return EIO;
    WIFI_TRY(wifi_poll(W_BAR, wifi_firmware.bhi + 0x28, 0xffffffffu, 1, 10000));
    wifi_step = "prearm firmware crash reason";
    if (!wifi_rddm.bytes) WIFI_TRY(wifi_allocate_dma(NULL, 0x601000, &wifi_rddm));
    PeachMhiDma dump = {wifi_rddm.bytes, wifi_rddm.iova, 0x600000};
    PeachMhiDma vectors = {(unsigned char *)wifi_rddm.bytes + 0x600000,
        wifi_rddm.iova + 0x600000, 0x1000};
    read_random(&wifi_rddm_session, sizeof(wifi_rddm_session));
    wifi_rddm_session = (wifi_rddm_session & 0x3fffffffu) | 1;
    err = peach_mhi_prepare_rddm(&wifi_firmware, &wifi_mhi_io, dump, vectors, wifi_rddm_session);
    if (err) {
        printf("[BALDUR-WIFI] RDDM prepare failed: %d\n", err);
        return EIO;
    }
    wifi_phase = 7;
    wifi_step = "BHIe AMSS download";
    read_random(&session, sizeof(session));
    session = (session & 0x3fffffffu) | 1;
    err = peach_mhi_download_amss(&wifi_firmware, &wifi_mhi_io, session);
    if (err) {
        printf("[BALDUR-WIFI] BHIe result %d, status %#x\n", err, wifi_firmware.last_status);
        return EIO;
    }
    WIFI_TRY(wifi_poll(W_BAR, wifi_firmware.bhi + 0x28, 0xffffffffu, 2, 10000));
    wifi_step = "MHI IPCR channels";
    if (peach_wlfw_init(&wifi_wlfw, &wifi_host, &wifi_wlfw_ops)) return EIO;
    wifi_wlfw.calibration = calibration;
    wifi_wlfw.calibration_done = calibration.bytes != NULL;
    err = peach_mhi_host_open_ipcr(&wifi_host);
    if (err) {
        printf("[BALDUR-WIFI] MHI IPCR open failed: %d\n", err);
        return EIO;
    }
    wifi_phase = 8;
    wifi_step = "QRTR/WLFW bootstrap";
    err = peach_wlfw_bootstrap(&wifi_wlfw);
    if (err) {
        printf("[BALDUR-WIFI] WLFW phase %u failed: %d\n", wifi_wlfw.phase, err);
        return EIO;
    }
    wifi_phase = 9;
    return 0;
}

static int wifi_reset_endpoint(void)
{
    /* This resets only the owned WLAN endpoint. It does not prove that an
     * old DMA allocation may be released or reused after a firmware crash. */
    uint32_t command, check;
    WIFI_TRY(wifi_rd(W_CFG, 4, &command));
    WIFI_TRY(wifi_wr(W_CFG, 4, command & 0xfffbu));
    WIFI_TRY(wifi_rd(W_CFG, 4, &check));
    if (check & 4) return EBUSY;
    WIFI_TRY(wifi_pin(W_PERST, 0, 0, 1, 0, 0));
    WIFI_TRY(wifi_rd(W_PERST, 4, &check));
    if (check & 2) return EBUSY;
    wifi_sleep(NULL, 100000);
    WIFI_TRY(wifi_power());
    WIFI_TRY(wifi_pcie_resources());
    WIFI_TRY(wifi_pcie_link());
    WIFI_TRY(wifi_dma_health());
    wifi_target_window = 0xffffffffu;
    return 0;
}

static int wifi_mission_start(PeachMhiDma calibration)
{
    int err;
    WIFI_TRY(wifi_boot_firmware(calibration));
    wifi_step = "prepare CE DMA";
    PeachMhiDma ce_dma;
    WIFI_TRY(wifi_allocate_dma(NULL, PEACH_CE_DMA_BYTES, &ce_dma));
    if (peach_ce_prepare(&wifi_ce, ce_dma, &wifi_ce_ops) ||
        peach_htc_init(&wifi_htc, &wifi_ce, &wifi_htc_ops) ||
        peach_htt_init(&wifi_htt, &wifi_htc) ||
        peach_wmi_init(&wifi_wmi, &wifi_htc, &wifi_wmi_ops)) return EIO;
    wifi_step = "WLFW WLAN_CFG/MISSION";
    unsigned char mac[6];
    pw_get_mac(mac);
    if (peach_wlfw_wlan_enable(&wifi_wlfw, mac)) return EIO;
    wifi_phase = 10;
    wifi_step = "Peach CE rings";
    err = peach_ce_start(&wifi_ce);
    if (err) {
        printf("[BALDUR-WIFI] CE setup failed %d at %#x value %#x\n", err,
            wifi_ce.last_register, wifi_ce.last_value);
        return EIO;
    }
    wifi_phase = 11;
    wifi_step = "HTC READY and WMI/HTT connect";
    err = peach_htc_bootstrap(&wifi_htc);
    if (err) {
        printf("[BALDUR-WIFI] HTC failed: %d, CE %d at %#x value %#x\n", err, wifi_ce.error,
            wifi_ce.last_register, wifi_ce.last_value);
        return EIO;
    }
    wifi_phase = 12;
    wifi_step = "WMI services and PHY capabilities";
    err = peach_wmi_wait_services(&wifi_wmi);
    if (err) {
        printf("[BALDUR-WIFI] WMI capabilities failed: %d event %#x tag %u\n", err,
            wifi_wmi.last_event, wifi_wmi.last_tag);
        return EIO;
    }
    wifi_step = "host REO setup before WMI INIT";
    WIFI_TRY(wifi_prepare_srng());
    wifi_step = "WMI SERVICE_READY/INIT/READY";
    err = peach_wmi_bootstrap(&wifi_wmi);
    if (err) {
        printf("[BALDUR-WIFI] WMI phase %u failed: %d event %#x tag %u\n", wifi_wmi.phase, err,
            wifi_wmi.last_event, wifi_wmi.last_tag);
        return EIO;
    }
    WIFI_TRY(wifi_peer_metadata_diagnostic());
    wifi_phase = 13;
    wifi_step = "HTT version negotiation";
    err = peach_htt_negotiate(&wifi_htt);
    if (err) {
        printf("[BALDUR-WIFI] HTT failed: %d\n", err);
        return EIO;
    }
    wifi_phase = 14;
    /* Actual Android order: management refill precedes the data/RXDMA rings. */
    wifi_step = "management RX refill";
    WIFI_TRY(peach_wmi_start_management(&wifi_wmi, &wifi_htt));
    wifi_step = "Peach UMAC/LMAC SRNG setup";
    WIFI_TRY(wifi_setup_srng());
    if (peach_station_init(&wifi_station, &wifi_wmi, &wifi_htt, &wifi_rx, &wifi_tx)) return EIO;
    wifi_phase = 15;
    wifi_step = "regulatory rules and passive scan";
    err = peach_wmi_passive_scan(&wifi_wmi);
    if (err && err != PeachWmiScanFailed) {
        printf("[BALDUR-WIFI] passive scan failed %d, event %#x reason %u started %u\n",
            err, wifi_wmi.scan_event, wifi_wmi.scan_reason, wifi_wmi.scan_started);
        return EIO;
    }
    wifi_phase = 16;
    int capture = 0;
    (void)PE_parse_boot_argn("nezha_wifi_dump", &capture, sizeof(capture));
    if (capture == 1) {
        wifi_barrier(NULL);
        printf("[BALDUR-WIFI] RX refill head/tail %#x/%#x, owned %u received %llu discarded %llu released %llu\n",
            *(volatile uint32_t *)wifi_srng[PeachSrngRxBuffer].head.bytes,
            *(volatile uint32_t *)wifi_srng[PeachSrngRxBuffer].tail.bytes,
            wifi_rx.in_flight, wifi_rx.received, wifi_rx.discarded, wifi_rx.released);
        for (unsigned i = 0; i < wifi_rxmac_count; i++)
            printf("[BALDUR-WIFI] RXMAC pdev %u head/tail %#x/%#x\n", i + 1,
                *(volatile uint32_t *)wifi_rxmac[i].head.bytes,
                *(volatile uint32_t *)wifi_rxmac[i].tail.bytes);
        printf("[BALDUR-WIFI] management RX received %llu discarded %llu tail %#x\n",
            wifi_wmi.mgmt_rx_received, wifi_wmi.mgmt_rx_discarded,
            wifi_wmi.mgmt_rx_dma.bytes ? *(volatile uint32_t *)
                ((unsigned char *)wifi_wmi.mgmt_rx_dma.bytes + 1088) : 0);
        WIFI_TRY(peach_wmi_request_radio_stats(&wifi_wmi));
    }
    if (err == PeachWmiScanFailed) {
        printf("[BALDUR-WIFI] firmware ended initial scan, event %#x reason %u; explicit retry available\n",
            wifi_wmi.scan_event, wifi_wmi.scan_reason);
        return 0;
    }
    printf("[BALDUR-WIFI] passive scan completed with %u BSS; awaiting explicit network selection\n",
        wifi_wmi.bss_count);
    for (unsigned i = 0; i < wifi_wmi.bss_count && i < 8u; i++) {
        const PeachWmiBss *b = &wifi_wmi.bss[i];
        printf("[BALDUR-WIFI] BSS#%u %02x:%02x:%02x:%02x:%02x:%02x %uMHz rssi=%d ssid=%.*s\n",
            i, b->bssid[0], b->bssid[1], b->bssid[2], b->bssid[3], b->bssid[4], b->bssid[5],
            b->frequency, b->rssi, (int)(b->ssid_bytes > 32u ? 32u : b->ssid_bytes), (const char *)b->ssid);
    }
    pudding_log_pump();
    return 0;
}

static int wifi_start(void)
{
    uint64_t fw_bytes = 0;
    if (wifi_boot_mode == 1) {
        /* Wait for bsd_init to mount /private/var overlay and unpack NGPUADD2
         * (/private/var/ngpu/wcn7860/peach/amss20.bin) BEFORE powering up PCIe0/WCN7860,
         * preventing BHI boot-ROM timeout while rootfs is still unpacking. */
        unsigned waited = 0;
        for (; waited < 15u; waited++) {
            if (pandora_firmware_pread("peach/amss20.bin", 0, NULL, 0, &fw_bytes) == 0 && fw_bytes > 0) {
                wifi_log("[BALDUR-WIFI] firmware peach/amss20.bin ready (%llu B after %us)\n",
                    (unsigned long long)fw_bytes, waited);
                pudding_log_pump();
                break;
            }
            wifi_sleep(NULL, 1000000);
        }
        if (fw_bytes == 0) {
            wifi_log("[BALDUR-WIFI] firmware peach/amss20.bin still missing after %us; running Phase 1-4 only\n", waited);
            pudding_log_pump();
        }
    }
    for (unsigned i = 0; i < W_NWIN; i++) WIFI_TRY(wifi_map(i));
    WIFI_TRY(wifi_power());
    WIFI_TRY(wifi_pcie_resources());
    WIFI_TRY(wifi_pcie_link());
    WIFI_TRY(wifi_dma());
    pudding_log_pump();
    if (wifi_boot_mode == 2) {
        wifi_log("[BALDUR-WIFI] Phase 1-4 hardware probe PASS (PCIe0 Gen3 + WCN7860 17cb:110e + SMMU bank %u slot %u)\n",
            wifi_bank, wifi_slot);
        pudding_log_pump();
        return ECANCELED;
    }
    if (fw_bytes == 0 &&
        (pandora_firmware_pread("peach/amss20.bin", 0, NULL, 0, &fw_bytes) != 0 || fw_bytes == 0)) {
        wifi_log("[BALDUR-WIFI] Phase 1-4 hardware PASS; firmware peach/amss20.bin not packed yet (stopping cleanly)\n");
        pudding_log_pump();
        return ENOENT;
    }
    WIFI_TRY(wifi_boot_firmware((PeachMhiDma){0}));
    wifi_step = "cold boot calibration";
    int err = peach_wlfw_calibrate(&wifi_wlfw);
    if (err) {
        printf("[BALDUR-WIFI] calibration failed %d, QMI %#x remote %u\n", err,
            wifi_wlfw.message, wifi_wlfw.remote_error);
        return EIO;
    }
    PeachMhiDma calibration = wifi_wlfw.calibration;
    WIFI_TRY(wifi_reset_endpoint());
    printf("[BALDUR-WIFI] endpoint reset after calibration; CAL DMA retained\n");
    return wifi_mission_start(calibration);
}

static int wifi_restart_mission(PeachMhiDma calibration);
static unsigned wifi_select_bss(const PeachControlJoinData *j)
{
    unsigned selected = PEACH_WMI_BSS_ENTRIES;
    for (unsigned i = 0; i < wifi_wmi.bss_count; i++) {
        const PeachWmiBss *b = &wifi_wmi.bss[i];
        if (b->ssid_bytes != j->ssid_bytes || memcmp(b->ssid, j->ssid, j->ssid_bytes) ||
            (j->bssid_valid && memcmp(b->bssid, j->bssid, 6))) continue;
        int rejected = peach_station_candidate(b, j->security);
        if (rejected) {
            printf("[BALDUR-WIFI] candidate rejected %d MHz %u capability %#x DTIM %u IE bytes/truncated %u/%u\n",
                rejected, b->frequency, b->capability, b->dtim_period, b->ie_bytes, b->ies_truncated);
            continue;
        }
        if (selected == PEACH_WMI_BSS_ENTRIES || b->rssi > wifi_wmi.bss[selected].rssi) selected = i;
    }
    return selected;
}
static int wifi_connection_request(void)
{
    if (!peach_net_take_request(&wifi_request)) return 0;
    int err = 0;
    if (wifi_request.action == PeachControlScan) {
        wifi_step = "requested passive scan";
        int err = peach_wmi_passive_scan(&wifi_wmi);
        if (err == PeachWmiScanFailed) {
            peach_net_status(&wifi_wmi, wifi_net_state, EAGAIN);
            return 0;
        }
        if (!err) peach_net_status(&wifi_wmi, wifi_net_state, 0);
        return err;
    }
    if (wifi_request.action == PeachControlJoin)
        printf("[BALDUR-WIFI] manual join SSID %.*s security %u\n",
            wifi_request.join.ssid_bytes, wifi_request.join.ssid, wifi_request.join.security);
    if (wifi_tx.bound) {
        /* Keyed peer retirement is not implemented. Reuse the checked
         * endpoint reset and fresh DMA path instead of reusing live keys,
         * queues or cookies. Manual switches share its bounded budget. */
        if (wifi_recoveries >= WIFI_RECOVERIES) {
            peach_net_status(&wifi_wmi, wifi_net_state, EBUSY);
            goto clear_request;
        }
        printf("[BALDUR-WIFI] manual leave/switch reset %u/%u RX %llu/%llu TX %llu/%llu/%llu\n",
            ++wifi_recoveries, WIFI_RECOVERIES, wifi_rx.received, wifi_rx.discarded,
            wifi_tx.submitted, wifi_tx.acked, wifi_tx.dropped);
        wifi_net_state = PeachNetReady;
        peach_net_leave(); peach_rsn_clear(&wifi_rsn);
        unsigned char mac[6]; memcpy(mac, wifi_wmi.mac, sizeof(mac));
        err = wifi_restart_mission(wifi_wlfw.calibration);
        if (!err && memcmp(mac, wifi_wmi.mac, sizeof(mac))) err = EIO;
        if (err) goto clear_request;
    }
    if (wifi_request.action == PeachControlLeave) {
        wifi_request.action = 0;
        peach_net_status(&wifi_wmi, PeachNetReady, 0);
        printf("[BALDUR-WIFI] manual leave complete; scan ready\n");
        goto clear_request;
    }
    peach_net_status(&wifi_wmi, PeachNetAssociating, 0);
    PeachControlJoinData *j = &wifi_request.join;
    unsigned selected = wifi_select_bss(j);
    if (selected == PEACH_WMI_BSS_ENTRIES) {
        /* A manual selection may have fallen out of a later full scan.
         * One host-filtered passive sweep gives that selected AP a slot. */
        wifi_step = "passive rescan for manual selection";
        err = peach_wmi_passive_scan_target(&wifi_wmi, j->ssid, j->ssid_bytes,
            j->bssid_valid ? j->bssid : NULL);
        if (err == PeachWmiScanFailed) err = 0;
        if (err) goto clear_request;
        selected = wifi_select_bss(j);
    }
    if (selected == PEACH_WMI_BSS_ENTRIES) {
        printf("[BALDUR-WIFI] no usable candidate in %u BSS, scan dropped %u\n",
            wifi_wmi.bss_count, wifi_wmi.bss_dropped);
        peach_net_status(&wifi_wmi, PeachNetReady, ENOENT);
    }
    else {
        peach_net_selection(&wifi_wmi.bss[selected], j->security);
        const PeachWmiBss *b = &wifi_wmi.bss[selected];
        printf("[BALDUR-WIFI] selected BSSID %02x:%02x:%02x:%02x:%02x:%02x frequency %u RSSI %d\n",
            b->bssid[0], b->bssid[1], b->bssid[2], b->bssid[3], b->bssid[4], b->bssid[5],
            b->frequency, b->rssi);
        if (wifi_request.passphrase_bytes)
            err = peach_rsn_pmk(wifi_request.passphrase, wifi_request.passphrase_bytes,
                j->ssid, j->ssid_bytes, j->pmk);
        volatile unsigned char *passphrase = wifi_request.passphrase;
        for (size_t i = 0; i < sizeof(wifi_request.passphrase); i++) passphrase[i] = 0;
        wifi_request.passphrase_bytes = 0;
        if (j->security == PeachStationWpa2Psk)
            if (!err) err = peach_rsn_prepare(&wifi_rsn, &wifi_station, selected, j->pmk);
        wifi_step = "802.11 authentication/association";
        if (!err) err = peach_station_associate(&wifi_station, selected, j->security);
        if (!err && j->security == PeachStationWpa2Psk) {
            wifi_step = "RSN four-way handshake";
            err = peach_rsn_start(&wifi_rsn);
            if (!err) {
                wifi_net_state = PeachNetHandshake;
                peach_net_status(&wifi_wmi, wifi_net_state, 0);
            }
        } else if (!err) {
            err = peach_wmi_authorize(&wifi_wmi, &wifi_htt);
            if (!err) err = wifi_station.error;
            if (!err) err = peach_tx_authorize(&wifi_tx, 1);
        }
    }
clear_request:;
    volatile unsigned char *secret = (void *)&wifi_request;
    for (size_t i = 0; i < sizeof(wifi_request); i++) secret[i] = 0;
    return err;
}

static int wifi_connection_recover(int error)
{
    if (wifi_htc.error || wifi_ce.error || wifi_wmi.error || wifi_htt.error ||
        wifi_rx.error || wifi_tx.error || wifi_wlfw.error || wifi_host.poisoned ||
        wifi_dma_health()) return error;
    printf("[BALDUR-WIFI] connection failed %d, on-air status %u station/RSN/action %u/%u/%u; checking pre-key retirement\n",
        error, wifi_station.on_air_status, wifi_station.phase, wifi_rsn.phase, wifi_rsn.tx_action);
    peach_rsn_clear(&wifi_rsn);
    int err = peach_station_recover_unkeyed(&wifi_station);
    if (err) {
        printf("[BALDUR-WIFI] connection retirement unconfirmed: %d\n", err);
        return error;
    }
    wifi_net_state = PeachNetReady;
    peach_net_status(&wifi_wmi, wifi_net_state, error);
    wifi_step = "awaiting explicit network selection";
    printf("[BALDUR-WIFI] pre-key connection retired; manual retry available, old DMA retained\n");
    return 0;
}

/* PERST assertion is the sole recovery write permitted after another MMIO
 * fault. It uses only the already mapped, always-on TLMM GPIO102 window.
 * Retain DMA and tables even if containment fails; never infer drain. */
static void wifi_contain(void)
{
    if (wifi_windows[W_PERST].va) {
        uint64_t value;
        uintptr_t va = wifi_windows[W_PERST].va + 4;
        if (!fuxi_gpu_access(va, &value, 0, 0)) {
            value &= ~2ull;
            unsigned failed = fuxi_gpu_access(va, &value, 1, 0);
            uint64_t config = 0, check = 2;
            failed |= fuxi_gpu_access(va - 4, &config, 0, 0);
            failed |= fuxi_gpu_access(va, &check, 0, 0);
            failed |= (config & 0x23c) != 0x200 || (check & 2) != 0;
            printf("[BALDUR-WIFI] PERST %s; drain unproven, DMA retained\n",
                failed ? "containment unconfirmed" : "GPIO assertion read back");
        }
    }
}

static int wifi_restart_mission(PeachMhiDma calibration)
{
    wifi_step = "firmware recovery reset";
    WIFI_TRY(wifi_reset_endpoint());
    /* Quarantine every old context, packet buffer, crash dump and MSI word.
     * Only fresh monotonic IOVAs are exposed to the new firmware instance.
     * The existing isolated SMMU bank/tables and successful CAL are retained. */
    PeachMhiDma arena;
    WIFI_TRY(wifi_allocate_dma(NULL, WIFI_DMA_BYTES, &arena));
    wifi_arena = (vm_offset_t)arena.bytes; wifi_arena_iova = arena.iova;
    memset(&wifi_firmware, 0, sizeof(wifi_firmware));
    memset(&wifi_rddm, 0, sizeof(wifi_rddm)); wifi_rddm_session = 0;
    memset(&wifi_host, 0, sizeof(wifi_host)); memset(&wifi_wlfw, 0, sizeof(wifi_wlfw));
    memset(&wifi_ce, 0, sizeof(wifi_ce)); memset(&wifi_htc, 0, sizeof(wifi_htc));
    memset(&wifi_htt, 0, sizeof(wifi_htt)); memset(&wifi_wmi, 0, sizeof(wifi_wmi));
    memset(wifi_srng, 0, sizeof(wifi_srng));
    memset(wifi_rxmac, 0, sizeof(wifi_rxmac)); wifi_rxmac_count = 0;
    memset(&wifi_rx, 0, sizeof(wifi_rx)); memset(&wifi_tx, 0, sizeof(wifi_tx));
    memset(&wifi_station, 0, sizeof(wifi_station));
    return wifi_mission_start(calibration);
}

static int wifi_firmware_recover(int error)
{
    if (wifi_fault || wifi_recoveries >= WIFI_RECOVERIES ||
        !wifi_wlfw.calibration_done || !wifi_wlfw.calibration.bytes || !wifi_wmi.ready)
        return error;
    PeachMhiDma calibration = wifi_wlfw.calibration;
    unsigned char mac[6]; memcpy(mac, wifi_wmi.mac, sizeof(mac));
    wifi_net_state = PeachNetRecovering;
    peach_net_recovering(error); peach_rsn_clear(&wifi_rsn);
    while (!wifi_fault && wifi_recoveries < WIFI_RECOVERIES) {
        printf("[BALDUR-WIFI] firmware recovery %u/%u, error %d station/RSN %u/%u\n",
            ++wifi_recoveries, WIFI_RECOVERIES, error, wifi_station.phase, wifi_rsn.phase);
        wifi_mhi_failure();
        if (wifi_fault) break;
        int err = wifi_restart_mission(calibration);
        if (!err && memcmp(mac, wifi_wmi.mac, sizeof(mac))) return EIO;
        if (!err) {
            wifi_net_state = PeachNetReady;
            peach_net_status(&wifi_wmi, wifi_net_state, 0);
            printf("[BALDUR-WIFI] firmware recovered; en0 retained, scan ready, manual join required\n");
            return 0;
        }
        /* A failure during restarted bring-up must not bypass the remaining
         * recovery attempts simply because READY has not been reached yet. */
        printf("[BALDUR-WIFI] recovery bring-up failed %d in %s; retained DMA\n", err, wifi_step);
        error = err;
        wifi_sleep(NULL, 100000);
    }
    return error;
}

static void
wifi_thread(void *unused, wait_result_t result)
{
    (void)unused; (void)result;
    wifi_sleep(NULL, 6000000);
    /* Wait until bsd_init finishes vfs_mountroot() so BSD networking, en0, and VFS are live. */
    for (unsigned rw = 0; rw < 120u && rootvnode == NULLVP; rw++) {
        wifi_sleep(NULL, 250000);
    }
    int err = peach_net_init();
    if (!err) err = wifi_start();
    if (!err) {
        wifi_net_state = PeachNetReady;
        peach_net_status(&wifi_wmi, wifi_net_state, wifi_wmi.scan_done ? 0 : EAGAIN);
        wifi_step = "BSD/Apple80211 interface discovery";
        err = peach_net_attach(wifi_wmi.mac);
        if (!err) wifi_net_attached = 1;
    }
    while (!err) {
        err = peach_htc_poll(&wifi_htc);
        if (!err) err = wifi_station.error;
        unsigned rsn_phase = wifi_rsn.phase;
        if (!err) err = peach_rsn_poll(&wifi_rsn);
        if (wifi_rsn.phase != rsn_phase)
            printf("[BALDUR-WIFI] RSN phase %u -> %u error %d action %u\n",
                rsn_phase, wifi_rsn.phase, err, wifi_rsn.tx_action);
        if (!err) err = wifi_connection_request();
        if (err) err = wifi_connection_recover(err);
        if (!err && wifi_tx.authorized) {
            if (!err && wifi_net_state != PeachNetOnline) {
                wifi_net_state = PeachNetOnline;
                peach_net_status(&wifi_wmi, wifi_net_state, 0);
                printf("[BALDUR-WIFI] association/security complete; en0 link up, IP configuration pending\n");
            }
            if (!err) err = peach_net_transmit(&wifi_tx);
        } else if (!err && wifi_net_attached && wifi_net_state == PeachNetOnline) {
            wifi_net_state = PeachNetHandshake;
            peach_net_status(&wifi_wmi, wifi_net_state, 0);
        }
        if (err && wifi_net_attached) err = wifi_firmware_recover(err);
        if (!err) wifi_sleep(NULL, wifi_tx.bound ? 1000 : 5000);
    }
    if (wifi_boot_mode == 2 && err == ECANCELED) {
        peach_net_stop(0);
        pudding_log_pump();
        thread_terminate(current_thread());
        return;
    }
    printf("[BALDUR-WIFI] failure station/RSN/action %u/%u/%u WMI event %#x\n",
        wifi_station.phase, wifi_rsn.phase, wifi_rsn.tx_action, wifi_wmi.last_event);
    printf("[BALDUR-WIFI] failure RX received/discarded %llu/%llu TX submitted/acked/dropped %llu/%llu/%llu\n",
        wifi_rx.received, wifi_rx.discarded, wifi_tx.submitted, wifi_tx.acked, wifi_tx.dropped);
    peach_net_stop(err); peach_rsn_clear(&wifi_rsn);
    wifi_mhi_failure(); wifi_contain();
    wifi_last_err = err;
    printf("[BALDUR-WIFI] phase %u stopped in %s: %d; data link down\n",
        wifi_phase, wifi_step, err);
    thread_terminate(current_thread());
}

/* On macOS 27.3, IONetworkController/IO80211Controller/IONetworkStack already live in
 * the prelinked kernel; do not register duplicate OSMetaClass names here. BSD en1 +
 * Apple80211 ioctls + org.unixnu.nezha.wifi + COM5 commands are live immediately. */
int
peach_wlan_publish(const char *name, const unsigned char *mac)
{
    printf("[BALDUR-WIFI] BSD/Apple80211 interface %s ready (mac %02x:%02x:%02x:%02x:%02x:%02x)\n",
        name ? name : "?", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return 0;
}

void
baldur_wifi_diag(int *out_mode, unsigned *out_phase, const char **out_step,
                 int *out_err, unsigned *out_net_state, unsigned *out_bss_count,
                 char *out_iface, size_t iface_cap,
                 uint64_t *out_rx_ok, uint64_t *out_tx_ok)
{
    PeachControlStatusData snap;
    memset(&snap, 0, sizeof(snap));
    peach_net_snapshot_copy(&snap);
    if (out_mode) *out_mode = wifi_boot_mode;
    if (out_phase) *out_phase = wifi_phase;
    if (out_step) *out_step = wifi_step;
    if (out_err) *out_err = wifi_last_err ? wifi_last_err : snap.error;
    if (out_net_state) *out_net_state = snap.state;
    if (out_bss_count) *out_bss_count = snap.count;
    if (out_iface && iface_cap) {
        strlcpy(out_iface, snap.interface_name[0] ? snap.interface_name : "none", iface_cap);
    }
    if (out_rx_ok) *out_rx_ok = wifi_rx.received;
    if (out_tx_ok) *out_tx_ok = wifi_tx.acked;
}

int
baldur_wifi_cmd_scan(void)
{
    if (wifi_boot_mode != 1) return ENXIO;
    PeachNetRequest req;
    memset(&req, 0, sizeof(req));
    req.action = PeachControlScan;
    return peach_net_request(&req);
}

int
baldur_wifi_cmd_bss(unsigned index, char *ssid_out, size_t ssid_cap,
                    uint32_t *freq_out, int32_t *rssi_out, uint32_t *priv_out)
{
    PeachControlStatusData snap;
    memset(&snap, 0, sizeof(snap));
    peach_net_snapshot_copy(&snap);
    if (index >= snap.count || index >= PEACH_CONTROL_BSS) return ENOENT;
    const PeachControlBss *b = &snap.bss[index];
    if (ssid_out && ssid_cap) {
        size_t n = b->ssid_bytes;
        if (n >= ssid_cap) n = ssid_cap - 1u;
        memcpy(ssid_out, b->ssid, n);
        ssid_out[n] = '\0';
    }
    if (freq_out) *freq_out = b->frequency;
    if (rssi_out) *rssi_out = b->rssi;
    if (priv_out) *priv_out = b->privacy;
    return 0;
}

int
baldur_wifi_cmd_join(const char *ssid, const char *passphrase)
{
    if (wifi_boot_mode != 1) return ENXIO;
    if (!ssid || !ssid[0]) return EINVAL;
    size_t slen = strlen(ssid);
    if (slen > 32u) return EINVAL;
    PeachNetRequest req;
    memset(&req, 0, sizeof(req));
    req.action = PeachControlJoin;
    req.join.version = PEACH_CONTROL_VERSION;
    req.join.ssid_bytes = (uint32_t)slen;
    memcpy(req.join.ssid, ssid, slen);
    if (passphrase && passphrase[0]) {
        size_t plen = strlen(passphrase);
        if (plen < 8u || plen > 63u) return EINVAL;
        req.join.security = PeachStationWpa2Psk;
        req.passphrase_bytes = (unsigned)plen;
        memcpy(req.passphrase, passphrase, plen);
    } else {
        req.join.security = PeachStationOpen;
    }
    int err = peach_net_request(&req);
    volatile unsigned char *v = (volatile unsigned char *)&req;
    for (size_t i = 0; i < sizeof(req); i++) v[i] = 0;
    return err;
}

int
baldur_wifi_cmd_leave(void)
{
    if (wifi_boot_mode != 1) return ENXIO;
    PeachNetRequest req;
    memset(&req, 0, sizeof(req));
    req.action = PeachControlLeave;
    return peach_net_request(&req);
}

void
native_baldur_wifi_start(void)
{
    int on = 0;
    thread_t thread;
    if (!PE_parse_boot_argn("baldur-wifi", &on, sizeof(on))) {
        (void)PE_parse_boot_argn("baldur_wifi", &on, sizeof(on));
    }
    if (on <= 0) {
        printf("[BALDUR-WIFI] disabled (set baldur-wifi=1 for full or baldur-wifi=2 for PCIe0 probe)\n");
        return;
    }
    if (__atomic_exchange_n(&wifi_started_once, 1u, __ATOMIC_ACQ_REL)) {
        return;
    }
    wifi_boot_mode = on;
    printf("[BALDUR-WIFI] scheduling WCN7860 Peach v2 bringup (mode=%d)\n", on);
    if (kernel_thread_start(wifi_thread, NULL, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    }
}
