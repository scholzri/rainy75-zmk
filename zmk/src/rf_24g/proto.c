/*
 * Copyright (c) 2026 Womier SK75 / Rainy 75 ZMK contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Evision / RDR 2.4 GHz proprietary wireless protocol core (pure C11).
 */

#include "proto.h"

#include <string.h>

/* 16 ISM channels verified from SK75_V0104_ORIGINAL.bin @ 0x2001CA50 */
const uint8_t rf24g_channels[RF24G_NUM_CHANNELS] = {
	5, 9, 13, 17, 22, 26, 30, 35,
	40, 45, 50, 55, 60, 65, 70, 76
};

/* Max retries before dropping a stale data packet (and shorter cap for keep-alive polls) */
#define RF24G_MAX_RETRIES            64u
#define RF24G_POLL_MAX_RETRIES       16u
/* Stay on Stock SK75's 4-channel +4 lane ({0,4,8,12}) for 3 full sweeps (12 hops)
 * before shifting +1 to scan the remaining lanes as a fallback. */
#define RF24G_LANE_HOPS_BEFORE_SHIFT 12u

static inline void put_le16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xFFu);
	p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static inline void put_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xFFu);
	p[1] = (uint8_t)((v >> 8) & 0xFFu);
	p[2] = (uint8_t)((v >> 16) & 0xFFu);
	p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline uint16_t get_le16(const uint8_t *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t get_le32(const uint8_t *p)
{
	return (uint32_t)p[0] |
	       ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) |
	       ((uint32_t)p[3] << 24);
}

/* CRC-16/MODBUS: poly 0xA001 reflected, init 0xFFFF (ILM 0x01204) */
uint16_t rf24g_crc16(const uint8_t *buf, size_t len)
{
	uint16_t crc = 0xFFFFu;

	for (size_t i = 0; i < len; i++) {
		uint8_t b = buf[i];
		for (int bit = 0; bit < 8; bit++) {
			uint16_t mix = (crc ^ b) & 1u;
			crc >>= 1;
			if (mix) {
				crc ^= 0xA001u;
			}
			b >>= 1;
		}
	}
	return crc;
}

void rf24g_access_code_normal(uint32_t pair_id, uint32_t *ac_lo4, uint8_t *ac_b4)
{
	/* Verified from XIP 0x20009998 */
	if (ac_lo4) {
		*ac_lo4 = (pair_id & 0xFFFFFF00u) | RF24G_NORM_AC_LSB;
	}
	if (ac_b4) {
		*ac_b4 = (uint8_t)(pair_id & 0xFFu);
	}
}

uint8_t rf24g_hop_channel(uint8_t ch_idx)
{
	/* Verified from XIP 0x20011624: (ch_idx + 4) & 15 */
	return (uint8_t)((ch_idx + RF24G_HOP_STEP) & (RF24G_NUM_CHANNELS - 1u));
}

uint8_t rf24g_channel_freq_offset(uint8_t ch_idx)
{
	return rf24g_channels[ch_idx & (RF24G_NUM_CHANNELS - 1u)];
}

size_t rf24g_build_short_hid(uint8_t out[RF24G_TX_BUF_SIZE], uint8_t seq,
			     uint16_t dev_id_lo16, uint8_t report_type,
			     const uint8_t *payload, uint8_t payload_len)
{
	/* Verified from XIP 0x200113B0..0x2001142C */
	memset(out, 0, RF24G_TX_BUF_SIZE);

	/* Telink B91 RF DMA header + Private 2M length/header bytes */
	put_le32(&out[0], 0x0080000Du);
	out[4] = 0x31u; /* 49 bytes RF payload */
	out[5] = 0x06u;

	uint8_t *sub = &out[6];
	uint8_t copy_len = payload_len > 8u ? 8u : payload_len;

	sub[0] = RF24G_FRAME_SHORT_HID;
	sub[1] = seq;
	put_le16(&sub[2], dev_id_lo16);
	sub[4] = report_type;
	sub[5] = copy_len;
	if (payload && copy_len > 0u) {
		memcpy(&sub[6], payload, copy_len);
	}
	uint16_t crc = rf24g_crc16(sub, 14u);
	put_le16(&sub[14], crc);

	/* Triple-redundancy FEC: copy 16-byte sub-packet to +16 and +32 */
	memcpy(&out[22], sub, 16u);
	memcpy(&out[38], sub, 16u);

	return RF24G_DATA_FRAME_LEN;
}

