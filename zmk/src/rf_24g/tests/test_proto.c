/*
 * Host unit tests for the Evision / SK75 / Rainy 75 2.4 GHz protocol core.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../proto.h"

static int fails = 0;

#define CHECK(cond) do { \
	if (!(cond)) { \
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
		fails++; \
	} \
} while (0)

static void test_crc16_modbus(void)
{
	/* Standard CRC-16/MODBUS check vector: "123456789" -> 0x4B37 */
	const uint8_t vec[] = "123456789";
	CHECK(rf24g_crc16(vec, 9u) == 0x4B37u);

	/* Empty buffer stays 0xFFFF */
	CHECK(rf24g_crc16(vec, 0u) == 0xFFFFu);
}

static void test_channels_and_hopping(void)
{
	static const uint8_t expected[16] = {
		5, 9, 13, 17, 22, 26, 30, 35,
		40, 45, 50, 55, 60, 65, 70, 76
	};
	for (uint8_t i = 0; i < 16; i++) {
		CHECK(rf24g_channel_freq_offset(i) == expected[i]);
	}

	/* +4 mod 16 visits 0 -> 4 -> 8 -> 12 -> 0 */
	uint8_t ch = 0;
	ch = rf24g_hop_channel(ch); CHECK(ch == 4);
	ch = rf24g_hop_channel(ch); CHECK(ch == 8);
	ch = rf24g_hop_channel(ch); CHECK(ch == 12);
	ch = rf24g_hop_channel(ch); CHECK(ch == 0);

	/* Offset 3 visits 3 -> 7 -> 11 -> 15 -> 3 */
	CHECK(rf24g_hop_channel(15) == 3);
}

static void test_access_codes(void)
{
	uint32_t lo4 = 0;
	uint8_t b4 = 0;

	/* XIP 0x20009998: (pair_id & 0xFFFFFF00) | 0x77, and pair_id & 0xFF */
	rf24g_access_code_normal(0x123456ABu, &lo4, &b4);
	CHECK(lo4 == 0x12345677u);
	CHECK(b4 == 0xABu);
}

static void test_pair_req_matches_stock_ram(void)
{
	uint8_t buf[RF24G_TX_BUF_SIZE];
	/* Static .data template at RAM 0x807D8..0x807E8 before ILM 0x4554 writes device_id
	 * uses placeholder 0x0C0C0C0C at out[13..16]. Verify exact byte layout. */
	size_t n = rf24g_build_pair_req(buf, 0x0C0C0C0Cu, false);

	static const uint8_t stock_pair[17] = {
		0x07, 0x00, 0x40, 0x00, /* DMA header 0x00400007 */
		0x18, 0x02,             /* RF len=24, hdr=0x02 */
		0x57, 0x80, 0x02,       /* Magic 0x57, subcmd 0x80, type 0x02 */
		0x00, 0x00, 0x00, 0x00, /* FW info/CRC token */
		0x0C, 0x0C, 0x0C, 0x0C  /* device_id slot (RAM 0x807E5) */
	};
	CHECK(n == RF24G_PAIR_FRAME_LEN);
	CHECK(memcmp(buf, stock_pair, sizeof(stock_pair)) == 0);

	/* Active pair request (Fn+F4 long press) sets buf[7] = 0x10 and puts device_id
	 * at buf[13..16] (Stock ILM 0x4554: sw a5, 13(s1)), NOT buf[9..12]. */
	n = rf24g_build_pair_req(buf, 0x02AABBCCu, true);
	CHECK(n == RF24G_PAIR_FRAME_LEN);
	CHECK(buf[7] == 0x10u);
	CHECK(buf[9] == 0x00u && buf[10] == 0x00u && buf[11] == 0x00u && buf[12] == 0x00u);
	CHECK(buf[13] == 0xCCu && buf[14] == 0xBBu && buf[15] == 0xAAu && buf[16] == 0x02u);
}

