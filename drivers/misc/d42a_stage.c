// SPDX-License-Identifier: GPL-2.0

#include <linux/d42a_stage.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/input/qpnp-power-on.h>
#include <linux/kthread.h>
#include <linux/reboot.h>
#include <linux/module.h>
#include <linux/spinlock.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/syscalls.h>
#include <linux/workqueue.h>
#include <stdarg.h>

#define D42A_STAGE_PHYS_ADDR	0xA0000000ULL
#define D42A_STAGE_MAGIC_BASE	0x002AD400U
#define D42A_DIAG_BASE		(48 * 1024)
#define D42A_DIAG_STRIDE	256
#define D42A_DIAG_SLOTS		32

#define D42A_PON_STAGE_CORE_INIT	0x30
#define D42A_PON_STAGE_PON_READY	0x31
#define D42A_PON_STAGE_GLINK_PROBE	0x32
#define D42A_PON_STAGE_GLINK_READY	0x33
#define D42A_PON_STAGE_SPMI_PMIC_PROBE	0x39
#define D42A_PON_STAGE_SPMI_PMIC_READY	0x3a
#define D42A_PON_STAGE_SPMI_VREG_PROBE	0x3b
#define D42A_PON_STAGE_SPMI_VREG_READY	0x3c
#define D42A_PON_STAGE_RPM_SMD_PROBE	0x34
#define D42A_PON_STAGE_RPM_SMD_READY	0x35
#define D42A_PON_STAGE_CLK_RPM_PROBE	0x36
#define D42A_PON_STAGE_CLK_RPM_READY	0x37
#define D42A_PON_STAGE_UFS_PROBE	0x38
#define D42A_PON_STAGE_UFS_PARSE_READY	0x3d
#define D42A_PON_STAGE_UFS_HBA_PWR_READY 0x3e
#define D42A_PON_STAGE_UFS_QCOM_PHY_READY 0x3f
#define D42A_PON_STAGE_UFS_BUS_READY	0x40

static u32 *d42a_stage_base;
static void __iomem *d42a_stage_imem_base;
static u8 d42a_tripwire_stage;
static bool d42a_tripwire_enabled;
static bool d42a_tripwire_fired;
static DEFINE_SPINLOCK(d42a_diag_lock);
static DECLARE_DELAYED_WORK(d42a_diag_flush_work, NULL);
static char d42a_diag_slots[D42A_DIAG_SLOTS][D42A_DIAG_STRIDE];
static unsigned long d42a_diag_dirty;
static bool d42a_diag_work_ready;

enum d42a_tripwire_action {
	D42A_TRIPWIRE_ACTION_BOOTLOADER = 0,
	D42A_TRIPWIRE_ACTION_PANIC,
};
static enum d42a_tripwire_action d42a_tripwire_action =
	D42A_TRIPWIRE_ACTION_BOOTLOADER;

static int __init d42a_tripwire_stage_setup(char *arg)
{
	unsigned int value;
	int rc;

	rc = kstrtouint(arg, 0, &value);
	if (rc)
		return 0;

	d42a_tripwire_stage = value & 0xff;
	d42a_tripwire_enabled = true;
	return 0;
}
early_param("d42a_tripwire_stage", d42a_tripwire_stage_setup);

static int __init d42a_tripwire_action_setup(char *arg)
{
	if (!arg)
		return 0;

	if (!strcmp(arg, "panic")) {
		d42a_tripwire_action = D42A_TRIPWIRE_ACTION_PANIC;
		return 0;
	}

	if (!strcmp(arg, "bootloader")) {
		d42a_tripwire_action = D42A_TRIPWIRE_ACTION_BOOTLOADER;
		return 0;
	}

	return 0;
}
early_param("d42a_tripwire_action", d42a_tripwire_action_setup);

