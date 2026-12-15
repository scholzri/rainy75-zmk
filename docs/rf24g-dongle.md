# Experimental Clean-Room 2.4 GHz USB Dongle Driver (`--rf24g`)

Opt-in, clean-room **Telink Private 2M (2 Mbps GFSK)** 2.4 GHz wireless transport for the unmodified stock **Evision USB dongle (`VID 320F / PID 5088`)** — zero proprietary blobs, zero patches to `zmk-src`, off by default (`CONFIG_RAINY75_RF_24G=n`).

> **Hardware test scope & honest status:**
> - **Tested hardware:** Verified on a physical **Womier SK75 ISO-DE** (Telink TLSR9511 sibling board on the same Evision platform) with its stock Evision `320F:5088` USB dongle. Not yet hardware-tested on a physical Rainy 75 Pro (build compatibility verified for `--iso --rf24g`, `--ansi --rf24g`, and `--iso`).
> - **Verified on hardware:** **Zero-config live dongle pairing** (built with `CONFIG_RAINY75_RF_24G_DEFAULT_PAIR_ID=0x0`: `Fn+F4` hold ≥ 2 s → F4 blinks green → replug `320F:5088` dongle → F4 solid green on Fn layer → immediate wireless typing), smooth held-key repeat (e.g. Backspace), ~4 m error-free wireless range, **deep-sleep entry & wake-up** (`CONFIG_RAINY75_SLEEP=y` with automatic 2.4 GHz restore), `BLE ↔ 2.4 GHz ↔ USB` round-trip switching (including BLE PIN pairing & `Fn+Del` bond clear), `Fn+F4` mode toggle + isolated green F4 LED indicator, USB-Safe-Boot recovery, and MCUboot `--test-image` power-cycle rollback.
> - **Not yet hardware-tested:** Long-term wireless battery life comparison against stock firmware.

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

- **`Fn+Home` (`&out OUT_TOG` — Triple Toggle):** Deterministic 3-way output cycle **`USB → 2.4 GHz → BLE → USB`** (automatically skips only unpaired/unconnected transports; no unexpected timeout jumps).
- **`Fn+F4` (short press):** Direct toggle for 2.4 GHz dongle mode ON / OFF (`F4` lights solid green for 1.5 s and while `Fn` is held).
- **`Fn+F4` (hold ≥ 2 s):** Enter 2.4 GHz dongle pairing mode (`F4` blinks green; plug/replug the Evision dongle → `F4` turns solid green on the Fn layer and typing works immediately).
- **`Fn+F1` / `Fn+F2` / `Fn+F3`:** Switch directly to BLE profile 1 / 2 / 3 (exits 2.4 GHz cleanly).
- **ZMK Studio (`Output Selection`):** Exposes `Toggle Outputs`, `USB Output`, `BLE Output`, and **`2.4GHz Output`** (out-of-tree `rainy,behavior-outputs-24g` override, zero patches to `zmk-src`).

### Transport Status LEDs (`F1–F4`, while `Fn` is held + 1.5 s switch confirmation)

- **Bluetooth active:** Active slot (`F1–F3`) = **bright blue**; background connected BLE slots = dim blue; `F4` neutral.
- **2.4 GHz active:** `F4` = **bright green** (blinks green while pairing); `F1–F3` neutral.
- **USB active:** Exactly **one** key — the paused active wireless slot (`F1–F3` when coming from BLE, or `F4` when coming from 2.4 GHz) — lights **bright orange** (background BLE slots remain dim blue).

---

## 2. Pairing with Your Evision 2.4 GHz Dongle

No flash dump or compile-time `RF24G_PAIR_ID` is required:

1. Unplug the Evision `320F:5088` USB dongle from your PC.
2. Hold **`Fn+F4` for ≥ 2 s** — **F4** blinks **green** (pairing mode).
3. Plug the dongle back into the PC — pairing finishes automatically (`2.4G paired!`), persists the dongle's `pair_id` in Zephyr NVS (`rf24g/pair_id`), switches **F4** to **solid green** (on the Fn layer), and wireless typing works immediately.

### Optional: Pre-configuring an Existing Factory `pair_id` via `RF24G_PAIR_ID`

If you want a fresh build to recognize an already-paired dongle without running `Fn+F4` hold ≥ 2 s, you can optionally read the 4-byte little-endian `pair_id` at `0x0FB020` **during the Stage-1 OTA bridge step** (before first ZMK boot, since ZMK's NVS `storage` partition occupies `0xF0000..0xFE000`):

```bash
python3 reverse/tools/restore_original.py --read 0xFB000 64 --port /dev/ttyACM0
# 0FB020: 78 56 34 12 ... -> RF24G_PAIR_ID=0x12345678
```

Keep any extracted `pair_id` **private and local** (never commit it to git); pass it only via `RF24G_PAIR_ID=0x...` at build time.

---

## 3. Architecture Overview

All 2.4 GHz code lives out-of-tree under `zmk/src/rf_24g/` and `zmk/src/behaviors/behavior_rf_24g.c`:

- **`proto.{h,c}` (pure C11, host-tested in `tests/test_proto.c`):** 16 ISM channels (`2405..2476 MHz`), `+4 mod 16` hopping (3 sweeps on stock `{0, 4, 8, 12}` lane before scanning remaining lanes), CRC-16/MODBUS, triple-FEC short HID / double-FEC NKRO frames, triple-FEC dongle ACKs with HID LED status, retried 10 ms keep-alive `POLL` (preempted immediately when a real HID report is queued), and pairing packet codec.
- **`radio_b91.{h,c}`:** Telink B91 Private 2M modem/baseband setup (`rf_baseband_reset()`, `+9.11 dBm` VBAT PA via `rf_set_power_level_index(RF_POWER_INDEX_P9p11dBm)`, factory 24 MHz XTAL trim read-only from `0xFE000` → `analog 0x8A[5:0]`, `STX2RX` with 400 µs RX timeout). Reuses `openll`'s boot-time DMA0/DMA1 rings (zero runtime `rf_set_rx_dma()`/`rf_set_tx_dma()` calls).
- **`openll/ll_{adv,radio,sched}.{h,c}`:** Clean pause/resume handover (host-tested with `-DCONFIG_RAINY75_RF_24G`) so OpenLL transparently pauses BLE advertising while 2.4 GHz owns RF IRQ 15 and resumes immediately on exit without desynchronizing ZMK's `advertising_status`.
- **`zmk_24g.{h,c}`, `poweroff.c`, `sleep_adapter.c`:** 1000 Hz TX/RX pacing, immediate timeout retransmit, `-Wl,--wrap=zmk_endpoint_send_report` HID suppression and `-Wl,--wrap=zmk_endpoint_set_preferred_transport` explicit-switch exit (zero `zmk-src` patches), **USB-Safe-Boot** (1.5 s boot delay skips 2.4 GHz auto-restore when a USB host is active so USB recovery is always guaranteed), clean deep-sleep radio abort & wireless sleep-policy integration (`CONFIG_RAINY75_SLEEP=y`), and resilience to passive BLE-disconnect fallbacks and USB unplug/replug events.