static void test_short_hid_triple_fec(void)
{
	uint8_t buf[RF24G_TX_BUF_SIZE];
	uint8_t kbd[8] = {0x02, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00}; /* Shift+A */

	size_t n = rf24g_build_short_hid(buf, 0x42u, 0xBEEFu, RF24G_RPT_KEYBOARD, kbd, 8u);
	CHECK(n == RF24G_DATA_FRAME_LEN);
	/* DMA header 0x0080000D + RF header 0x31 0x06 */
	CHECK(buf[0] == 0x0Du && buf[1] == 0x00u && buf[2] == 0x80u && buf[3] == 0x00u);
	CHECK(buf[4] == 0x31u && buf[5] == 0x06u);

	/* Sub-packet fields */
	CHECK(buf[6] == RF24G_FRAME_SHORT_HID);
	CHECK(buf[7] == 0x42u);
	CHECK(buf[8] == 0xEFu && buf[9] == 0xBEu);
	CHECK(buf[10] == RF24G_RPT_KEYBOARD);
	CHECK(buf[11] == 8u);
	CHECK(memcmp(&buf[12], kbd, 8u) == 0);

	/* CRC-16 check */
	uint16_t crc = rf24g_crc16(&buf[6], 14u);
	CHECK(buf[20] == (crc & 0xFFu) && buf[21] == ((crc >> 8) & 0xFFu));

	/* All 3 copies identical (offsets 6, 22, 38) */
	CHECK(memcmp(&buf[6], &buf[22], 16u) == 0);
	CHECK(memcmp(&buf[6], &buf[38], 16u) == 0);
}

static void test_nkro_double_fec(void)
{
	uint8_t buf[RF24G_TX_BUF_SIZE];
	uint8_t nkro[15];
	for (int i = 0; i < 15; i++) {
		nkro[i] = (uint8_t)(0x10 + i);
	}

	size_t n = rf24g_build_nkro_hid(buf, 0x07u, 0x1234u, nkro);
	CHECK(n == RF24G_DATA_FRAME_LEN);
	CHECK(buf[6] == RF24G_FRAME_NKRO_HID);
	CHECK(buf[7] == 0x07u);
	CHECK(buf[10] == RF24G_RPT_NKRO);
	CHECK(buf[11] == 15u);
	CHECK(memcmp(&buf[12], nkro, 15u) == 0);
	uint16_t crc = rf24g_crc16(&buf[6], 22u);
	CHECK(buf[28] == (crc & 0xFFu) && buf[29] == ((crc >> 8) & 0xFFu));

	/* Both 24-byte copies identical (offsets 6 and 30) */
	CHECK(memcmp(&buf[6], &buf[30], 24u) == 0);
}

static void test_rx_ack_and_fec_recovery(void)
{
	uint8_t rx[32];
	memset(rx, 0, sizeof(rx));

	/* Build valid 5-byte short ACK sub-packet: seq=0x19, magic=0x82, CapsLock+NumLock=0x03 */
	uint8_t sub[5] = {0x19u, RF24G_ACK_SHORT_MAGIC, 0x03u, 0, 0};
	uint16_t crc = rf24g_crc16(sub, 3u);
	sub[3] = (uint8_t)(crc & 0xFFu);
	sub[4] = (uint8_t)((crc >> 8) & 0xFFu);

	memcpy(&rx[6], sub, 5u);
	memcpy(&rx[11], sub, 5u);
	memcpy(&rx[16], sub, 5u);

	/* Corrupt copies 1 and 2 to prove copy 3 FEC recovery works */
	rx[6] ^= 0xFFu;
	rx[12] ^= 0xFFu;

	struct rf24g_rx_result res;
	CHECK(rf24g_parse_rx(rx, sizeof(rx), false, 0u, &res));
	CHECK(res.kind == RF24G_RX_SHORT_ACK);
	CHECK(res.seq == 0x19u);
	CHECK(res.hid_leds == 0x03u);

	/* Corrupt copy 3 as well -> must fail */
	rx[18] ^= 0x01u;
	CHECK(!rf24g_parse_rx(rx, sizeof(rx), false, 0u, &res));
}