static u8 d42a_stage_to_pon(u8 stage)
{
	switch (stage) {
	case D42A_STAGE_CORE_INIT:
		return D42A_PON_STAGE_CORE_INIT;
	case D42A_STAGE_PON_READY:
		return D42A_PON_STAGE_PON_READY;
	case D42A_STAGE_GLINK_PROBE:
		return D42A_PON_STAGE_GLINK_PROBE;
	case D42A_STAGE_GLINK_READY:
		return D42A_PON_STAGE_GLINK_READY;
	case D42A_STAGE_SPMI_PMIC_PROBE:
		return D42A_PON_STAGE_SPMI_PMIC_PROBE;
	case D42A_STAGE_SPMI_PMIC_READY:
		return D42A_PON_STAGE_SPMI_PMIC_READY;
	case D42A_STAGE_SPMI_VREG_PROBE:
		return D42A_PON_STAGE_SPMI_VREG_PROBE;
	case D42A_STAGE_SPMI_VREG_READY:
		return D42A_PON_STAGE_SPMI_VREG_READY;
	case D42A_STAGE_RPM_SMD_PROBE:
		return D42A_PON_STAGE_RPM_SMD_PROBE;
	case D42A_STAGE_RPM_SMD_READY:
		return D42A_PON_STAGE_RPM_SMD_READY;
	case D42A_STAGE_CLK_RPM_PROBE:
		return D42A_PON_STAGE_CLK_RPM_PROBE;
	case D42A_STAGE_CLK_RPM_READY:
		return D42A_PON_STAGE_CLK_RPM_READY;
	case D42A_STAGE_UFS_PROBE:
		return D42A_PON_STAGE_UFS_PROBE;
	case D42A_STAGE_UFS_PARSE_READY:
		return D42A_PON_STAGE_UFS_PARSE_READY;
	case D42A_STAGE_UFS_HBA_PWR_READY:
		return D42A_PON_STAGE_UFS_HBA_PWR_READY;
	case D42A_STAGE_UFS_QCOM_PHY_READY:
		return D42A_PON_STAGE_UFS_QCOM_PHY_READY;
	case D42A_STAGE_UFS_BUS_READY:
		return D42A_PON_STAGE_UFS_BUS_READY;
	default:
		return 0;
	}
}

static void d42a_stage_map(void)
{
	if (!d42a_stage_base)
		d42a_stage_base = memremap(D42A_STAGE_PHYS_ADDR, SZ_4K, MEMREMAP_WB);

	if (!d42a_stage_imem_base)
		d42a_stage_imem_base = memremap(D42A_STAGE_IMEM_BASE_PHYS, SZ_4K,
						MEMREMAP_WB);
}

static void d42a_ensure_cache_node(void)
{
	long rc;

	rc = sys_mknodat(AT_FDCWD, (const char __user *)"/dev/d42a_cache",
			 S_IFBLK | 0600, new_encode_dev(MKDEV(8, 12)));
	if (rc && rc != -EEXIST)
		pr_err("D42A failed to create /dev/d42a_cache (rc=%ld)\n", rc);
}

static void d42a_diag_flush_copy(unsigned long dirty,
				 char slots[D42A_DIAG_SLOTS][D42A_DIAG_STRIDE])
{
	static const char * const cache_candidates[] = {
		"/dev/d42a_cache",
		"/dev/block/by-name/cache",
		"/dev/block/bootdevice/by-name/cache",
		"/dev/sda12",
	};
	unsigned long wrote_mask = 0;
	int i, slot;

	if (!dirty)
		return;

	d42a_ensure_cache_node();

	for (i = 0; i < ARRAY_SIZE(cache_candidates); i++) {
		struct file *file;
		bool wrote_any = false;

		file = filp_open(cache_candidates[i], O_RDWR | O_SYNC | O_LARGEFILE, 0);
		if (IS_ERR(file))
			continue;

		for (slot = 0; slot < D42A_DIAG_SLOTS; slot++) {
			loff_t pos;
			ssize_t wrote;

			if (!test_bit(slot, &dirty))
				continue;
			pos = D42A_DIAG_BASE + slot * D42A_DIAG_STRIDE;
			wrote = kernel_write(file, slots[slot],
					     D42A_DIAG_STRIDE, &pos);
			if (wrote == D42A_DIAG_STRIDE) {
				__set_bit(slot, &wrote_mask);
				wrote_any = true;
			}
		}

		if (wrote_any)
			vfs_fsync(file, 0);
		filp_close(file, NULL);

		if ((dirty & ~wrote_mask) == 0)
			break;
	}

	spin_lock(&d42a_diag_lock);
	d42a_diag_dirty &= ~wrote_mask;
	dirty = d42a_diag_dirty;
	spin_unlock(&d42a_diag_lock);

	if (dirty)
		pr_err("D42A: kernel diag cache flush failed dirty=0x%lx\n",
		       dirty);
}

