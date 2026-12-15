/*
 * Copyright (c) 2026 Womier SK75 / Rainy 75 ZMK contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * ZMK integration for the Evision / SK75 / Rainy 75 2.4 GHz USB dongle
 * (1000 Hz polling, zero proprietary blobs, zero patches to upstream zmk-src).
 */

#include "zmk_24g.h"
#include "proto.h"
#include "radio_b91.h"

#include <string.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/atomic.h>

#if IS_ENABLED(CONFIG_BT)
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#endif

#include <zmk/event_manager.h>
#include <zmk/events/keycode_state_changed.h>
#include <zmk/hid.h>
#include <zmk/hid_indicators.h>
#include <zmk/endpoints.h>
#if IS_ENABLED(CONFIG_ZMK_BLE)
#include <zmk/ble.h>
#endif
#if IS_ENABLED(CONFIG_ZMK_USB)
#include <zmk/usb.h>
#endif

#include "b91_mac.h"
#if IS_ENABLED(CONFIG_BT_HCI_B91_CTLR_OPEN)
#include "ll_adv.h"
#include "ll_radio.h"
#include "ll_conn.h"
#endif
#if IS_ENABLED(CONFIG_RAINY_RGB)
#include "rainy_rgb/ble_status.h"
#include "rainy_rgb/engine.h"
#include "rainy_rgb/overlay.h"
#endif
#if IS_ENABLED(CONFIG_RAINY75_CONFIG)
#include "config/cfg_registry.h"
#endif

LOG_MODULE_REGISTER(rf_24g, CONFIG_ZMK_LOG_LEVEL);

/* hal_telink flash.c (read-only MAC fetch from 0xFF000) */
extern void flash_read_page(unsigned long addr, unsigned long len, unsigned char *buf);

/* Compile-time guard for ZMK HID keyboard report layout */
#if IS_ENABLED(CONFIG_ZMK_HID_REPORT_TYPE_HKRO)
BUILD_ASSERT(sizeof(((struct zmk_hid_keyboard_report_body *)0)->keys) >= 6u,
	     "rf_24g HKRO sync expects at least 6 boot key slots");
#define RF24G_KBD_STATE_LEN 8u
#elif IS_ENABLED(CONFIG_ZMK_HID_REPORT_TYPE_NKRO)
BUILD_ASSERT(sizeof(((struct zmk_hid_keyboard_report_body *)0)->keys) >= 15u,
	     "rf_24g NKRO sync expects at least 15 bitmap bytes");
#define RF24G_KBD_STATE_LEN 15u
#else
#error "rf_24g requires CONFIG_ZMK_HID_REPORT_TYPE_HKRO or CONFIG_ZMK_HID_REPORT_TYPE_NKRO"
#endif

/* Watchdog threshold: STX2RX + 400 us RX wait finishes in < 1 ms */
#define RF24G_TX_WATCHDOG_MS 3u

/* Wait long enough at boot for USB enumeration (~0.15-0.5 s) so USB-Safe-Boot
 * reliably detects a connected USB host before auto-restoring 2.4 GHz mode,
 * while keeping wake-up from deep sleep responsive. */
#define RF24G_BOOT_RESTORE_DELAY_MS 1500u

/* Keep-alive / LED poll interval in idle ms (matches Stock XIP 0x200118AA: > 9 ticks = 10 ms) */
#define RF24G_IDLE_POLL_MS 10u

/* Factory 24 MHz XTAL calibration cap flash address (read-only, Stock ILM 0x3820) */
#define B91_XTAL_CAP_FLASH_ADDR 0xFE000UL

static struct rf24g_state g_state;
static bool g_enabled;
static bool g_restore_enabled;
static int8_t g_persisted_enabled = -1;
static uint32_t g_idle_ticks;
static uint8_t g_tx_flight_ticks;
static uint8_t g_xtal_cap_byte = 0xFFu;
static uint16_t g_rx_ch_mask;