static void test_rx_pairing_ack(void)
{
	uint8_t rx[32];
	memset(rx, 0, sizeof(rx));
	rx[8] = RF24G_ACK_PAIR_TYPE;
	rx[14] = 0xAAu;
	/* pair_id = 0xDEADBEEF at rx[17..20] */
	rx[17] = 0xEFu; rx[18] = 0xBEu; rx[19] = 0xADu; rx[20] = 0xDEu;
	/* echoed device_id = 0x02AABBCC at rx[21..24] */
	rx[21] = 0xCCu; rx[22] = 0xBBu; rx[23] = 0xAAu; rx[24] = 0x02u;

	struct rf24g_rx_result res;
	CHECK(rf24g_parse_rx(rx, sizeof(rx), true, 0x02AABBCCu, &res));
	CHECK(res.kind == RF24G_RX_PAIR_ACK);
	CHECK(res.pair_id == 0xDEADBEEFu);
	CHECK(res.pair_extra == 0xAAu);

	/* Mismatched echoed device_id rejected (prevents accepting another device's ACK) */
	CHECK(!rf24g_parse_rx(rx, sizeof(rx), true, 0x02112233u, &res));
	rx[24] = 0x03u;
	CHECK(!rf24g_parse_rx(rx, sizeof(rx), true, 0x02AABBCCu, &res));
}

static void test_state_machine_flow(void)
{
	struct rf24g_state st;
	rf24g_state_init(&st, 0x00112233u, 0u);
	CHECK(st.device_id == 0x02112233u);
	CHECK(st.mode == RF24G_MODE_IDLE);

	/* Enter pairing */
	rf24g_start_pairing(&st, true);
	CHECK(st.mode == RF24G_MODE_PAIRING);
	CHECK(rf24g_prepare_tx(&st, false));
	CHECK(st.tx_len == RF24G_PAIR_FRAME_LEN);
	CHECK(st.tx_buf[7] == 0x10u);

	/* First 2 timeouts stay on ch 0 (File 0x115BA..0x115C2: hop only when cnt > 2) */
	rf24g_on_timeout(&st);
	CHECK(st.ch_idx == 0);
	rf24g_on_timeout(&st);
	CHECK(st.ch_idx == 0);
	/* 3rd timeout hops +4 */
	rf24g_on_timeout(&st);
	CHECK(st.ch_idx == 4);

	/* Pairing ACK echoes st.device_id (0x02112233) at rx[21..24] and transitions to NORMAL */
	uint8_t pair_rx[32] = {0};
	pair_rx[8] = RF24G_ACK_PAIR_TYPE;
	pair_rx[17] = 0x78u; pair_rx[18] = 0x56u; pair_rx[19] = 0x34u; pair_rx[20] = 0x12u;
	pair_rx[21] = 0x33u; pair_rx[22] = 0x22u; pair_rx[23] = 0x11u; pair_rx[24] = 0x02u;
	struct rf24g_rx_result res;
	CHECK(rf24g_on_rx(&st, pair_rx, sizeof(pair_rx), &res));
	CHECK(st.mode == RF24G_MODE_NORMAL);
	CHECK(st.pair_id == 0x12345678u);
	CHECK(st.timeout_cnt == 0);
	CHECK(st.resync_needed);
	st.resync_needed = false;

	/* Enqueue 6KRO keypress, send, 3 timeouts (retransmit same seq, hop on 3rd), then ACK */
	uint8_t kbd[8] = {0, 0, 0x04, 0, 0, 0, 0, 0};
	CHECK(rf24g_enqueue(&st, RF24G_RPT_KEYBOARD, kbd, 8u));
	CHECK(rf24g_queue_count(&st) == 1);
	CHECK(rf24g_prepare_tx(&st, false));
	uint8_t sent_seq = st.seq;
	CHECK(st.has_pending_frame);

	rf24g_on_timeout(&st);
	CHECK(st.ch_idx == 4); /* 1st timeout stays on channel */
	rf24g_on_timeout(&st);
	CHECK(st.ch_idx == 4); /* 2nd timeout stays on channel */
	rf24g_on_timeout(&st);
	CHECK(st.ch_idx == 8); /* 3rd timeout hops +4 */
	CHECK(rf24g_prepare_tx(&st, false));
	CHECK(st.seq == sent_seq); /* Must retransmit without incrementing seq! */

	/* Wrong-seq ACK must be rejected and keep has_pending_frame true */
	uint8_t bad_seq_rx[32] = {0};
	bad_seq_rx[6] = (uint8_t)(sent_seq + 1u);
	bad_seq_rx[7] = RF24G_ACK_SHORT_MAGIC;
	bad_seq_rx[8] = 0x02u;
	uint16_t bad_crc = rf24g_crc16(&bad_seq_rx[6], 3u);
	bad_seq_rx[9] = (uint8_t)(bad_crc & 0xFFu);
	bad_seq_rx[10] = (uint8_t)((bad_crc >> 8) & 0xFFu);
	CHECK(!rf24g_on_rx(&st, bad_seq_rx, sizeof(bad_seq_rx), &res));
	CHECK(!res.acked);
	CHECK(st.has_pending_frame);

	/* Matching-seq ACK clears has_pending_frame, sets res.acked, updates LEDs */
	uint8_t ack_rx[32] = {0};
	ack_rx[6] = sent_seq;
	ack_rx[7] = RF24G_ACK_SHORT_MAGIC;
	ack_rx[8] = 0x02u; /* CapsLock ON */
	uint16_t crc = rf24g_crc16(&ack_rx[6], 3u);
	ack_rx[9] = (uint8_t)(crc & 0xFFu);
	ack_rx[10] = (uint8_t)((crc >> 8) & 0xFFu);

	CHECK(rf24g_on_rx(&st, ack_rx, sizeof(ack_rx), &res));
	CHECK(res.acked);
	CHECK(!st.has_pending_frame);
	CHECK(st.hid_leds == 0x02u);
	CHECK(st.timeout_cnt == 0);

	/* Queue empty, allow_poll=false -> nothing to send; allow_poll=true -> poll frame */
	CHECK(!rf24g_prepare_tx(&st, false));
	CHECK(rf24g_prepare_tx(&st, true));
	CHECK(st.tx_buf[10] == RF24G_RPT_POLL);
	CHECK(st.has_pending_frame);

	/* A retrying POLL must be preempted immediately when a real HID report is queued */
	rf24g_on_timeout(&st);
	CHECK(st.has_pending_frame);
	CHECK(rf24g_enqueue(&st, RF24G_RPT_KEYBOARD, kbd, 8u));
	CHECK(rf24g_prepare_tx(&st, false));
	CHECK(st.tx_buf[10] == RF24G_RPT_KEYBOARD);
	CHECK(st.pending_entry.report_type == RF24G_RPT_KEYBOARD);
}

