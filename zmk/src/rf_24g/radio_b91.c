/*
 * Copyright (c) 2026 Womier SK75 / Rainy 75 ZMK contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Telink B91 (TLSR9511) Private 2M (2 Mbps GFSK) hardware radio driver.
 *
 * Register recipe verified directly from SK75_V0104_ORIGINAL.bin:
 *   - ILM 0x02DA0..0x03002 (rf_24g_init: Private 2M modem + baseband + DMA)
 *   - XIP 0x20017630       (rf_mode_init: analog/modem calibration registers)
 *   - ILM 0x06788..0x068D8 (rf_24g_send_stx2rx: channel, 400 us RX wait, STX2RX)
 *   - ILM 0x03010..0x030A8 (2.4 GHz IRQ 15 handler: RX, TX, RX_TIMEOUT)
 */

#include "radio_b91.h"
#include "proto.h"

#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>

#include "types.h"
#include "rf.h"
#include "dma.h"
#include "sys.h"
#include "stimer.h"
#include "analog.h"
#if IS_ENABLED(CONFIG_BT_HCI_B91_CTLR_OPEN)
#include "ll_radio.h"
#endif

#define REG_U8(addr)  (*(volatile uint8_t *)(addr))
#define REG_U16(addr) (*(volatile uint16_t *)(addr))
#define REG_U32(addr) (*(volatile uint32_t *)(addr))

/* B91 DMA remap for DLM addresses < 0xA0000 (verified from ILM 0x0689C) */
static inline uint32_t b91_dma_addr(const void *ptr)
{
	uint32_t a = (uint32_t)(uintptr_t)ptr;
	if (a < 0x000A0000u) {
		a += 0xC0180000u;
	}
	return a;
}

/* Aligned DMA TX buffer in DLM.
 * When openll is enabled, 2.4 GHz reuses openll's boot-time DMA0/DMA1 rings
 * (4 x 272 B) so rf_set_rx_dma()/rf_set_tx_dma() are NEVER called at runtime
 * (avoids the B91 runtime DMA reconfig SoC freeze documented in ll_radio.c). */
static uint8_t tx_dma_buf[RF24G_TX_BUF_SIZE] __aligned(16);

#if !IS_ENABLED(CONFIG_BT_HCI_B91_CTLR_OPEN)
#define RF24G_RX_ENTRY_SIZE 128u
#define RF24G_RX_RING_N     4u
static uint8_t rx_dma_ring[RF24G_RX_RING_N][RF24G_RX_ENTRY_SIZE] __aligned(16);
static bool fallback_dma_inited;
#endif

static uint8_t *g_rx_ring_base;
static size_t g_rx_entry_size;
static uint8_t g_rx_ring_n;
static uint8_t g_rx_sw;

volatile bool rf24g_radio_active_flag;
static rf24g_rx_cb_t g_rx_cb;
static rf24g_timeout_cb_t g_timeout_cb;

/* Registers modified by b91_hw_init_private_2m() that may not all be restored
 * by rf_set_ble_1M_mode() alone. Snapshotted on enter, restored on exit. */
static const uint32_t saved_reg_addrs[] = {
	0x80140ed2u, 0x80140ed3u, 0x80140c7bu,
	0x80140e4au, 0x80140e4bu, 0x80140e4eu, 0x80140e4fu,
	0x80140e54u, 0x80140e55u, 0x80140e56u, 0x80140e57u, 0x80140e58u, 0x80140e59u,
	0x80140c76u, 0x80140c77u, 0x8014083au, 0x8014083bu,
	0x80140e3cu, 0x80140e3du, 0x80140e20u, 0x80140e21u, 0x80140e22u, 0x80140e23u,
	0x80140e26u, 0x80140e27u, 0x80140e3fu,
	0x80140c3fu, 0x80140c20u, 0x80140c21u, 0x80140c22u, 0x80140c23u, 0x80140c25u,
	0x80140c26u, 0x80140c2au, 0x80140c2cu, 0x80140c36u, 0x80140c37u, 0x80140c38u,
	0x80140c39u, 0x80140c3du, 0x80140c4cu, 0x80140c4du, 0x80140c4eu,
	0x80140c73u, 0x80140c79u, 0x80140c9au,
	0x80140cc2u, 0x80140cc3u, 0x80140cc4u, 0x80140cc5u, 0x80140cc6u, 0x80140cc7u,
	0x80140800u, 0x80140801u, 0x80140802u, 0x80140803u, 0x80140804u, 0x80140805u,
	0x8014080cu, 0x80140818u, 0x80140819u, 0x80140821u, 0x80140822u, 0x80140828u,
	0x80140a02u, 0x80140a04u, 0x80140a0cu, 0x80140a16u,
};
static uint8_t saved_reg_vals[ARRAY_SIZE(saved_reg_addrs)];
static uint32_t saved_ac0;
static uint32_t saved_ac1;
static uint8_t saved_ana_8b;
static bool saved_regs_valid;
static volatile uint32_t g_tx_cnt;
static volatile uint32_t g_rx_ok_cnt;
static volatile uint32_t g_rx_crc_err_cnt;
static volatile uint32_t g_rx_to_cnt;
static uint8_t g_xtal_cap = 0xFFu;

