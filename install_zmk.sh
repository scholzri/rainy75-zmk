#!/bin/bash
# Install ZMK firmware on a Rainy 75 Pro running stock Evision firmware.
#
# Two-stage process (all over USB, no EVK/SWS needed):
#   1. OTA-flash a monolithic "bridge" firmware via the stock OTA protocol
#      (B91 boot ROM dual-bank boot: bridge runs from bank 1 at 0x40000)
#   2. Back up stock from bank 0, then write ZMK (MCUboot + app) via flash_mgmt
#      RAM trampoline, then resets into normal MCUboot+ZMK boot
#
# Prerequisites:
#   - Keyboard connected via USB, running stock firmware (VID 320f:5055)
#   - Build everything:  ./build.sh -a --iso   (or --ansi for the ANSI layout)
#
# Usage:
#   ./install_zmk.sh              # interactive (asks for confirmation)
#   ./install_zmk.sh -y           # non-interactive (skip confirmation)
#   ./install_zmk.sh --bridge path/to/bridge_ota.bin --zmk path/to/combined.bin

set -euo pipefail
cd "$(dirname "$0")"

# ── Colors (disabled when stdout is not a terminal) ──────────
if [[ -t 1 ]]; then
    BOLD='\033[1m' RED='\033[0;31m' GREEN='\033[0;32m'
    YELLOW='\033[1;33m' CYAN='\033[0;36m' NC='\033[0m'
else
    BOLD='' RED='' GREEN='' YELLOW='' CYAN='' NC=''
fi
info()   { echo -e "${CYAN}[INFO]${NC} $*"; }
ok()     { echo -e "${GREEN}[ OK ]${NC} $*"; }
warn()   { echo -e "${YELLOW}[WARN]${NC} $*" >&2; }
err()    { echo -e "${RED}[ERR ]${NC} $*" >&2; }
die()    { err "$@"; exit 1; }
header() { echo -e "\n${BOLD}$*${NC}"; }

# ── Defaults ─────────────────────────────────────────────────
BRIDGE_IMAGE="build-bridge/bridge_ota.bin"
ZMK_IMAGE="build/combined.bin"
SERIAL_PORT="${SERIAL_PORT:-}"   # empty: found by USB name, see resolve_serial_port
STOCK_VID="320f"
STOCK_PID="5055"
ZMK_VID="1d50"
ZMK_PID="615e"
AUTO_YES=0
NO_VERIFY=""
BACKUP_DIR=""

# ── Parse arguments ──────────────────────────────────────────
while [[ $# -gt 0 ]]; do
    case "$1" in
        --bridge)    BRIDGE_IMAGE="$2"; shift 2 ;;
        --zmk)       ZMK_IMAGE="$2"; shift 2 ;;
        --port)      SERIAL_PORT="$2"; shift 2 ;;
        --resume)    BACKUP_DIR="${2:?--resume needs the original backup directory}"; shift 2 ;;
        --no-verify) NO_VERIFY="--no-verify"; shift ;;
        -y|--yes)    AUTO_YES=1; shift ;;
        --help|-h)
            echo "Usage: $0 [-y] [--bridge OTA_IMAGE] [--zmk COMBINED_IMAGE] [--port /dev/ttyACMx] [--resume BACKUP_DIR]"
            exit 0 ;;
        *) die "Unknown option: $1" ;;
    esac
done

# ── Validate prerequisites ───────────────────────────────────
[[ -f "$ZMK_IMAGE" ]] || die "Missing ZMK image: $ZMK_IMAGE"
if [[ -n "$BACKUP_DIR" ]]; then
    [[ -s "$BACKUP_DIR/stock.crc" ]] || die "Missing original stock CRC in $BACKUP_DIR"
else
    [[ -f "$BRIDGE_IMAGE" ]] || die "Missing bridge image: $BRIDGE_IMAGE"
fi

check_usb() {
    lsusb -d "$1:$2" >/dev/null 2>&1
}

wait_for_usb() {
    local vid="$1" pid="$2" desc="$3" timeout="${4:-30}"
    info "Waiting for $desc..."
    local elapsed=0
    while ! check_usb "$vid" "$pid"; do
        sleep 1
        elapsed=$((elapsed + 1))
        if [[ $elapsed -ge $timeout ]]; then
            die "Timeout waiting for $desc after ${timeout}s"
        fi
    done
    ok "$desc detected (${elapsed}s)"
}

wait_for_serial() {
    local port="$1" timeout="${2:-15}"
    info "Waiting for serial port $port..."
    local elapsed=0
    while [[ ! -e "$port" ]]; do
        sleep 1
        elapsed=$((elapsed + 1))
        if [[ $elapsed -ge $timeout ]]; then
            die "Timeout waiting for $port after ${timeout}s"
        fi
    done
    sleep 2  # CDC ACM stabilization
    ok "Serial port ready"
}