static void test_hopping_covers_all_16_channels(void)
{
	struct rf24g_state st;
	rf24g_state_init(&st, 0x00000001u, 0x11223344u);
	bool seen[16] = {false};

	/* Initial channel 0 */
	seen[st.ch_idx] = true;
	/* First 2 timeouts stay on ch 0 */
	rf24g_on_timeout(&st); CHECK(st.ch_idx == 0);
	rf24g_on_timeout(&st); CHECK(st.ch_idx == 0);

	/* First 11 hops stay strictly on Stock's mod-4 lane {4, 8, 12, 0} */
	static const uint8_t lane0[11] = {4, 8, 12, 0, 4, 8, 12, 0, 4, 8, 12};
	for (int i = 0; i < 11; i++) {
		rf24g_on_timeout(&st);
		CHECK(st.ch_idx == lane0[i]);
		seen[st.ch_idx] = true;
	}
	/* 12th hop completes 3 full sweeps and shifts +1 to lane 1 (ch 1) */
	rf24g_on_timeout(&st);
	CHECK(st.ch_idx == 1);
	seen[st.ch_idx] = true;

	/* Continuing 36 more hops covers all remaining lanes (lanes 1, 2, 3) */
	for (int i = 0; i < 36; i++) {
		rf24g_on_timeout(&st);
		seen[st.ch_idx] = true;
	}
	for (int i = 0; i < 16; i++) {
		CHECK(seen[i]);
	}
}