/* Last ACK-confirmed HID state vs. last enqueued HID state (prevents stuck keys) */
static uint8_t g_acked_kbd[RF24G_KBD_STATE_LEN];
static uint8_t g_queued_kbd[RF24G_KBD_STATE_LEN];
static uint16_t g_acked_cons_usage;
static uint16_t g_queued_cons_usage;

/* Lock-free 2-slot SPSC RX double buffer (ISR producer -> workqueue consumer) */
#define RF24G_RX_SLOTS 2u
static uint8_t g_rx_slots[RF24G_RX_SLOTS][64];
static size_t g_rx_slot_len[RF24G_RX_SLOTS];
static atomic_t g_rx_wr = ATOMIC_INIT(0);
static atomic_t g_rx_rd = ATOMIC_INIT(0);
static atomic_t g_timeout_pending = ATOMIC_INIT(0);

static struct k_work_delayable rf24g_tick_work;
static struct k_work_delayable rf24g_restore_work;
static struct k_work rf24g_rx_work;
static struct k_work rf24g_report_work;

/* Notify rainy_rgb overlay of 2.4 GHz mode / pairing / CapsLock LED state */
static void update_rgb_status(void)
{
#if IS_ENABLED(CONFIG_RAINY_RGB)
	uint8_t st = RRGB_RF24G_OFF;
	if (g_enabled) {
		st = (g_state.mode == RF24G_MODE_PAIRING) ?
		     RRGB_RF24G_PAIRING : RRGB_RF24G_ACTIVE;
	}
	rrgb_overlay_set_rf24g(st, rrgb_now());
#endif
}

static void update_rgb_caps(uint8_t hid_leds)
{
#if IS_ENABLED(CONFIG_RAINY_RGB)
	/* HID LED bitmask: bit 0 = NumLock, bit 1 = CapsLock, bit 2 = ScrollLock */
	rrgb_overlay_set_caps((hid_leds & 0x02u) != 0u);
#else
	ARG_UNUSED(hid_leds);
#endif
}

/* Persist 32-bit pair_id ("rf24g/pair_id") and enabled flag ("rf24g/enabled") */
static int rf24g_settings_set(const char *name, size_t len,
			      settings_read_cb read_cb, void *cb_arg)
{
	if (strcmp(name, "pair_id") == 0 && len == sizeof(uint32_t)) {
		uint32_t id = 0;
		int rc = read_cb(cb_arg, &id, sizeof(id));
		if (rc == sizeof(id)) {
			g_state.pair_id = id;
			if (id != 0u && id != 0xFFFFFFFFu && g_state.mode == RF24G_MODE_IDLE) {
				g_state.mode = RF24G_MODE_NORMAL;
			}
			LOG_INF("Loaded 2.4G pair_id=0x%08x", id);
			return 0;
		}
		return rc < 0 ? rc : -EIO;
	}
	if (strcmp(name, "enabled") == 0 && len == sizeof(uint8_t)) {
		uint8_t en = 0;
		int rc = read_cb(cb_arg, &en, sizeof(en));
		if (rc == sizeof(en)) {
			g_persisted_enabled = (en != 0u) ? 1 : 0;
			g_restore_enabled = (en != 0u);
			LOG_INF("Loaded 2.4G enabled=%u", (unsigned int)en);
			return 0;
		}
		return rc < 0 ? rc : -EIO;
	}
	return -ENOENT;
}

static void persist_enabled_state(bool enable)
{
	int8_t want = enable ? 1 : 0;

	if (g_persisted_enabled == want) {
		return;
	}
	uint8_t en = enable ? 1u : 0u;
	if (settings_save_one("rf24g/enabled", &en, sizeof(en)) == 0) {
		g_persisted_enabled = want;
	}
}

