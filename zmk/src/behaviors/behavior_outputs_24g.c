/*
 * Copyright (c) 2026 Womier SK75 / Rainy 75 ZMK contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Extended &out ("Output Selection") behavior for --rf24g builds.
 * Replaces zmk,behavior-outputs via devicetree compatible override (zero patches
 * to zmk-src) so ZMK Studio exposes "2.4GHz Output" alongside Toggle/USB/BLE
 * and OUT_TOG cycles USB -> 2.4 GHz (with live dongle probe) -> BLE -> USB.
 */

#define DT_DRV_COMPAT rainy_behavior_outputs_24g

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/logging/log.h>
#include <drivers/behavior.h>

#include <dt-bindings/zmk/outputs.h>
#include <zmk/behavior.h>
#include <zmk/endpoints.h>

#include "rf_24g/zmk_24g.h"

LOG_MODULE_DECLARE(rf_24g, CONFIG_ZMK_LOG_LEVEL);

#define OUT_24G 3

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)

static const struct behavior_parameter_value_metadata std_values[] = {
	{
		.value = OUT_TOG,
		.display_name = "Toggle Outputs",
		.type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
	},
#if IS_ENABLED(CONFIG_ZMK_USB)
	{
		.value = OUT_USB,
		.display_name = "USB Output",
		.type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
	},
#endif
#if IS_ENABLED(CONFIG_ZMK_BLE)
	{
		.value = OUT_BLE,
		.display_name = "BLE Output",
		.type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
	},
#endif
	{
		.value = OUT_24G,
		.display_name = "2.4GHz Output",
		.type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
	},
};

static const struct behavior_parameter_metadata_set std_set = {
	.param1_values = std_values,
	.param1_values_len = ARRAY_SIZE(std_values),
};

static const struct behavior_parameter_metadata metadata = {
	.sets_len = 1,
	.sets = &std_set,
};

#endif /* IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA) */

static int on_keymap_binding_pressed(struct zmk_behavior_binding *binding,
				     struct zmk_behavior_binding_event event)
{
	ARG_UNUSED(event);

	switch (binding->param1) {
	case OUT_TOG:
		return rf24g_cycle_output();
	case OUT_USB:
		return zmk_endpoint_set_preferred_transport(ZMK_TRANSPORT_USB);
	case OUT_BLE:
		return zmk_endpoint_set_preferred_transport(ZMK_TRANSPORT_BLE);
	case OUT_24G:
		return rf24g_set_enabled(true);
	default:
		LOG_ERR("Unknown output command: %d", binding->param1);
		return -ENOTSUP;
	}
}

static const struct behavior_driver_api behavior_outputs_24g_driver_api = {
	.binding_pressed = on_keymap_binding_pressed,
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
	.parameter_metadata = &metadata,
#endif
};

BEHAVIOR_DT_INST_DEFINE(0, NULL, NULL, NULL, NULL, POST_KERNEL,
			CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
			&behavior_outputs_24g_driver_api);

#endif /* DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT) */