void rf24g_radio_apply_xtal_cap(uint8_t cap_val)
{
	g_xtal_cap = cap_val;
	if (cap_val == 0xFFu) {
		return;
	}
	unsigned int key = irq_lock();
	uint8_t cur = analog_read_reg8(0x8Au);
	analog_write_reg8(0x8Au, (uint8_t)((cur & 0xC0u) | (cap_val & 0x3Fu)));
	irq_unlock(key);
}

uint8_t rf24g_radio_read_xtal_cap_reg(void)
{
	unsigned int key = irq_lock();
	uint8_t val = analog_read_reg8(0x8Au);
	irq_unlock(key);
	return val;
}

void rf24g_radio_get_rx_stats(uint32_t *ok_cnt, uint32_t *crc_err_cnt)
{
	if (ok_cnt) {
		*ok_cnt = g_rx_ok_cnt;
	}
	if (crc_err_cnt) {
		*crc_err_cnt = g_rx_crc_err_cnt;
	}
}

void rf24g_radio_get_diag(uint32_t *tx_cnt, uint32_t *rx_ok, uint32_t *rx_crc,
			  uint32_t *rx_to, uint32_t *crc_init_reg, uint8_t *rxtcrcpkt_reg)
{
	if (tx_cnt) {
		*tx_cnt = g_tx_cnt;
	}
	if (rx_ok) {
		*rx_ok = g_rx_ok_cnt;
	}
	if (rx_crc) {
		*rx_crc = g_rx_crc_err_cnt;
	}
	if (rx_to) {
		*rx_to = g_rx_to_cnt;
	}
	if (crc_init_reg) {
		*crc_init_reg = REG_U32(0x80140824u) & 0x00FFFFFFu;
	}
	if (rxtcrcpkt_reg) {
		*rxtcrcpkt_reg = REG_U8(0x80140830u);
	}
}

static void b91_snapshot_ble_regs(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(saved_reg_addrs); i++) {
		saved_reg_vals[i] = REG_U8(saved_reg_addrs[i]);
	}
	saved_ac0 = REG_U32(0x80140808u);
	saved_ac1 = REG_U32(0x80140810u);
	saved_ana_8b = analog_read_reg8(0x8Bu);
	saved_regs_valid = true;
}

static void b91_restore_ble_regs(void)
{
	if (!saved_regs_valid) {
		return;
	}
	for (size_t i = 0; i < ARRAY_SIZE(saved_reg_addrs); i++) {
		REG_U8(saved_reg_addrs[i]) = saved_reg_vals[i];
	}
	REG_U32(0x80140808u) = saved_ac0;
	REG_U32(0x80140810u) = saved_ac1;
	analog_write_reg8(0x8Bu, saved_ana_8b);
	saved_regs_valid = false;
}