static int rf24g_settings_commit(void)
{
	if (g_restore_enabled && !g_enabled) {
		/* Defer until USB enumeration settles so USB-Safe-Boot works */
		k_work_reschedule(&rf24g_restore_work, K_MSEC(RF24G_BOOT_RESTORE_DELAY_MS));
	}
	return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(rf24g, "rf24g", NULL, rf24g_settings_set,
			       rf24g_settings_commit, NULL);

static void apply_access_code(void)
{
	if (g_state.mode == RF24G_MODE_PAIRING) {
		rf24g_radio_set_access_code(RF24G_PAIR_AC_LO4, RF24G_PAIR_AC_B4);
	} else {
		uint32_t lo4 = 0;
		uint8_t b4 = 0;
		rf24g_access_code_normal(g_state.pair_id, &lo4, &b4);
		rf24g_radio_set_access_code(lo4, b4);
	}
}

static void kick_tx_if_idle(bool allow_poll)
{
	if (!g_enabled || g_state.tx_in_flight) {
		return;
	}
	if (rf24g_prepare_tx(&g_state, allow_poll)) {
		g_tx_flight_ticks = 0;
		apply_access_code();
		uint8_t chn = rf24g_channel_freq_offset(g_state.ch_idx);
		rf24g_radio_start_stx2rx(g_state.tx_buf, g_state.tx_len, chn);
	}
}

/* Sync current ZMK keyboard & consumer HID reports into the 2.4 GHz TX queue.
 * When force_resync is true (after retry-drop or pairing), enqueue the full
 * current HID state regardless of the previous queue cache so no key sticks. */
static void rf24g_sync_hid_reports(bool force_resync)
{
	if (!g_enabled || g_state.mode != RF24G_MODE_NORMAL) {
		return;
	}

	bool queued = false;
	struct zmk_hid_keyboard_report *rpt = zmk_hid_get_keyboard_report();
	if (rpt) {
		uint8_t kbd_cur[RF24G_KBD_STATE_LEN] = {0};
		uint8_t rpt_type;
#if IS_ENABLED(CONFIG_ZMK_HID_REPORT_TYPE_HKRO)
		kbd_cur[0] = rpt->body.modifiers;
		memcpy(&kbd_cur[2], rpt->body.keys, 6u);
		rpt_type = RF24G_RPT_KEYBOARD;
#elif IS_ENABLED(CONFIG_ZMK_HID_REPORT_TYPE_NKRO)
		memcpy(kbd_cur, rpt->body.keys, 15u);
		rpt_type = RF24G_RPT_NKRO;
#endif
		if (force_resync || memcmp(kbd_cur, g_queued_kbd, sizeof(kbd_cur)) != 0) {
			if (rf24g_enqueue(&g_state, rpt_type, kbd_cur, sizeof(kbd_cur))) {
				memcpy(g_queued_kbd, kbd_cur, sizeof(kbd_cur));
				queued = true;
			}
		}
	}

	struct zmk_hid_consumer_report *crpt = zmk_hid_get_consumer_report();
	if (crpt) {
		uint16_t code = crpt->body.keys[0];
		if (force_resync || code != g_queued_cons_usage) {
			uint8_t cbuf[2] = {
				(uint8_t)(code & 0xFFu),
				(uint8_t)((code >> 8) & 0xFFu),
			};
			if (rf24g_enqueue(&g_state, RF24G_RPT_CONSUMER, cbuf, 2u)) {
				g_queued_cons_usage = code;
				queued = true;
			}
		}
	}

	if (queued) {
		g_idle_ticks = 0;
		kick_tx_if_idle(false);
	}
}

static void rf24g_report_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);
	if (!g_enabled) {
		return;
	}
	rf24g_sync_hid_reports(false);
}

static void rf24g_restore_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);
	if (!g_restore_enabled || g_enabled) {
		return;
	}
	g_restore_enabled = false;
#if IS_ENABLED(CONFIG_ZMK_USB)
	/* USB-Safe-Boot: when a USB host is connected/configured at boot, keep
	 * the keyboard in USB/BLE mode so power-cycling on USB ALWAYS guarantees
	 * USB HID + CDC-ACM (mcumgr / restore_stock.sh) recovery. */
	if (zmk_usb_is_hid_ready() || zmk_usb_get_status() == USB_DC_CONFIGURED) {
		LOG_INF("USB host active at boot — USB-Safe-Boot skipping 2.4G auto-restore");
		return;
	}
#endif
	LOG_INF("Restoring 2.4G mode after boot/deep-sleep");
	rf24g_set_enabled(true);
}

