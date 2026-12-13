/*
 * Copyright (c) 2026 Womier SK75 / Rainy 75 ZMK contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Telink B91 (TLSR9511) Private 2M (2 Mbps GFSK) hardware radio driver
 * for the Evision / SK75 / Rainy 75 2.4 GHz USB dongle.
 */

#ifndef RAINY75_RF24G_RADIO_B91_H_
#define RAINY75_RF24G_RADIO_B91_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef void (*rf24g_rx_cb_t)(const uint8_t *rx_pkt, size_t len);
typedef void (*rf24g_timeout_cb_t)(void);

/* DLM-resident active flag: checked inline by RAM-resident openll rf_isr
 * without any XIP flash fetch. */
extern volatile bool rf24g_radio_active_flag;

/* True while the 2.4 GHz driver owns B91 RF IRQ 15 (inline, zero flash fetch) */
static inline bool rf24g_radio_is_active(void)
{
	return rf24g_radio_active_flag;
}

/* RAM-resident RF IRQ 15 handler when 2.4 GHz mode is active */
void rf24g_radio_isr(void);

/* Configure B91 RF baseband/modem/DMA into Telink Private 2M mode and take RF IRQ */
void rf24g_radio_enter(rf24g_rx_cb_t rx_cb, rf24g_timeout_cb_t timeout_cb);

/* Stop Private 2M radio, restore saved BLE registers, and release RF IRQ */
void rf24g_radio_exit(void);

/* Abort a stuck TX/RX FSM cycle (used by tx_in_flight watchdog) */
void rf24g_radio_abort_tx(void);

/* Program 5-byte Pipe 0 Access Code */
void rf24g_radio_set_access_code(uint32_t ac_lo4, uint8_t ac_b4);

/* Trigger immediate STX2RX on channel offset (2400 + chn_offset MHz) */
void rf24g_radio_start_stx2rx(const uint8_t *tx_frame, size_t len, uint8_t chn_offset);

/* Program factory 24 MHz XTAL load-cap trim (read from flash 0xFE000,
 * matching Stock SK75 ILM 0x3820..0x3858: analog 0x8A[5:0]). Pass 0xFF to skip. */
void rf24g_radio_apply_xtal_cap(uint8_t cap_val);
uint8_t rf24g_radio_read_xtal_cap_reg(void);

/* Cumulative TX, RX OK, CRC error, and RX timeout counts (diagnostics) */
void rf24g_radio_get_rx_stats(uint32_t *ok_cnt, uint32_t *crc_err_cnt);
void rf24g_radio_get_diag(uint32_t *tx_cnt, uint32_t *rx_ok, uint32_t *rx_crc,
			  uint32_t *rx_to, uint32_t *crc_init_reg, uint8_t *rxtcrcpkt_reg);

#endif /* RAINY75_RF24G_RADIO_B91_H_ */