/* Exact Private 2M modem & baseband initialization (SK75_V0104 ILM 0x02DA0) */
static void b91_hw_init_private_2m(void)
{
	/* Stop any running FSM and reset baseband to clean power-on defaults.
	 * CRITICAL: openll (BLE 1M) leaves reg_rf_crc_init (0x80140824 = 0x555555),
	 * reg_rf_rxtcrcpkt (0x80140830 = 0x36, BLE header length offset), and
	 * reg_rf_pn (0x8014080D = BLE whitening seed) dirty. rf_baseband_reset()
	 * restores Private 2M silicon defaults (CRC-16 init 0xFFFF, Private 2M
	 * framing) without touching boot-time DMA0/DMA1 geometry. */
	rf_set_tx_rx_off_auto_mode();
	reg_rf_irq_mask = 0;
	rf_clr_irq_status(FLD_RF_IRQ_ALL);
	rf_baseband_reset();
	rf_set_tx_wptr(0, rf_get_tx_rptr(0));

	/* Common RF/analog calibration (XIP 0x20017630) */
	rf_mode_init();
	REG_U8(0x80140ed2) = 0x9Bu;
	REG_U8(0x80140ed3) = 0x19u;
	REG_U8(0x80140c7b) = 0x0Eu;
	REG_U8(0x80140e4a) = 0x0Eu;
	REG_U8(0x80140e4b) = 0x09u;
	REG_U8(0x80140e4e) = 0x09u;
	REG_U8(0x80140e4f) = 0x0Fu;
	REG_U8(0x80140e54) = 0x0Eu;
	REG_U8(0x80140e55) = 0x09u;
	REG_U8(0x80140e56) = 0x0Cu;
	REG_U8(0x80140e57) = 0x08u;
	REG_U8(0x80140e58) = 0x09u;
	REG_U8(0x80140e59) = 0x0Fu;
	REG_U8(0x80140c76) = 0x50u;
	REG_U8(0x80140c77) = 0x73u;
	REG_U8(0x8014083a) = 0x86u;
	REG_U8(0x8014083b) = 0x65u;
	analog_write_reg8(0x8Bu, 0x04u);

	/* Telink Private 2M (2 Mbps GFSK) modem & baseband (ILM 0x02DAC..0x02F30) */
	REG_U8(0x80140e3d) = 0x41u;
	REG_U8(0x80140e20) = 0x06u;
	REG_U8(0x80140e21) = 0x2Au;
	REG_U8(0x80140e22) = 0x43u;
	REG_U8(0x80140e23) = 0x26u;
	REG_U8(0x80140e3f) = 0x00u;

	REG_U8(0x80140c3f) = 0x00u;
	REG_U8(0x80140c20) = 0x84u;
	REG_U8(0x80140c22) = 0x01u;
	REG_U8(0x80140c4e) = 0x1Eu;
	REG_U8(0x80140c4d) = 0x01u;
	REG_U8(0x80140c21) = 0x00u;
	REG_U8(0x80140c23) = 0x00u;
	REG_U8(0x80140c26) = 0x00u;
	REG_U8(0x80140c2a) = 0x10u;
	REG_U8(0x80140c3d) = 0x00u;
	REG_U8(0x80140c2c) = 0x38u;
	REG_U8(0x80140c36) = 0xB7u;
	REG_U8(0x80140c37) = 0x0Eu;
	REG_U8(0x80140c38) = 0xC4u;
	REG_U8(0x80140c39) = 0x71u;
	REG_U8(0x80140c73) = 0x01u;
	REG_U8(0x80140c79) = 0x30u;
	REG_U8(0x80140c9a) = 0x00u;

	/* Sync/RSSI table */
	REG_U8(0x80140cc2) = 54u;
	REG_U8(0x80140cc3) = 72u;
	REG_U8(0x80140cc4) = 84u;
	REG_U8(0x80140cc5) = 98u;
	REG_U8(0x80140cc6) = 110u;
	REG_U8(0x80140cc7) = 121u;

	/* Baseband Private 2M framing: 4-byte preamble, 5-byte access code, CRC-16 */
	REG_U8(0x80140800) = 0x1Fu;
	REG_U8(0x80140801) = 0x00u;
	REG_U8(0x80140802) = 0x43u;
	REG_U8(0x80140803) = 0x44u; /* 4-byte preamble */
	REG_U8(0x80140804) = 0xEAu;
	REG_U8(0x80140805) = 0x05u; /* 5-byte access code (File 0x2F3E..0x2FC4: 4 | 5) */
	REG_U8(0x80140818) = 0x03u;
	REG_U8(0x80140819) = 0x0Cu;
	REG_U8(0x80140821) = 0xA1u;
	REG_U8(0x80140822) = 0x00u;
	REG_U8(0x80140c4c) = 0x4Du; /* 5-byte access code match threshold (File 0x2F74..0x2FD6) */

	/* Private 2M modem/AGC tuning & final 0xC4E value (File 0x2F7C..0x2FDE) */
	REG_U8(0x80140e3c) &= (uint8_t)~0x40u; /* File 0x2F7C..0x2F88: andi 0xBF */
	REG_U8(0x80140e26) |= 0x80u;           /* File 0x2F8C..0x2F9C: ori 0x80 */
	REG_U8(0x80140e27) |= 0x1Fu;           /* File 0x2FA0..0x2FB0: ori 0x1F */
	REG_U8(0x80140c4e) = 0x26u;            /* File 0x2FDA..0x2FDE: overwrites initial 0x1E */

	/* Re-apply factory 24 MHz XTAL trim from 0xFE000 (Stock ILM 0x383C..0x3858)
	 * in case rf_mode_init() touched analog 0x8A. */
	if (g_xtal_cap != 0xFFu) {
		uint8_t cur8a = analog_read_reg8(0x8Au);
		analog_write_reg8(0x8Au, (uint8_t)((cur8a & 0xC0u) | (g_xtal_cap & 0x3Fu)));
	}

	/* TX power: +9.11 dBm VBAT PA (matches Stock ILM 0x2F7C..0x2FB0:
	 * 0xE3C &= ~0x40, 0xE26 |= 0x80, 0xE27 |= 0x1F -> RF_POWER_INDEX_P9p11dBm) */
	rf_set_power_level_index(RF_POWER_INDEX_P9p11dBm);

	/* Ensure RX max length covers 2.4 GHz ACK/CMD frames (inside 272 B ring) */
	rf_set_rx_maxlen(128u);

#if IS_ENABLED(CONFIG_BT_HCI_B91_CTLR_OPEN)
	/* Reuse openll's boot-time DMA0 (TX) and DMA1 (RX, 4 x 272 B) ring without
	 * calling rf_set_rx_dma()/rf_set_tx_dma() at runtime. */
	ll_radio_get_rx_ring(&g_rx_ring_base, &g_rx_entry_size, &g_rx_ring_n);
#else
	if (!fallback_dma_inited) {
		rf_set_rx_dma((unsigned char *)rx_dma_ring, RF24G_RX_RING_N - 1u,
			      RF24G_RX_ENTRY_SIZE);
		rf_set_tx_dma(2u, RF24G_TX_BUF_SIZE);
		fallback_dma_inited = true;
	}
	g_rx_ring_base = &rx_dma_ring[0][0];
	g_rx_entry_size = RF24G_RX_ENTRY_SIZE;
	g_rx_ring_n = RF24G_RX_RING_N;
#endif
	/* Snapshot current hardware RX DMA wptr (5-bit counter in 0x801004F4) */
	g_rx_sw = rf_get_rx_wptr() & 0x1Fu;

	/* TX settle 112 us, RX settle 84 us (ILM 0x02FBC..0x02FD4) */
	REG_U8(0x80140a04) = 112u;
	REG_U8(0x80140a0c) = 84u;

	/* Enable RF IRQs: RX (bit 0) | TX (bit 1) | RX_TIMEOUT (bit 2) */
	rf_clr_irq_status(FLD_RF_IRQ_ALL);
	reg_rf_irq_mask = (uint16_t)(FLD_RF_IRQ_RX | FLD_RF_IRQ_TX | FLD_RF_IRQ_RX_TIMEOUT);
}