/* ISR callbacks from radio_b91.c — copy into SPSC double buffer and defer */
static void on_radio_rx_isr(const uint8_t *rx_pkt, size_t len)
{
	atomic_val_t wr = atomic_get(&g_rx_wr);
	atomic_val_t rd = atomic_get(&g_rx_rd);

	if ((uint32_t)(wr - rd) < RF24G_RX_SLOTS) {
		uint32_t idx = (uint32_t)wr & (RF24G_RX_SLOTS - 1u);
		size_t n = len > sizeof(g_rx_slots[0]) ? sizeof(g_rx_slots[0]) : len;
		memcpy(g_rx_slots[idx], rx_pkt, n);
		g_rx_slot_len[idx] = n;
		atomic_set(&g_rx_wr, wr + 1);
	}
	k_work_submit(&rf24g_rx_work);
}

static void on_radio_timeout_isr(void)
{
	atomic_set(&g_timeout_pending, 1);
	k_work_submit(&rf24g_rx_work);
}

static void commit_acked_report(const struct rf24g_queue_entry *e)
{
	if ((e->report_type == RF24G_RPT_KEYBOARD || e->report_type == RF24G_RPT_NKRO) &&
	    e->len == RF24G_KBD_STATE_LEN) {
		memcpy(g_acked_kbd, e->data, RF24G_KBD_STATE_LEN);
	} else if (e->report_type == RF24G_RPT_CONSUMER && e->len >= 2u) {
		g_acked_cons_usage = (uint16_t)e->data[0] | ((uint16_t)e->data[1] << 8);
	}
}

static void rf24g_rx_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	if (!g_enabled) {
		return;
	}

	while (atomic_get(&g_rx_rd) != atomic_get(&g_rx_wr)) {
		atomic_val_t rd = atomic_get(&g_rx_rd);
		uint32_t idx = (uint32_t)rd & (RF24G_RX_SLOTS - 1u);
		uint8_t local_rx[64];
		size_t local_len = g_rx_slot_len[idx];

		if (local_len > sizeof(local_rx)) {
			local_len = sizeof(local_rx);
		}
		memcpy(local_rx, g_rx_slots[idx], local_len);
		atomic_set(&g_rx_rd, rd + 1);

		struct rf24g_queue_entry ack_candidate = g_state.pending_entry;
		struct rf24g_rx_result res;
		bool changed = rf24g_on_rx(&g_state, local_rx, local_len, &res);

		g_tx_flight_ticks = 0;

		if (res.kind == RF24G_RX_SHORT_ACK || res.kind == RF24G_RX_LONG_CMD) {
			g_rx_ch_mask |= (uint16_t)(1u << (g_state.ch_idx & 0x0Fu));
			g_idle_ticks = 0;
		}

		if (res.acked) {
			commit_acked_report(&ack_candidate);
		}

		if (changed && res.kind == RF24G_RX_PAIR_ACK) {
			LOG_INF("2.4G paired! pair_id=0x%08x dev=0x%08x extra=0x%02x",
				res.pair_id, g_state.device_id, (unsigned int)res.pair_extra);
			settings_save_one("rf24g/pair_id", &res.pair_id, sizeof(res.pair_id));
			apply_access_code();
			update_rgb_status();
		} else if (changed && res.kind == RF24G_RX_SHORT_ACK) {
			LOG_DBG("2.4G HID LEDs=0x%02x", res.hid_leds);
			update_rgb_caps(res.hid_leds);
		}

		if (g_state.resync_needed) {
			g_state.resync_needed = false;
			rf24g_sync_hid_reports(true);
		} else {
			/* Immediately drain next queued report at 1000 Hz */
			kick_tx_if_idle(false);
		}
	}

	if (atomic_cas(&g_timeout_pending, 1, 0)) {
		g_tx_flight_ticks = 0;
		rf24g_on_timeout(&g_state);
		if (g_state.resync_needed) {
			g_state.resync_needed = false;
			rf24g_sync_hid_reports(true);
		} else if (g_state.mode == RF24G_MODE_NORMAL) {
			/* Immediately retransmit pending HID/POLL frame on timeout
			 * (matches Stock ILM 0x3044 -> XIP 0x20011598 -> 0x200111C8) */
			kick_tx_if_idle(false);
		}
	}
}

