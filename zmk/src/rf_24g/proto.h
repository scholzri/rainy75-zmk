/*
 * Copyright (c) 2026 Womier SK75 / Rainy 75 ZMK contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Evision / RDR 2.4 GHz proprietary wireless protocol core (pure C11).
 *
 * Reverse-engineered from SK75_V0104_ORIGINAL.bin (Telink TLSR9511 / B91):
 *   - PHY: Telink Private 2M (2 Mbps GFSK), 4-byte preamble, 5-byte access code
 *   - Timing: STX2RX, TX settle 112 us, RX settle 84 us, RX wait timeout 400 us
 *   - Channels: 16 ISM channels (2405..2476 MHz), hop +4 mod 16 on RX timeout
 *   - Software CRC: CRC-16/MODBUS (poly 0xA001 reflected, init 0xFFFF)
 *   - FEC: 3x 16-byte sub-packets for short HID, 2x 24-byte for 15B NKRO,
 *          3x 5-byte sub-packets for fast 1000 Hz Dongle ACKs (+ HID LEDs)
 */

#ifndef RAINY75_RF24G_PROTO_H_
#define RAINY75_RF24G_PROTO_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 16-channel ISM hopping table (offsets from 2400 MHz, RODATA 0x2001CA50) */
#define RF24G_NUM_CHANNELS 16
#define RF24G_HOP_STEP     4

extern const uint8_t rf24g_channels[RF24G_NUM_CHANNELS];

/* Fixed 5-byte Pairing Access Code (XIP 0x2001127C) */
#define RF24G_PAIR_AC_LO4  0x4A5B6C71u
#define RF24G_PAIR_AC_B4   0x55u

/* Normal-mode Pipe 0 Access Code LSB mask (XIP 0x20009998) */
#define RF24G_NORM_AC_LSB  0x77u

/* Fixed 4-byte Pairing Magic Signature (RAM 0x807E5, echoed in RX[21..24]) */
#define RF24G_PAIR_MAGIC   0x0C0C0C0Cu

/* Telink B91 RF DMA frame sizes */
#define RF24G_DATA_FRAME_LEN 54u  /* 4B DMA hdr + 2B RF hdr + 48B FEC payload */
#define RF24G_PAIR_FRAME_LEN 32u  /* 4B DMA hdr + 28B pairing payload */
#define RF24G_TX_BUF_SIZE    64u  /* 4-byte aligned DMA buffer size */

/* Sub-packet frame types (sub[0]) */
#define RF24G_FRAME_SHORT_HID 0x01u
#define RF24G_FRAME_CMD       0x0Cu
#define RF24G_FRAME_NKRO_HID  0x0Du

/* Report types (sub[4], XIP 0x200118BC..0x20011A64) */
#define RF24G_RPT_POLL     0x00u  /* 1 byte  */
#define RF24G_RPT_MOUSE    0x23u  /* 7 bytes */
#define RF24G_RPT_KEYBOARD 0x24u  /* 8 bytes (standard 6KRO boot report) */
#define RF24G_RPT_CONSUMER 0x25u  /* 2 bytes (16-bit consumer usage) */
#define RF24G_RPT_SYSTEM   0x26u  /* 2 bytes (system power control) */
#define RF24G_RPT_NKRO     0x27u  /* 15 bytes (120-key NKRO bitmap) */

/* Dongle RX ACK markers (ILM 0x01840 / File 0x1A34..0x1A40) */
#define RF24G_ACK_HDR_MAGIC   0x57u
#define RF24G_ACK_SHORT_MAGIC 0x82u
#define RF24G_ACK_PAIR_TYPE   0x80u
#define RF24G_ACK_LONG_TYPE   0x8Cu

/* Consecutive timeouts before hopping (File 0x115BA..0x115C2: hop when cnt > 2) */
#define RF24G_HOP_TIMEOUT_THRESHOLD 2u

/* TX ring queue geometry (matches stock 16 x 18 B at XIP 0x20009F0C) */
#define RF24G_QUEUE_SIZE     16u
#define RF24G_MAX_REPORT_LEN 16u

enum rf24g_mode {
	RF24G_MODE_IDLE = 0,
	RF24G_MODE_PAIRING,
	RF24G_MODE_NORMAL,
};

enum rf24g_rx_kind {
	RF24G_RX_INVALID = 0,
	RF24G_RX_SHORT_ACK,
	RF24G_RX_PAIR_ACK,
	RF24G_RX_LONG_CMD,
};

struct rf24g_rx_result {
	enum rf24g_rx_kind kind;
	uint8_t seq;          /* SHORT_ACK: acknowledged sequence / header byte */
	uint8_t hid_leds;     /* SHORT_ACK: Num/Caps/Scroll lock bitmask */
	uint32_t pair_id;     /* PAIR_ACK: assigned 32-bit dongle pair_id */
	uint8_t pair_extra;   /* PAIR_ACK: rx[14] */
	uint8_t long_cmd;     /* LONG_CMD: rx[9] (0xB0..0xB6) */
	bool acked;           /* true if this RX acknowledged a pending data frame */
};

