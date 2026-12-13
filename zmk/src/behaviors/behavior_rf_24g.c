/*
 * Copyright (c) 2026 Womier SK75 / Rainy 75 ZMK contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * &rf_24g behavior (bound to Fn+F4 when built with --rf24g):
 *   - Short press (< 2 s): toggle 2.4 GHz USB dongle mode ON / OFF
 *   - Long press (>= 2 s, held): start 2.4 GHz dongle pairing (F4 blinks green)
 */

#define DT_DRV_COMPAT rainy_behavior_rf_24g

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <drivers/behavior.h>
#include <zmk/behavior.h>

#include "../rf_24g/zmk_24g.h"

LOG_MODULE_REGISTER(behavior_rf_24g, CONFIG_ZMK_LOG_LEVEL);

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

#define RF24G_PAIR_HOLD_MS 2000

static bool hold_fired;

static void pair_hold_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);
	hold_fired = true;
	LOG_INF("Fn+F4 held >= %d ms -> starting 2.4G dongle pairing", RF24G_PAIR_HOLD_MS);
	rf24g_begin_pairing();
}

static K_WORK_DELAYABLE_DEFINE(pair_hold_work, pair_hold_work_handler);

static int on_rf_24g_pressed(struct zmk_behavior_binding *binding,
			     struct zmk_behavior_binding_event event)
{
	ARG_UNUSED(binding);
	ARG_UNUSED(event);

	hold_fired = false;
	k_work_reschedule(&pair_hold_work, K_MSEC(RF24G_PAIR_HOLD_MS));
	return ZMK_BEHAVIOR_OPAQUE;
}

static int on_rf_24g_released(struct zmk_behavior_binding *binding,
			      struct zmk_behavior_binding_event event)
{
	ARG_UNUSED(binding);
	ARG_UNUSED(event);

	k_work_cancel_delayable(&pair_hold_work);
	if (!hold_fired) {
		rf24g_set_enabled(!rf24g_is_enabled());
	}
	return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api behavior_rf_24g_api = {
	.binding_pressed = on_rf_24g_pressed,
	.binding_released = on_rf_24g_released,
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
	.get_parameter_metadata = zmk_behavior_get_empty_param_metadata,
#endif
};

BEHAVIOR_DT_INST_DEFINE(0, NULL, NULL, NULL, NULL, POST_KERNEL,
			CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &behavior_rf_24g_api);

#endif /* DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT) */