size_t rf24g_build_nkro_hid(uint8_t out[RF24G_TX_BUF_SIZE], uint8_t seq,
			    uint16_t dev_id_lo16, const uint8_t bitmap[15])
{
	/* Verified from XIP 0x200114F0..0x20011566 */
	memset(out, 0, RF24G_TX_BUF_SIZE);

	put_le32(&out[0], 0x0080000Du);
	out[4] = 0x31u;
	out[5] = 0x06u;

	uint8_t *sub = &out[6];
	sub[0] = RF24G_FRAME_NKRO_HID;
	sub[1] = seq;
	put_le16(&sub[2], dev_id_lo16);
	sub[4] = RF24G_RPT_NKRO;
	sub[5] = 15u;
	if (bitmap) {
		memcpy(&sub[6], bitmap, 15u);
	}
	sub[21] = 0x00u;
	uint16_t crc = rf24g_crc16(sub, 22u);
	put_le16(&sub[22], crc);

	/* Double-redundancy FEC: copy 24-byte sub-packet to +24 */
	memcpy(&out[30], sub, 24u);

	return RF24G_DATA_FRAME_LEN;
}

size_t rf24g_build_pair_req(uint8_t out[RF24G_TX_BUF_SIZE], uint32_t device_id,
			    bool active_pair)
{
	/* Verified from SK75_V0104_ORIGINAL.bin RAM 0x807D8, ILM 0x44E0..0x4554 & XIP 0x20011474:
	 *   out[9..12]  = 4-byte FW info/CRC token (0 here; stock copies 0x80918)
	 *   out[13..16] = 32-bit device_id (overwrites static 0x0C0C0C0C placeholder at ILM 0x4554) */
	memset(out, 0, RF24G_TX_BUF_SIZE);

	put_le32(&out[0], 0x00400007u);
	out[4] = 0x18u; /* 24 bytes RF payload */
	out[5] = 0x02u;
	out[6] = 0x57u;
	out[7] = active_pair ? 0x10u : 0x80u;
	out[8] = 0x02u; /* Device type = Keyboard */
	put_le32(&out[9], 0u);
	put_le32(&out[13], device_id);

	return RF24G_PAIR_FRAME_LEN;
}

bool rf24g_parse_rx(const uint8_t *rx, size_t rx_len, bool pairing_mode,
		    uint32_t expected_device_id, struct rf24g_rx_result *res)
{
	if (!rx || !res) {
		return false;
	}
	memset(res, 0, sizeof(*res));

	/* 1. Pairing ACK (ILM 0x01910 / F:0x019C0..0x01A1C):
	 *    rx[8] == 0x80, rx[17..20] == dongle pair_id,
	 *    rx[21..24] == echoed keyboard device_id (0x807E5 = PAIR_REQ[13..16]). */
	if (pairing_mode) {
		if (rx_len < 25u) {
			return false;
		}
		if (rx[8] != RF24G_ACK_PAIR_TYPE) {
			return false;
		}
		if (get_le32(&rx[21]) != expected_device_id) {
			return false;
		}
		res->kind = RF24G_RX_PAIR_ACK;
		res->pair_id = get_le32(&rx[17]);
		res->pair_extra = rx[14];
		return true;
	}

	/* 2. Fast 1000 Hz Triple-Redundant Short ACK (ILM 0x01894 / F:0x01944..0x01A64) */
	if (rx_len >= 21u) {
		for (int copy = 0; copy < 3; copy++) {
			const uint8_t *sub = &rx[6 + copy * 5];
			uint16_t want = get_le16(&sub[3]);
			uint16_t got = rf24g_crc16(sub, 3u);
			if (got == want && sub[1] == RF24G_ACK_SHORT_MAGIC) {
				res->kind = RF24G_RX_SHORT_ACK;
				res->seq = sub[0];
				res->hid_leds = sub[2];
				return true;
			}
		}
	}

	/* 3. Long Command ACK (ILM 0x018B8 / F:0x01968..0x019BC) */
	if (rx_len >= 49u && rx[8] == RF24G_ACK_LONG_TYPE) {
		uint16_t want = get_le16(&rx[47]);
		uint16_t got = rf24g_crc16(&rx[6], 41u);
		if (got == want) {
			res->kind = RF24G_RX_LONG_CMD;
			res->long_cmd = rx[9];
			return true;
		}
	}

	return false;
}