struct rf24g_queue_entry {
	uint8_t report_type;
	uint8_t len;
	uint8_t data[RF24G_MAX_REPORT_LEN];
};

struct rf24g_state {
	enum rf24g_mode mode;
	uint32_t device_id;      /* (mac_lo24 & 0x00FFFFFF) | 0x02000000 */
	uint32_t pair_id;        /* 32-bit dongle pair ID (0 if unpaired) */
	bool pair_active_req;    /* true -> pkt[7]=0x10, false -> pkt[7]=0x80 */

	uint8_t ch_idx;          /* 0..15 index into rf24g_channels[] */
	uint8_t timeout_cnt;     /* consecutive timeouts since last valid RX */
	uint8_t hop_cycle_cnt;   /* +4 hops in current mod-4 lane (shifts +1 at 4) */
	uint8_t seq;             /* rolling TX sequence byte */
	uint8_t hid_leds;        /* last HID LED bitmask from dongle */
	uint8_t retry_cnt;       /* consecutive timeouts on current packet */
	bool tx_in_flight;       /* waiting for ACK on current TX buffer */
	bool has_pending_frame;  /* tx_buf holds unacknowledged data frame */
	bool resync_needed;      /* set after retry-drop to resend full HID state */

	/* Metadata of the currently pending (unacknowledged) data report */
	struct rf24g_queue_entry pending_entry;

	/* Ring queue (head - tail <= RF24G_QUEUE_SIZE) */
	struct rf24g_queue_entry queue[RF24G_QUEUE_SIZE];
	uint8_t q_head;
	uint8_t q_tail;

	/* Assembled DMA-ready TX frame */
	uint8_t tx_buf[RF24G_TX_BUF_SIZE];
	uint8_t tx_len;
};

/* Pure protocol helpers */
uint16_t rf24g_crc16(const uint8_t *buf, size_t len);
void rf24g_access_code_normal(uint32_t pair_id, uint32_t *ac_lo4, uint8_t *ac_b4);
uint8_t rf24g_hop_channel(uint8_t ch_idx);
uint8_t rf24g_channel_freq_offset(uint8_t ch_idx);

/* Frame builders (write Telink B91 DMA-ready packet, return total byte length) */
size_t rf24g_build_short_hid(uint8_t out[RF24G_TX_BUF_SIZE], uint8_t seq,
			     uint16_t dev_id_lo16, uint8_t report_type,
			     const uint8_t *payload, uint8_t payload_len);

size_t rf24g_build_nkro_hid(uint8_t out[RF24G_TX_BUF_SIZE], uint8_t seq,
			    uint16_t dev_id_lo16, const uint8_t bitmap[15]);

size_t rf24g_build_pair_req(uint8_t out[RF24G_TX_BUF_SIZE], uint32_t device_id,
			    bool active_pair);

/* Pure DMA RX entry length & hardware CRC-bit validation (inline for RAM ISR) */
static inline bool rf24g_rx_pkt_crc_ok(const uint8_t *pkt, size_t max_entry_len,
				       size_t *total_out)
{
	if (!pkt || max_entry_len < 15u) {
		return false;
	}
	uint8_t rf_len = pkt[4] & 0x3Fu;
	size_t total = (size_t)rf_len + 15u;
	if (total_out) {
		*total_out = total;
	}
	if (total > max_entry_len) {
		return false;
	}
	return (pkt[rf_len + 14u] & 0x01u) == 0u;
}

/* RX packet parser (rx points to start of DMA RX entry, rx[6..] = RF payload) */
bool rf24g_parse_rx(const uint8_t *rx, size_t rx_len, bool pairing_mode,
		    struct rf24g_rx_result *res);

/* State machine + ring queue */
void rf24g_state_init(struct rf24g_state *st, uint32_t device_id, uint32_t pair_id);
void rf24g_start_pairing(struct rf24g_state *st, bool active_pair);
bool rf24g_enqueue(struct rf24g_state *st, uint8_t report_type,
		   const uint8_t *data, uint8_t len);
uint8_t rf24g_queue_count(const struct rf24g_state *st);

/* Prepare next TX frame into st->tx_buf. Returns true if a frame should be sent. */
bool rf24g_prepare_tx(struct rf24g_state *st, bool allow_poll);

/* Feed RX packet or RX timeout into state machine. Returns true if state/LEDs/pair changed. */
bool rf24g_on_rx(struct rf24g_state *st, const uint8_t *rx, size_t rx_len,
		 struct rf24g_rx_result *res_out);
void rf24g_on_timeout(struct rf24g_state *st);

#ifdef __cplusplus
}
#endif

#endif /* RAINY75_RF24G_PROTO_H_ */
