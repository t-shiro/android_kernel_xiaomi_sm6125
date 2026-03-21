// SPDX-License-Identifier: GPL-2.0

#include <linux/d42a_stage.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/input/qpnp-power-on.h>
#include <linux/reboot.h>
#include <linux/module.h>
#include <linux/string.h>

#define D42A_STAGE_PHYS_ADDR	0xA0000000ULL
#define D42A_STAGE_MAGIC_BASE	0x002AD400U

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

static int __init d42a_stage_init(void)
{
	d42a_stage_write(D42A_STAGE_CORE_INIT);
	return 0;
}
core_initcall(d42a_stage_init);