static void test_isr_crc_overlength_and_timeout_dispatch(void)
{
	uint8_t pkt[128];
	size_t total = 0;

	/* Valid packet: rf_len=16 -> total=31, status byte at pkt[30] bit 0 == 0 */
	memset(pkt, 0, sizeof(pkt));
	pkt[4] = 16u;
	pkt[16u + 14u] = 0x00u;
	CHECK(rf24g_rx_pkt_crc_ok(pkt, sizeof(pkt), &total));
	CHECK(total == 31u);

	/* Bad hardware CRC: status byte bit 0 == 1 -> rejected */
	pkt[16u + 14u] = 0x01u;
	CHECK(!rf24g_rx_pkt_crc_ok(pkt, sizeof(pkt), &total));

	/* Overlength: rf_len=63 -> total=78 > 64 -> rejected */
	pkt[4] = 63u;
	CHECK(!rf24g_rx_pkt_crc_ok(pkt, 64u, &total));

	/* Simulated ISR dispatch: CRC error invokes timeout callback and clears tx_in_flight */
	struct rf24g_state st;
	rf24g_state_init(&st, 0x00000001u, 0x11223344u);
	uint8_t kbd[8] = {0, 0, 0x04, 0, 0, 0, 0, 0};
	CHECK(rf24g_enqueue(&st, RF24G_RPT_KEYBOARD, kbd, 8u));
	CHECK(rf24g_prepare_tx(&st, false));
	CHECK(st.tx_in_flight);

	pkt[4] = 16u;
	pkt[16u + 14u] = 0x01u; /* CRC error */
	if (rf24g_rx_pkt_crc_ok(pkt, sizeof(pkt), &total)) {
		rf24g_on_rx(&st, pkt, total, NULL);
	} else {
		rf24g_on_timeout(&st);
	}
	CHECK(!st.tx_in_flight);
	CHECK(st.has_pending_frame);
	CHECK(st.retry_cnt == 1u);
}

static void test_stuck_key_retry_drop_resync(void)
{
	struct rf24g_state st;
	rf24g_state_init(&st, 0x00000001u, 0x11223344u);

	uint8_t kbd_release[8] = {0};
	CHECK(rf24g_enqueue(&st, RF24G_RPT_KEYBOARD, kbd_release, 8u));
	CHECK(rf24g_prepare_tx(&st, false));
	CHECK(st.has_pending_frame);
	CHECK(!st.resync_needed);

	/* 64 consecutive timeouts drop the frame and request a full-state resync */
	for (int i = 0; i < 64; i++) {
		rf24g_on_timeout(&st);
	}
	CHECK(!st.has_pending_frame);
	CHECK(st.resync_needed);
	CHECK(st.retry_cnt == 0);

	/* Stock fixed-header ACK (sub[0]=0x57) also succeeds */
	CHECK(rf24g_enqueue(&st, RF24G_RPT_KEYBOARD, kbd_release, 8u));
	CHECK(rf24g_prepare_tx(&st, false));
	uint8_t ack57[32] = {0};
	ack57[6] = RF24G_ACK_HDR_MAGIC;
	ack57[7] = RF24G_ACK_SHORT_MAGIC;
	ack57[8] = 0x00u;
	uint16_t crc = rf24g_crc16(&ack57[6], 3u);
	ack57[9] = (uint8_t)(crc & 0xFFu);
	ack57[10] = (uint8_t)((crc >> 8) & 0xFFu);
	struct rf24g_rx_result res;
	(void)rf24g_on_rx(&st, ack57, sizeof(ack57), &res);
	CHECK(res.acked);
	CHECK(!st.has_pending_frame);
}

int main(void)
{
	test_crc16_modbus();
	test_channels_and_hopping();
	test_access_codes();
	test_pair_req_matches_stock_ram();
	test_short_hid_triple_fec();
	test_nkro_double_fec();
	test_rx_ack_and_fec_recovery();
	test_rx_pairing_ack();
	test_state_machine_flow();
	test_hopping_covers_all_16_channels();
	test_isr_crc_overlength_and_timeout_dispatch();
	test_stuck_key_retry_drop_resync();

	if (fails) {
		fprintf(stderr, "FAILED (%d assertions)\n", fails);
		return 1;
	}
	printf("OK\n");
	return 0;
}