void rf24g_state_init(struct rf24g_state *st, uint32_t device_id, uint32_t pair_id)
{
	memset(st, 0, sizeof(*st));
	st->device_id = (device_id & 0x00FFFFFFu) | 0x02000000u;
	st->pair_id = pair_id;
	st->mode = (pair_id != 0u && pair_id != 0xFFFFFFFFu) ?
		   RF24G_MODE_NORMAL : RF24G_MODE_IDLE;
}

void rf24g_start_pairing(struct rf24g_state *st, bool active_pair)
{
	st->mode = RF24G_MODE_PAIRING;
	st->pair_active_req = active_pair;
	st->tx_in_flight = false;
	st->has_pending_frame = false;
	st->retry_cnt = 0;
	st->timeout_cnt = 0;
	st->hop_cycle_cnt = 0;
}

uint8_t rf24g_queue_count(const struct rf24g_state *st)
{
	return (uint8_t)(st->q_head - st->q_tail);
}

bool rf24g_enqueue(struct rf24g_state *st, uint8_t report_type,
		   const uint8_t *data, uint8_t len)
{
	if (len > RF24G_MAX_REPORT_LEN) {
		return false;
	}
	if (rf24g_queue_count(st) >= RF24G_QUEUE_SIZE) {
		return false;
	}

	struct rf24g_queue_entry *e = &st->queue[st->q_head & (RF24G_QUEUE_SIZE - 1u)];
	e->report_type = report_type;
	e->len = len;
	memset(e->data, 0, sizeof(e->data));
	if (data && len > 0u) {
		memcpy(e->data, data, len);
	}
	st->q_head++;
	return true;
}

bool rf24g_prepare_tx(struct rf24g_state *st, bool allow_poll)
{
	if (st->mode == RF24G_MODE_IDLE) {
		return false;
	}

	if (st->mode == RF24G_MODE_PAIRING) {
		st->tx_len = (uint8_t)rf24g_build_pair_req(
			st->tx_buf, st->device_id, st->pair_active_req);
		st->tx_in_flight = true;
		return true;
	}

	/* Preempt a retrying keep-alive POLL immediately if a real HID report is queued */
	if (st->has_pending_frame &&
	    st->pending_entry.report_type == RF24G_RPT_POLL &&
	    rf24g_queue_count(st) > 0u) {
		st->has_pending_frame = false;
		st->retry_cnt = 0;
	}

	/* Retransmit current unacknowledged frame if one is pending */
	if (st->has_pending_frame) {
		st->tx_in_flight = true;
		return true;
	}

	/* Pull next queued HID report */
	if (rf24g_queue_count(st) > 0u) {
		const struct rf24g_queue_entry *e =
			&st->queue[st->q_tail & (RF24G_QUEUE_SIZE - 1u)];
		st->seq++;
		uint16_t dev_lo16 = (uint16_t)(st->device_id & 0xFFFFu);
		if (e->report_type == RF24G_RPT_NKRO && e->len == 15u) {
			st->tx_len = (uint8_t)rf24g_build_nkro_hid(
				st->tx_buf, st->seq, dev_lo16, e->data);
		} else {
			st->tx_len = (uint8_t)rf24g_build_short_hid(
				st->tx_buf, st->seq, dev_lo16,
				e->report_type, e->data, e->len);
		}
		st->pending_entry = *e;
		st->q_tail++;
		st->has_pending_frame = true;
		st->retry_cnt = 0;
		st->tx_in_flight = true;
		return true;
	}

	/* Optional keep-alive / LED-poll frame when queue is empty.
	 * Matches Stock XIP 0x200118BC: queued as a normal pending frame so a
	 * missed poll retries and re-syncs the channel immediately rather than
	 * leaving the dongle silent until the next poll interval. */
	if (allow_poll) {
		uint8_t zero = 0;
		st->seq++;
		st->tx_len = (uint8_t)rf24g_build_short_hid(
			st->tx_buf, st->seq, (uint16_t)(st->device_id & 0xFFFFu),
			RF24G_RPT_POLL, &zero, 1u);
		memset(&st->pending_entry, 0, sizeof(st->pending_entry));
		st->pending_entry.report_type = RF24G_RPT_POLL;
		st->pending_entry.len = 1u;
		st->has_pending_frame = true;
		st->retry_cnt = 0;
		st->tx_in_flight = true;
		return true;
	}

	return false;
}