void rf24g_radio_enter(rf24g_rx_cb_t rx_cb, rf24g_timeout_cb_t timeout_cb)
{
	unsigned int key = irq_lock();

	g_rx_cb = rx_cb;
	g_timeout_cb = timeout_cb;
	b91_snapshot_ble_regs();
	rf24g_radio_active_flag = true;
	b91_hw_init_private_2m();

	irq_unlock(key);
}

void rf24g_radio_exit(void)
{
	unsigned int key = irq_lock();

	rf_set_tx_rx_off_auto_mode();
	reg_rf_irq_mask = 0;
	rf_clr_irq_status(FLD_RF_IRQ_ALL);
	b91_restore_ble_regs();
	rf24g_radio_active_flag = false;
	g_rx_cb = NULL;
	g_timeout_cb = NULL;

	irq_unlock(key);
}

void rf24g_radio_abort_tx(void)
{
	unsigned int key = irq_lock();

	if (rf24g_radio_active_flag) {
		rf_set_tx_rx_off_auto_mode();
		rf_clr_irq_status(FLD_RF_IRQ_ALL);
		g_rx_sw = rf_get_rx_wptr() & 0x1Fu;
	}

	irq_unlock(key);
}

void rf24g_radio_set_access_code(uint32_t ac_lo4, uint8_t ac_b4)
{
	/* Verified from XIP 0x20009998 & 0x2001127C */
	REG_U32(0x80140808) = ac_lo4;
	REG_U8(0x8014080c) = ac_b4;
	REG_U8(0x80140c25) |= 0x01u; /* Enable Pipe 0 */
}