/* 1 ms (1000 Hz) pacing loop while 2.4 GHz transport is active */
static void rf24g_tick_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	if (!g_enabled) {
		return;
	}

	/* Watchdog for lost RF IRQ: recover if tx_in_flight exceeds ~3 ms */
	if (g_state.tx_in_flight) {
		g_tx_flight_ticks++;
		if (g_tx_flight_ticks >= RF24G_TX_WATCHDOG_MS) {
			LOG_WRN("2.4G tx_in_flight watchdog (%u ms), resetting FSM",
				(unsigned int)g_tx_flight_ticks);
			rf24g_radio_abort_tx();
			g_tx_flight_ticks = 0;
			rf24g_on_timeout(&g_state);
		}
	} else {
		g_tx_flight_ticks = 0;
	}

	bool force_resync = g_state.resync_needed;
	if (force_resync) {
		g_state.resync_needed = false;
	}
	rf24g_sync_hid_reports(force_resync);

	/* Keep-alive / LED poll every 10 ms when idle (Stock XIP 0x200118AA) */
	bool allow_poll = false;
	if (!g_state.tx_in_flight && !g_state.has_pending_frame &&
	    rf24g_queue_count(&g_state) == 0u) {
		g_idle_ticks++;
		if (g_idle_ticks >= RF24G_IDLE_POLL_MS) {
			g_idle_ticks = 0;
			allow_poll = true;
		}
	} else {
		g_idle_ticks = 0;
	}
	kick_tx_if_idle(allow_poll);

	k_work_reschedule(&rf24g_tick_work, K_MSEC(1));
}

#if IS_ENABLED(CONFIG_BT)
static void disconnect_ble_cb(struct bt_conn *conn, void *data)
{
	bool *had_conn = (bool *)data;

	if (had_conn) {
		*had_conn = true;
	}
	(void)bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
}

static void quiesce_ble_host(void)
{
	bool had_conn = false;

	/* Do NOT call bt_le_adv_stop() here: ZMK (ble.c) caches its own
	 * advertising_status (ZMK_ADV_CONN) and has no ZMK_ADV_CONN -> ZMK_ADV_CONN
	 * transition in update_advertising(), so stopping advertising behind ZMK's
	 * back permanently kills BLE advertising until reboot. Instead,
	 * ll_radio_pause() -> ll_adv_on_radio_pause() transparently pauses and
	 * resumes OpenLL advertising while keeping ZMK/Zephyr/OpenLL in sync. */
	bt_conn_foreach(BT_CONN_TYPE_LE, disconnect_ble_cb, &had_conn);
	if (had_conn) {
#if IS_ENABLED(CONFIG_BT_HCI_B91_CTLR_OPEN)
		/* Wait up to 100 ms for graceful LL_TERMINATE_IND completion before
		 * ll_radio_pause() forces ll_conn_end_all(0x16). */
		for (int i = 0; i < 10 && ll_conn_count() > 0u; i++) {
			k_msleep(10);
		}
#else
		k_msleep(20);
#endif
	}
}
#endif /* CONFIG_BT */