# The keyboard's CDC ACM port: --port / SERIAL_PORT, else found by its USB
# name (ZMK and the bridge both enumerate as "ZMK Project Rainy 75 ..."), so
# another CDC ACM device (an nRF sniffer, a dev board) on /dev/ttyACM0 is
# never written to.
resolve_serial_port() {
    [[ -n "$SERIAL_PORT" ]] && return 0
    local link
    for link in /dev/serial/by-id/usb-ZMK_Project_Rainy_75*; do
        [[ -e "$link" ]] && { SERIAL_PORT=$(readlink -f "$link"); return 0; }
    done
    SERIAL_PORT=/dev/ttyACM0
}

# ── Recovery guidance on failure ─────────────────────────────
cleanup_msg() {
    local rc=$?
    [[ $rc -eq 0 ]] && return
    echo ""
    warn "Installation did not complete."
    if [[ -n "$BACKUP_DIR" && -s "$BACKUP_DIR/stock.crc" ]]; then
        info "If the bridge is still running, retry the backup and Stage 2 with:"
        printf '  ./install_zmk.sh --resume %q --zmk %q\n' "$BACKUP_DIR" "$ZMK_IMAGE"
    fi
}
trap cleanup_msg EXIT

# ── Step 0: Check current state ──────────────────────────────
START_TIME=$SECONDS

header "=== Rainy 75 Pro: Install ZMK ==="

if [[ -n "$BACKUP_DIR" ]]; then
    check_usb "$ZMK_VID" "$ZMK_PID" || die "Connect the original Rainy 75 Bridge to resume."
    info "Resuming from $BACKUP_DIR. The bridge and stock backup will be checked again."
elif check_usb "$ZMK_VID" "$ZMK_PID"; then
    info "Keyboard is already running ZMK (or bridge) firmware."
    info "If you stopped at the bridge, use --resume with the original backup directory."
    resolve_serial_port
    info "To update ZMK, use mcumgr:"
    info "  mcumgr --conntype serial --connstring dev=$SERIAL_PORT,baud=115200 image upload build/zephyr/zmk.signed.bin"
    echo ""
    info "To reinstall from scratch, first restore stock with ./restore_stock.sh <saved-image>"
    exit 0
elif ! check_usb "$STOCK_VID" "$STOCK_PID"; then
    die "Keyboard not found. Expected stock firmware (${STOCK_VID}:${STOCK_PID}) on USB."
else
    info "Stock firmware detected."
    info "  Bridge: $BRIDGE_IMAGE ($(wc -c < "$BRIDGE_IMAGE" | tr -d ' ') bytes)"
fi
info "  ZMK:    $ZMK_IMAGE ($(wc -c < "$ZMK_IMAGE" | tr -d ' ') bytes)"

if [[ $AUTO_YES -eq 0 ]]; then
    echo ""
    info "This will replace the stock firmware with ZMK."
    info "The bridge will back up the stock firmware before ZMK staging. VIA settings are not included."
    read -rp "Proceed? [y/N] " confirm
    if [[ ! "$confirm" =~ ^[Yy]$ ]]; then
        info "Aborted."
        exit 0
    fi
fi

# ── Stage 1: OTA flash the bridge firmware ───────────────────
if [[ -z "$BACKUP_DIR" ]]; then
    header "=== Stage 1/2: OTA flash bridge firmware ==="
    mkdir -p reverse/firmware
    BACKUP_DIR=$(mktemp -d reverse/firmware/stock.XXXXXXXX)
    info "Stock backup directory: $BACKUP_DIR"
    python3 reverse/tools/ota_flasher.py --force --yes --stock-crc-file "$BACKUP_DIR/stock.crc" "$BRIDGE_IMAGE"

    info "Bridge flashed. Keyboard will reboot..."
    wait_for_usb "$ZMK_VID" "$ZMK_PID" "bridge firmware" 30
    sleep 1
fi
resolve_serial_port
wait_for_serial "$SERIAL_PORT" 15

# ── Stage 2: Write ZMK to flash 0x0 via bridge ──────────────
header "=== Stage 2/2: Back up stock, then write ZMK via flash_mgmt ==="
info "Reading bank 0 twice before staging. Keep the keyboard connected."
echo ""
python3 reverse/tools/restore_original.py --yes --port "$SERIAL_PORT" \
    --backup-stock "$BACKUP_DIR" $NO_VERIFY "$ZMK_IMAGE"

# Wait for ZMK to come up after trampoline reset
wait_for_usb "$ZMK_VID" "$ZMK_PID" "ZMK firmware" 30

ELAPSED=$((SECONDS - START_TIME))
echo ""
ok "Installation complete (${ELAPSED}s)"
info "Keyboard is running ZMK firmware."
printf 'To restore this stock firmware: ./restore_stock.sh %q\n' "$BACKUP_DIR/firmware_ota.bin"