void rf24g_radio_start_stx2rx(const uint8_t *tx_frame, size_t len, uint8_t chn_offset)
{
	if (!tx_frame || len == 0u || len > RF24G_TX_BUF_SIZE) {
		return;
	}

	memcpy(tx_dma_buf, tx_frame, len);

	/* Verified from ILM 0x06788..0x068D8 */
	REG_U8(0x80140a16) = 0x29u;
	REG_U8(0x80140828) = 0x80u;
	REG_U8(0x80140a02) = 0x45u;

	/* RX wait timeout = 400 us (low 12 bits of 0x80140a0a) */
	uint16_t rx_wait = REG_U16(0x80140a0a);
	rx_wait = (uint16_t)((rx_wait & 0xF000u) | 400u);
	REG_U16(0x80140a0a) = rx_wait;

	/* Set ISM channel (2400 + chn_offset MHz) */
	rf_set_chn((signed char)chn_offset);

	/* Program DMA TX source pointer and trigger STX2RX immediately */
	g_tx_cnt++;
	REG_U32(0x80100448) = b91_dma_addr(tx_dma_buf);
	REG_U32(0x80140a18) = stimer_get_tick() + 16u; /* +1 us */
	REG_U8(0x80140a16) |= 0x04u;
	REG_U8(0x80140a00) = 0x87u; /* FLD_RF_CMD_STX2RX */
	rf_clr_irq_status(FLD_RF_IRQ_ALL);
}

_attribute_ram_code_sec_noinline_ void rf24g_radio_isr(void)
{
	uint16_t st = reg_rf_irq_status;

	rf_clr_irq_status(FLD_RF_IRQ_ALL);

	if (st & FLD_RF_IRQ_RX) {
		/* Hardware DMA writes slot (wptr & (ring_n - 1)) and increments
		 * wptr (0x801004F4). Tracking wptr stays synced across BLE<->2.4G
		 * handovers and tx aborts without touching rx_rptr. */
		uint8_t hw = rf_get_rx_wptr() & 0x1Fu;
		if (!g_rx_ring_base || g_rx_ring_n == 0u || hw == g_rx_sw) {
			if (g_timeout_cb) {
				g_timeout_cb();
			}
			return;
		}
		g_rx_sw = hw;
		uint8_t slot = (uint8_t)(hw - 1u) & (g_rx_ring_n - 1u);
		const uint8_t *pkt = g_rx_ring_base + ((size_t)slot * g_rx_entry_size);

		/* Hardware CRC check: status byte at pkt[(pkt[4] & 0x3F) + 14] bit 0 */
		size_t total = 0u;
		if (rf24g_rx_pkt_crc_ok(pkt, g_rx_entry_size, &total)) {
			g_rx_ok_cnt++;
			if (g_rx_cb) {
				g_rx_cb(pkt, total);
			}
		} else {
			/* CRC error or overlength: treat as timeout so tx_in_flight clears */
			g_rx_crc_err_cnt++;
			if (g_timeout_cb) {
				g_timeout_cb();
			}
		}
		return;
	}

	if (st & FLD_RF_IRQ_RX_TIMEOUT) {
		g_rx_to_cnt++;
		if (g_timeout_cb) {
			g_timeout_cb();
		}
	}
}