int rf24g_set_enabled(bool enable)
{
	if (enable == g_enabled) {
		return 0;
	}

	if (enable) {
		LOG_INF("Switching radio to 2.4 GHz dongle mode (1000 Hz)");
		g_restore_enabled = false;
		k_work_cancel_delayable(&rf24g_restore_work);
		/* Stop BLE advertising/connections and pause openll before taking radio */
#if IS_ENABLED(CONFIG_BT)
		quiesce_ble_host();
#endif
#if IS_ENABLED(CONFIG_BT_HCI_B91_CTLR_OPEN)
		ll_radio_pause();
#endif
		/* If unpaired, automatically enter pairing mode */
		if (g_state.mode == RF24G_MODE_IDLE) {
			rf24g_start_pairing(&g_state, true);
		}
		memset(g_acked_kbd, 0, sizeof(g_acked_kbd));
		memset(g_queued_kbd, 0, sizeof(g_queued_kbd));
		g_acked_cons_usage = 0;
		g_queued_cons_usage = 0;
		g_state.tx_in_flight = false;
		g_state.has_pending_frame = false;
		g_state.retry_cnt = 0;
		g_state.timeout_cnt = 0;
		g_state.hop_cycle_cnt = 0;
		g_state.resync_needed = false;
		g_tx_flight_ticks = 0;
		atomic_set(&g_rx_wr, 0);
		atomic_set(&g_rx_rd, 0);
		atomic_set(&g_timeout_pending, 0);

		g_enabled = true;
		g_idle_ticks = 0;
		g_rx_ch_mask = 0;
		rf24g_radio_enter(on_radio_rx_isr, on_radio_timeout_isr);
		apply_access_code();
		{
			uint32_t crc_init = 0;
			uint8_t rxtcrc = 0;
			uint8_t ana8a = rf24g_radio_read_xtal_cap_reg();
			rf24g_radio_get_diag(NULL, NULL, NULL, NULL, &crc_init, &rxtcrc);
			LOG_INF("2.4G active: mode=%d dev=0x%08x pair=0x%08x xtal=0x%02x(8a=0x%02x) crc=0x%06x rxt=0x%02x",
				(int)g_state.mode, g_state.device_id, g_state.pair_id,
				(unsigned int)g_xtal_cap_byte, (unsigned int)ana8a,
				crc_init, (unsigned int)rxtcrc);
		}
		update_rgb_status();
		k_work_reschedule(&rf24g_tick_work, K_MSEC(1));

		persist_enabled_state(true);
	} else {
		uint32_t tx_c = 0, rx_ok = 0, rx_crc = 0, rx_to = 0;
		rf24g_radio_get_diag(&tx_c, &rx_ok, &rx_crc, &rx_to, NULL, NULL);
		LOG_INF("Leaving 2.4 GHz mode (tx=%u rx_ok=%u rx_crc=%u rx_to=%u ch_mask=0x%04x), restoring BLE/USB",
			tx_c, rx_ok, rx_crc, rx_to, (unsigned int)g_rx_ch_mask);
		g_enabled = false;
		g_restore_enabled = false;
		k_work_cancel_delayable(&rf24g_restore_work);
		k_work_cancel_delayable(&rf24g_tick_work);
		k_work_cancel(&rf24g_report_work);
		rf24g_radio_exit();
		k_work_cancel(&rf24g_rx_work);
		atomic_set(&g_rx_wr, 0);
		atomic_set(&g_rx_rd, 0);
		atomic_set(&g_timeout_pending, 0);
#if IS_ENABLED(CONFIG_BT_HCI_B91_CTLR_OPEN)
		ll_radio_resume();
		LOG_INF("BLE radio resumed (adv_en=%d)", (int)ll_adv_is_enabled());
#endif
		update_rgb_status();
#if IS_ENABLED(CONFIG_ZMK_HID_INDICATORS)
		update_rgb_caps((uint8_t)zmk_hid_indicators_get_current_profile());
#endif

		persist_enabled_state(false);
	}
#if IS_ENABLED(CONFIG_RAINY75_CONFIG)
	cfg_note_change();
#endif
	return 0;
}

bool rf24g_is_enabled(void)
{
	return g_enabled;
}

/* Linker wrap (-Wl,--wrap=zmk_endpoint_send_report): suppress USB/BLE HID
 * output while 2.4 GHz mode owns keystrokes, preventing double-typing over
 * a plugged-in USB cable without mutating persistent preferred_transport. */
int __real_zmk_endpoint_send_report(uint16_t usage_page);
int __wrap_zmk_endpoint_send_report(uint16_t usage_page)
{
	if (g_enabled) {
		return 0;
	}
	return __real_zmk_endpoint_send_report(usage_page);
}

