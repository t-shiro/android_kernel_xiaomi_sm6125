/* Copyright © 2020, The Lenovo. All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 and
 * only version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

#ifndef __LE_CHARGER_H__
#define __LE_CHARGER_H__
enum pd_active_voltage {
	PD_ACTIVE_NONE,
	PD_ACTIVE_5V,
	PD_ACTIVE_7V,
	PD_ACTIVE_9V,
};

int le_charger_pogo_en_set(int enable);
int le_charger_is_pogo_charging(void);
int le_charger_get_typec_cc_orientation(void);
int le_charger_get_typec_mode(void);
int le_charger_get_typec_power_role(void);
int le_charger_force_vbus_voltage(int voltage_mv);
int le_charger_get_charger_health(void);
void le_charger_notify_device_mode(bool enable);
#endif