bool rf24g_on_rx(struct rf24g_state *st, const uint8_t *rx, size_t rx_len,
		 struct rf24g_rx_result *res_out)
{
	struct rf24g_rx_result res;
	bool pairing = (st->mode == RF24G_MODE_PAIRING);

	st->tx_in_flight = false;

	if (!rf24g_parse_rx(rx, rx_len, pairing, st->device_id, &res)) {
		/* Unparseable/corrupted RX behaves like a missed slot (stock 0x11598) */
		rf24g_on_timeout(st);
		return false;
	}

	if (res.kind == RF24G_RX_PAIR_ACK) {
		st->pair_id = res.pair_id;
		st->mode = RF24G_MODE_NORMAL;
		st->has_pending_frame = false;
		st->retry_cnt = 0;
		st->timeout_cnt = 0;
		st->hop_cycle_cnt = 0;
		st->resync_needed = true;
		if (res_out) {
			*res_out = res;
		}
		return true;
	}

	if (res.kind == RF24G_RX_SHORT_ACK) {
		/* Verify ACK sequence matches current TX seq, or stock fixed header
		 * byte 0x57 (File 0x1A34..0x1A38 uses Andes bnec against a constant). */
		bool seq_ok = (res.seq == st->seq) || (res.seq == RF24G_ACK_HDR_MAGIC);
		if (!seq_ok) {
			if (res_out) {
				*res_out = res;
			}
			return false;
		}
		bool led_changed = (st->hid_leds != res.hid_leds);
		st->hid_leds = res.hid_leds;
		res.acked = st->has_pending_frame;
		st->has_pending_frame = false;
		st->retry_cnt = 0;
		st->timeout_cnt = 0;
		st->hop_cycle_cnt = 0;
		if (res_out) {
			*res_out = res;
		}
		return led_changed;
	}

	if (res.kind == RF24G_RX_LONG_CMD) {
		res.acked = st->has_pending_frame;
		st->has_pending_frame = false;
		st->retry_cnt = 0;
		st->timeout_cnt = 0;
		st->hop_cycle_cnt = 0;
		if (res_out) {
			*res_out = res;
		}
		return true;
	}

	if (res_out) {
		*res_out = res;
	}
	return false;
}

void rf24g_on_timeout(struct rf24g_state *st)
{
	st->tx_in_flight = false;

	/* Stock SK75_V0104_ORIGINAL.bin File 0x115B4..0x11628:
	 *   - Increment consecutive timeout counter (0x80990)
	 *   - Only hop once timeout_cnt > 2 (i.e. 3rd consecutive timeout)
	 *   - Fast stride: ch_idx = (ch_idx + 4) & 15 (stays on {0,4,8,12} in stock)
	 * Clean-room fallback: after 3 full sweeps (12 hops) of +4 without ACK,
	 * shift +1 so all 16 ISM channels remain reachable if a dongle ever uses
	 * another lane, without wandering off {0,4,8,12} on brief RF glitches. */
	if (st->timeout_cnt < 255u) {
		st->timeout_cnt++;
	}
	if (st->timeout_cnt > RF24G_HOP_TIMEOUT_THRESHOLD) {
		st->ch_idx = rf24g_hop_channel(st->ch_idx);
		st->hop_cycle_cnt++;
		if (st->hop_cycle_cnt >= RF24G_LANE_HOPS_BEFORE_SHIFT) {
			st->ch_idx = (uint8_t)((st->ch_idx & 0xFCu) | ((st->ch_idx + 1u) & 0x03u));
			st->hop_cycle_cnt = 0u;
		}
	}

	if (st->mode == RF24G_MODE_NORMAL && st->has_pending_frame) {
		uint8_t max_retries = (st->pending_entry.report_type == RF24G_RPT_POLL) ?
				      RF24G_POLL_MAX_RETRIES : RF24G_MAX_RETRIES;
		st->retry_cnt++;
		if (st->retry_cnt >= max_retries) {
			bool was_poll = (st->pending_entry.report_type == RF24G_RPT_POLL);
			/* Avoid infinite stall if dongle is unplugged; trigger full resync
			 * for HID frames so released keys cannot remain stuck on recovery. */
			st->has_pending_frame = false;
			st->retry_cnt = 0;
			if (!was_poll) {
				st->resync_needed = true;
			}
		}
	}
}
