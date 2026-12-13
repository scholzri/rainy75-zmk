# Experimental Clean-Room 2.4 GHz USB Dongle Driver (`--rf24g`)

Opt-in, clean-room **Telink Private 2M (2 Mbps GFSK)** 2.4 GHz wireless transport for the unmodified stock **Evision USB dongle (`VID 320F / PID 5088`)** — zero proprietary blobs, zero patches to `zmk-src`, off by default (`CONFIG_RAINY75_RF_24G=n`).

> **Hardware test scope & honest status:**
> - **Tested hardware:** Verified on a physical **Womier SK75 ISO-DE** (Telink TLSR9511 sibling board on the same Evision platform) with its stock Evision `320F:5088` USB dongle. Not yet hardware-tested on a physical Rainy 75 Pro (build compatibility verified for `--iso --rf24g` and `--ansi`).
> - **Verified on hardware:** Live wireless typing, smooth held-key repeat (e.g. Backspace), `BLE ↔ 2.4 GHz ↔ USB` round-trip switching (including BLE PIN pairing & `Fn+Del` bond clear), `Fn+F4` mode toggle + isolated green F4 LED indicator, USB-Safe-Boot recovery, and MCUboot `--test-image` power-cycle rollback — **using the keyboard's existing factory `pair_id` extracted from stock flash `0xFB020`**.
> - **Implemented, NOT yet hardware-tested:** Live re-pairing (`Fn+F4` hold ≥ 2 s), deep-sleep wake-up in 2.4 GHz mode, and long-term battery life comparison.

---

## 1. Building & Safe Testing (`--test-image`)

Always test `--rf24g` with `--test-image` first so MCUboot does not auto-confirm and any power-cycle reverts to your confirmed image:

```bash
# Default build (unpaired, enters pairing mode when toggled):
BUILD_DIR=build-rf24g ./build.sh -p -c --iso --rf24g --test-image

# Optional: reuse an existing factory dongle pairing ID locally (NEVER commit personal IDs):
RF24G_PAIR_ID=0xXXXXXXXX BUILD_DIR=build-rf24g ./build.sh -p -c --iso --rf24g --test-image
```

### Controls

- **`Fn+F4` (short press):** Toggle 2.4 GHz dongle mode ON / OFF (F4 lights solid green for 1.5 s and while `Fn` is held)
- **`Fn+F4` (hold ≥ 2 s):** Enter 2.4 GHz dongle pairing mode (F4 blinks green) — *untested on live dongle*
- **`Fn+F1` / `Fn+F2` / `Fn+F3`:** Switch to BLE profile 1 / 2 / 3 (exits 2.4 GHz cleanly)
- **`Fn+Home`:** `&out OUT_TOG` (USB / BLE toggle)

---

## 2. Reusing Your Factory Dongle `pair_id` (Before First ZMK Boot)

Because live pairing (`Fn+F4` hold ≥ 2 s) has not been hardware-verified yet, you can extract your keyboard's existing 32-bit factory `pair_id` so the stock dongle works immediately without re-pairing.

> **Timing matters:** Stock Evision firmware stores the pairing record in flash sector `0xFB000`. Because ZMK's NVS `storage` partition occupies `0xF0000..0xFE000`, booting ZMK for the first time can overwrite `0xFB000`. Read `0xFB000` **during the Stage-1 OTA bridge step** (after flashing `bridge_ota.bin`, **before** committing `combined.bin` and booting ZMK).

1. While the OTA bridge is running on `/dev/ttyACM0`, read the first 64 bytes of `0xFB000` (read-only):
   ```bash
   python3 reverse/tools/restore_original.py --read 0xFB000 64 --port /dev/ttyACM0
   ```
2. Read the 4-byte **little-endian** `pair_id` at **`0x0FB020`**:
   ```text
   0FB020: 78 56 34 12 00 00 00 00 ...   ->   RF24G_PAIR_ID=0x12345678
   ```
3. Keep your `pair_id` **private and local** (never commit it to git); pass it only via `RF24G_PAIR_ID=0x...` at build time.

---

## 3. Architecture Overview

All 2.4 GHz code lives out-of-tree under `zmk/src/rf_24g/` and `zmk/src/behaviors/behavior_rf_24g.c`:

- **`proto.{h,c}` (pure C11, host-tested in `tests/test_proto.c`):** 16 ISM channels (`2405..2476 MHz`), `+4 mod 16` hopping (3 sweeps on stock `{0, 4, 8, 12}` lane before scanning remaining lanes), CRC-16/MODBUS, triple-FEC short HID / double-FEC NKRO frames, triple-FEC dongle ACKs with HID LED status, retried 10 ms keep-alive `POLL` (preempted immediately when a real HID report is queued), and pairing packet codec.
- **`radio_b91.{h,c}`:** Telink B91 Private 2M modem/baseband setup (`rf_baseband_reset()`, `+9.11 dBm` VBAT PA via `rf_set_power_level_index(RF_POWER_INDEX_P9p11dBm)`, factory 24 MHz XTAL trim read-only from `0xFE000` → `analog 0x8A[5:0]`, `STX2RX` with 400 µs RX timeout). Reuses `openll`'s boot-time DMA0/DMA1 rings (zero runtime `rf_set_rx_dma()`/`rf_set_tx_dma()` calls).
- **`openll/ll_{adv,radio,sched}.{h,c}`:** Clean pause/resume handover (host-tested with `-DCONFIG_RAINY75_RF_24G`) so OpenLL transparently pauses BLE advertising while 2.4 GHz owns RF IRQ 15 and resumes immediately on exit without desynchronizing ZMK's `advertising_status`.
- **`zmk_24g.{h,c}`:** 1000 Hz TX/RX pacing, immediate timeout retransmit, `-Wl,--wrap=zmk_endpoint_send_report` HID suppression and `-Wl,--wrap=zmk_endpoint_set_preferred_transport` explicit-switch exit (zero `zmk-src` patches), **USB-Safe-Boot** (3 s boot delay skips 2.4 GHz auto-restore when a USB host is active so USB recovery is always guaranteed), and resilience to passive BLE-disconnect fallbacks and USB unplug/replug events.
