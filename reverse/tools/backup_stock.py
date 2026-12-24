"""Read the old Rainy 75 stock image while the OTA bridge runs in bank 1."""

import hashlib
import os
from pathlib import Path
import struct
import tempfile

from prepare_ota import CRC_TYPE_VALUE, TLNK_MAGIC, telink_crc32

BANK_SIZE = 0x40000
PAGE_SIZE = 256


def read_bank(client, size):
    data = bytearray()
    for off in range(0, size, PAGE_SIZE):
        count = min(PAGE_SIZE, size - off)
        rc, block = client.flash_read(off, count)
        if rc != 0 or len(block) != count:
            raise ValueError(f"flash read at {off:#x}: rc={rc}, got {len(block)}/{count} bytes")
        data.extend(block)
    return bytes(data)


def read_stock(client, expected_crc):
    header = read_bank(client, 0x24)
    size, = struct.unpack_from("<I", header, 0x18)
    if not 0x24 + 4 <= size <= BANK_SIZE or (size - 4) % 16:
        raise ValueError(f"invalid bank 0 image size {size:#x}")
    if header[6:8] != CRC_TYPE_VALUE or header[0x20:0x24] not in (TLNK_MAGIC, b"\x00NLT"):
        raise ValueError("unrecognized Telink boot header in bank 0")

    raw = read_bank(client, size)
    if not raw.startswith(header) or read_bank(client, size) != raw:
        raise ValueError("bank 0 changed between reads")

    # Stock OTA can clear the low byte of TLNK when switching banks. Only
    # restore that byte in the host copy. Never touch the on-device marker.
    image = raw[:0x20] + TLNK_MAGIC[:1] + raw[0x21:]
    stored_crc, = struct.unpack_from("<I", image, size - 4)
    if telink_crc32(image[:-4]) != stored_crc or stored_crc != expected_crc:
        raise ValueError("stock CRC mismatch (computed, trailer or pre-OTA query)")
    return image


def backup_stock(client, directory):
    """Publish a verified restore image once. An interrupted install can retry."""
    directory = Path(directory)
    expected_crc = int((directory / "stock.crc").read_text(encoding="ascii"), 16)
    image = read_stock(client, expected_crc)
    target = directory / "firmware_ota.bin"

    # No partial .bin on interruption. A hard link publishes the complete
    # private file atomically without replacing an earlier backup.
    with tempfile.NamedTemporaryFile(dir=directory) as tmp:
        tmp.write(image)
        tmp.flush()
        os.fsync(tmp.fileno())
        try:
            os.link(tmp.name, target)
        except FileExistsError:
            pass  # A retry may find the same backup. Check it below.
    if target.is_symlink() or not target.is_file() or target.read_bytes() != image:
        raise ValueError(f"backup missing or different at {target}")
    dir_fd = os.open(directory, os.O_RDONLY | os.O_DIRECTORY)
    try:
        os.fsync(dir_fd)
    finally:
        os.close(dir_fd)
    print(f"Verified stock backup: {target} ({len(image)} bytes, CRC {expected_crc:08x})")
    print(f"  SHA-256: {hashlib.sha256(image).hexdigest()}")
    return target
