// SPDX-License-Identifier: GPL-2.0

#define pr_fmt(fmt) "d42a_stage: " fmt

#include <linux/d42a_stage.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/input/qpnp-power-on.h>
#include <linux/reboot.h>
#include <linux/module.h>
#include <linux/string.h>

#define D42A_STAGE_PHYS_ADDR	0xA0000000ULL
#define D42A_STAGE_MAGIC_BASE	0x002AD400U

static u32 *d42a_stage_base;
static u8 d42a_tripwire_stage;
static bool d42a_tripwire_enabled;
static bool d42a_tripwire_fired;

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

static void d42a_stage_map(void)
{
	if (!d42a_stage_base)
		d42a_stage_base = memremap(D42A_STAGE_PHYS_ADDR, SZ_4K, MEMREMAP_WB);
}

void d42a_diag_cache(const char *fmt, ...)
{
	/*
	 * Keep the interface available for uplift-only diagnostic callsites, but
	 * leave it inert until it is wired to a real retained sink again.
	 */
	(void)fmt;
}
EXPORT_SYMBOL_GPL(d42a_diag_cache);

void d42a_stage_write(u8 stage)
{
	/*
	 * Normal d42a builds leave CONFIG_D42A_STAGE_MARKER disabled, so most
	 * call sites compile away through the header stubs. When the option is
	 * re-enabled for targeted boot-debug, keep this path limited to the
	 * explicit tripwire trigger instead of reviving the old eager retained
	 * breadcrumb writes that proved fragile during bring-up.
	 */

	if (!d42a_tripwire_enabled || d42a_tripwire_fired || stage != d42a_tripwire_stage)
		return;

	d42a_tripwire_fired = true;
	if (d42a_tripwire_action == D42A_TRIPWIRE_ACTION_PANIC)
		panic("d42a_stage: tripwire hit at stage 0x%02x", stage);

	pr_emerg("tripwire hit at stage 0x%02x, forcing reboot to bootloader\n", stage);
	qpnp_pon_set_restart_reason(PON_RESTART_REASON_BOOTLOADER);
	kernel_restart("bootloader");
}
EXPORT_SYMBOL_GPL(d42a_stage_write);

void d42a_stage_write_retained_late(u8 stage, s32 aux)
{
	d42a_stage_map();
	if (!d42a_stage_base) {
		pr_err("late retained write failed: stage scratch unmapped for 0x%02x\n",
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
	pr_emerg("late retained breadcrumb stage=0x%02x aux=%d\n",
		 stage, aux);
}
EXPORT_SYMBOL_GPL(d42a_stage_write_retained_late);

static int __init d42a_stage_init(void)
{
	d42a_stage_write(D42A_STAGE_CORE_INIT);
	return 0;
}
core_initcall(d42a_stage_init);