/* Linker wrap (-Wl,--wrap=zmk_endpoint_set_preferred_transport): leave 2.4 GHz
 * mode cleanly on explicit user transport changes (&out OUT_USB / OUT_BLE /
 * &bt_sel_ble), without mistaking passive BLE-disconnect fallbacks (from
 * quiesce_ble_host()!) or USB unplug/replug events for user switches. */
int __real_zmk_endpoint_set_preferred_transport(enum zmk_transport transport);
int __wrap_zmk_endpoint_set_preferred_transport(enum zmk_transport transport)
{
	if (g_enabled) {
		LOG_INF("Explicit transport switch (%d) -> leaving 2.4G mode", (int)transport);
#if IS_ENABLED(CONFIG_RAINY_RGB)
		if (transport == ZMK_TRANSPORT_USB) {
			/* Set output=USB synchronously before leaving 2.4G so F4 lights
			 * orange on the very first frame without racing rrgb_ble_work. */
			rrgb_ble_set_output_ble(false);
		}
#endif
		rf24g_set_enabled(false);
#if IS_ENABLED(CONFIG_RAINY_RGB)
		if (transport == ZMK_TRANSPORT_BLE) {
			rrgb_overlay_clear_rf24g_usb();
		}
#endif
	}
	return __real_zmk_endpoint_set_preferred_transport(transport);
}

static bool usb_host_ready(void)
{
#if IS_ENABLED(CONFIG_ZMK_USB)
	return zmk_usb_is_hid_ready() && zmk_usb_get_status() != USB_DC_SUSPEND;
#else
	return false;
#endif
}

static bool ble_any_paired(void)
{
#if IS_ENABLED(CONFIG_ZMK_BLE)
	return !zmk_ble_active_profile_is_open();
#else
	return false;
#endif
}

static bool rf24g_has_pair(void)
{
	return g_state.pair_id != 0u && g_state.pair_id != 0xFFFFFFFFu;
}

static void switch_to_usb_from_24g(void)
{
#if IS_ENABLED(CONFIG_RAINY_RGB)
	rrgb_ble_set_output_ble(false);
#endif
	rf24g_set_enabled(false);
	(void)__real_zmk_endpoint_set_preferred_transport(ZMK_TRANSPORT_USB);
}

int rf24g_cycle_output(void)
{
	bool usb_ok = usb_host_ready();
	bool rf_ok = rf24g_has_pair();
	bool ble_ok = ble_any_paired();

	/* Deterministic 3-way rotation: USB -> 2.4 GHz -> BLE -> USB
	 * (skips only unconfigured/unpaired modes; no automatic timeout jumps). */
	if (g_enabled) {
		if (ble_ok) {
			LOG_INF("Output cycle: 2.4G -> BLE");
			rf24g_set_enabled(false);
#if IS_ENABLED(CONFIG_RAINY_RGB)
			rrgb_overlay_clear_rf24g_usb();
#endif
			return __real_zmk_endpoint_set_preferred_transport(ZMK_TRANSPORT_BLE);
		}
		if (usb_ok) {
			LOG_INF("Output cycle: 2.4G -> USB");
			switch_to_usb_from_24g();
			return 0;
		}
		return 0;
	}

	bool on_ble = (zmk_endpoint_get_preferred_transport() == ZMK_TRANSPORT_BLE) ||
		      (zmk_endpoint_get_selected().transport == ZMK_TRANSPORT_BLE);

	if (on_ble) {
		if (usb_ok) {
			LOG_INF("Output cycle: BLE -> USB");
#if IS_ENABLED(CONFIG_RAINY_RGB)
			rrgb_overlay_clear_rf24g_usb();
#endif
			return __real_zmk_endpoint_set_preferred_transport(ZMK_TRANSPORT_USB);
		}
		if (rf_ok) {
			LOG_INF("Output cycle: BLE -> 2.4G");
			return rf24g_set_enabled(true);
		}
		return 0;
	}

	/* Currently on USB -> 2.4 GHz (if paired), else BLE (if paired). */
	if (rf_ok) {
		LOG_INF("Output cycle: USB -> 2.4G");
		return rf24g_set_enabled(true);
	}
	if (ble_ok) {
		LOG_INF("Output cycle: USB -> BLE");
		return __real_zmk_endpoint_set_preferred_transport(ZMK_TRANSPORT_BLE);
	}
	LOG_INF("Output cycle: staying on USB (neither 2.4G nor BLE paired)");
	return 0;
}

