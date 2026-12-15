/*
 * Copyright (c) 2026 Womier SK75 / Rainy 75 ZMK contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * ZMK 2.4 GHz wireless transport (1000 Hz / Evision dongle 320F:5088).
 */

#ifndef RAINY75_RF24G_ZMK_24G_H_
#define RAINY75_RF24G_ZMK_24G_H_

#include <stdbool.h>
#include <stdint.h>

/* Enable or disable 2.4 GHz dongle mode (pauses/restores BLE radio cleanly) */
int rf24g_set_enabled(bool enable);
bool rf24g_is_enabled(void);

/* Cycle active output across configured transports: USB -> 2.4 GHz -> BLE -> USB.
 * Used by &out OUT_TOG (Fn+Home). */
int rf24g_cycle_output(void);

/* Start pairing with an Evision 2.4 GHz dongle (access code 0x4A5B6C71:55) */
int rf24g_begin_pairing(void);

/* Manually set/override a known 32-bit pair_id (e.g. dumped from stock 0x0FB000) */
int rf24g_set_pair_id(uint32_t pair_id);
uint32_t rf24g_get_pair_id(void);
uint8_t rf24g_get_hid_leds(void);

#endif /* RAINY75_RF24G_ZMK_24G_H_ */