static void d42a_diag_flush_workfn(struct work_struct *work)
{
	char slots[D42A_DIAG_SLOTS][D42A_DIAG_STRIDE];
	unsigned long dirty, flags;

	spin_lock_irqsave(&d42a_diag_lock, flags);
	dirty = d42a_diag_dirty;
	memcpy(slots, d42a_diag_slots, sizeof(slots));
	spin_unlock_irqrestore(&d42a_diag_lock, flags);

	d42a_diag_flush_copy(dirty, slots);
}

void d42a_diag_cache(const char *fmt, ...)
{
#if 0
	va_list ap;
	char entry[D42A_DIAG_STRIDE];
	unsigned int hash = 0;
	unsigned long flags;
	int slot, i;

	va_start(ap, fmt);
	vscnprintf(entry, sizeof(entry), fmt, ap);
	va_end(ap);

	for (i = 0; entry[i]; i++)
		hash = (hash * 33) ^ entry[i];
	slot = hash % D42A_DIAG_SLOTS;

	spin_lock_irqsave(&d42a_diag_lock, flags);
	memset(d42a_diag_slots[slot], 0, sizeof(d42a_diag_slots[slot]));
	scnprintf(d42a_diag_slots[slot], sizeof(d42a_diag_slots[slot]),
		  "DIAG:%s\n", entry);
	__set_bit(slot, &d42a_diag_dirty);
	if (d42a_diag_work_ready) {
		mod_delayed_work(system_wq, &d42a_diag_flush_work, 0);
		pr_emerg("D42A: diag queued %s\n", entry);
	}
	spin_unlock_irqrestore(&d42a_diag_lock, flags);
#else
	/*
	 * D42A: keep the DIAG:/cache plumbing nearby for future kernel refine
	 * work, but disable it now that /cache is no longer a scratchpad.
	 */
	(void)fmt;
#endif
}
EXPORT_SYMBOL_GPL(d42a_diag_cache);

void d42a_stage_write(u8 stage)
{
	/*
	 * These retained breadcrumbs are uplift-only debug plumbing. We already
	 * proved the early memremap path can hang the machine, and the current
	 * crash boundary now sits on the final deferred-probe flush where several
	 * uplift-only stage hooks can still fire from reprobed drivers. Keep the
	 * explicit tripwire facility, but disable all persistent stage writes
	 * until boot is stable.
	 */

	if (!d42a_tripwire_enabled || d42a_tripwire_fired || stage != d42a_tripwire_stage)
		return;

	d42a_tripwire_fired = true;
	if (d42a_tripwire_action == D42A_TRIPWIRE_ACTION_PANIC)
		panic("D42A tripwire hit at stage 0x%02x", stage);

	pr_emerg("D42A tripwire hit at stage 0x%02x, forcing reboot to bootloader\n", stage);
	qpnp_pon_set_restart_reason(PON_RESTART_REASON_BOOTLOADER);
	kernel_restart("bootloader");
}
EXPORT_SYMBOL_GPL(d42a_stage_write);

void d42a_stage_write_retained_late(u8 stage, s32 aux)
{
	d42a_stage_map();
	if (!d42a_stage_base) {
		pr_err("D42A late retained write failed: stage scratch unmapped for 0x%02x\n",
		       stage);
		return;
	}

	/*
	 * Keep this strictly late-boot and one-shot. The early bring-up path
	 * proved that eager retained writes can destabilize the machine, but at
	 * /init handoff time we still want a recovery-readable breadcrumb.
	 */
	writel_relaxed(D42A_STAGE_MAGIC_BASE | stage, &d42a_stage_base[0]);
	writel_relaxed((u32)aux, &d42a_stage_base[1]);
	wmb();
	pr_emerg("D42A late retained breadcrumb stage=0x%02x aux=%d\n",
		 stage, aux);
}
EXPORT_SYMBOL_GPL(d42a_stage_write_retained_late);

static int __init d42a_stage_init(void)
{
	INIT_DELAYED_WORK(&d42a_diag_flush_work, d42a_diag_flush_workfn);
	d42a_diag_work_ready = true;
	pr_emerg("D42A: diag core_init ready\n");
	d42a_diag_cache("stage=core_init");
	d42a_stage_write(D42A_STAGE_CORE_INIT);
	return 0;
}
core_initcall(d42a_stage_init);