/* Linker wrap (-Wl,--wrap=zmk_endpoint_toggle_preferred_transport): route any
 * toggle call through our 3-way USB -> 2.4 GHz -> BLE cycle. */
int __real_zmk_endpoint_toggle_preferred_transport(void);
int __wrap_zmk_endpoint_toggle_preferred_transport(void)
{
	return rf24g_cycle_output();
}

int rf24g_begin_pairing(void)
{
	rf24g_start_pairing(&g_state, true);
	if (!g_enabled) {
		rf24g_set_enabled(true);
	} else {
		apply_access_code();
		update_rgb_status();
	}
	LOG_INF("2.4G pairing started (dev_id=0x%08x)", g_state.device_id);
	return 0;
}

int rf24g_set_pair_id(uint32_t pair_id)
{
	g_state.pair_id = pair_id;
	if (pair_id != 0u && pair_id != 0xFFFFFFFFu) {
		g_state.mode = RF24G_MODE_NORMAL;
		settings_save_one("rf24g/pair_id", &pair_id, sizeof(pair_id));
		if (g_enabled) {
			apply_access_code();
			update_rgb_status();
		}
	}
	return 0;
}

uint32_t rf24g_get_pair_id(void)
{
	return g_state.pair_id;
}

uint8_t rf24g_get_hid_leds(void)
{
	return g_state.hid_leds;
}

/* Schedule immediate post-dispatch report sync on keycode events. */
static int rf24g_event_listener(const zmk_event_t *eh)
{
	if (as_zmk_keycode_state_changed(eh)) {
		if (g_enabled && g_state.mode == RF24G_MODE_NORMAL) {
			k_work_submit(&rf24g_report_work);
		}
	}
	return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(rf_24g, rf24g_event_listener);
ZMK_SUBSCRIPTION(rf_24g, zmk_keycode_state_changed);

static int rf24g_sys_init(void)
{
	/* Read MAC directly from B91 flash sector 0xFF000 (read-only, never writes flash) */
	static const uint8_t ff_six[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
	uint8_t mac_pub[6] = {0};

	flash_read_page(B91_MAC_FLASH_ADDR, sizeof(mac_pub), mac_pub);

	/* Read factory 24 MHz XTAL load-cap calibration from 0xFE000 (read-only)
	 * and program analog 0x8A[5:0] (matches Stock SK75 ILM 0x3820..0x3858). */
	flash_read_page(B91_XTAL_CAP_FLASH_ADDR, 1UL, &g_xtal_cap_byte);
	rf24g_radio_apply_xtal_cap(g_xtal_cap_byte);

	uint32_t dev_id;
	if (memcmp(mac_pub, ff_six, sizeof(mac_pub)) != 0) {
		dev_id = ((uint32_t)mac_pub[0]) |
			 ((uint32_t)mac_pub[1] << 8) |
			 ((uint32_t)mac_pub[2] << 16) |
			 0x02000000u;
	} else {
		/* Unprogrammed MAC sector fallback (never write to 0xFF000) */
		dev_id = 0x02534B37u;
	}

	rf24g_state_init(&g_state, dev_id, (uint32_t)CONFIG_RAINY75_RF_24G_DEFAULT_PAIR_ID);
	k_work_init(&rf24g_rx_work, rf24g_rx_work_handler);
	k_work_init(&rf24g_report_work, rf24g_report_work_handler);
	k_work_init_delayable(&rf24g_tick_work, rf24g_tick_handler);
	k_work_init_delayable(&rf24g_restore_work, rf24g_restore_work_handler);

	LOG_INF("2.4G RF module ready (dev_id=0x%08x xtal=0x%02x 8a=0x%02x)",
		g_state.device_id, (unsigned int)g_xtal_cap_byte,
		(unsigned int)rf24g_radio_read_xtal_cap_reg());
	return 0;
}

SYS_INIT(rf24g_sys_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
