"""Bridge backup tests using only synthetic data and mocked transports."""
import contextlib
import io
from pathlib import Path
import struct
import tempfile
import unittest
from unittest import mock

import backup_stock as backup
import ota_flasher as ota
import prepare_ota
import rainy75_rgb
import restore_original as smp


def fixture():
    body = bytearray(512)
    body[6:8] = prepare_ota.CRC_TYPE_VALUE
    struct.pack_into("<I", body, 0x18, len(body) + 4)
    body[0x20:0x24] = b"KNLT"
    return bytes(body) + struct.pack("<I", prepare_ota.telink_crc32(body))


class Bank:
    def __init__(self, data):
        self.data = bytearray(data)

    def flash_read(self, off, count):
        assert 0 < count <= 256 and 0 <= off < off + count <= len(self.data)
        return 0, bytes(self.data[off:off + count])


class BackupTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.directory = Path(tmp.name)
        self.image = fixture()
        self.crc, = struct.unpack_from("<I", self.image, len(self.image) - 4)
        self.sidecar = self.directory / "stock.crc"
        self.sidecar.write_text(f"{self.crc:08x}\n")
        self.target = self.directory / "firmware_ota.bin"
        self.bank = Bank(self.image)
        self.bank.data[0x20] = 0

    def test_inactive_marker_and_retry(self):
        with contextlib.redirect_stdout(io.StringIO()):
            backup.backup_stock(self.bank, self.directory)
            backup.backup_stock(self.bank, self.directory)
        self.assertEqual(self.target.read_bytes(), self.image)
        self.assertEqual(self.target.stat().st_mode & 0o077, 0)
        self.assertEqual(self.bank.data[0x20], 0)

    def test_active_marker(self):
        self.assertEqual(backup.read_stock(Bank(self.image), self.crc), self.image)

    def test_bad_header_or_crc(self):
        for pos in (6, 0x20, 0x21, 0x60, -1):
            with self.subTest(pos=pos), self.assertRaises(ValueError):
                bank = Bank(self.image)
                bank.data[pos] ^= 1
                backup.read_stock(bank, self.crc)
        with self.assertRaises(ValueError):
            backup.read_stock(self.bank, self.crc ^ 1)

    def test_invalid_length_stops_at_header(self):
        for size in (0, 36, 512, backup.BANK_SIZE + 4):
            with self.subTest(size=size), self.assertRaises(ValueError):
                struct.pack_into("<I", self.bank.data, 0x18, size)
                backup.read_stock(self.bank, self.crc)

    def test_failed_or_short_read(self):
        for reply in ((-1, self.image[:36]), (0, b"")):
            with self.subTest(reply=reply), self.assertRaises(ValueError):
                backup.read_stock(mock.Mock(flash_read=mock.Mock(return_value=reply)), self.crc)

    def test_reads_must_match(self):
        original = backup.read_bank

        def changing(client, size):
            data = original(client, size)
            if size == len(self.image):
                client.data[0x80] ^= 1
            return data

        with mock.patch.object(backup, "read_bank", changing), self.assertRaisesRegex(ValueError, "changed"):
            backup.backup_stock(self.bank, self.directory)
        self.assertFalse(self.target.exists())

    def test_never_replace_an_existing_backup(self):
        self.target.write_bytes(b"keep")
        with self.assertRaises(ValueError):
            backup.backup_stock(self.bank, self.directory)
        self.assertEqual(self.target.read_bytes(), b"keep")

    def test_crc_persisted_before_ota(self):
        self.sidecar.unlink()
        args = ["ota_flasher.py", "--yes", "--stock-crc-file", str(self.sidecar), str(self.target)]
        self.target.write_bytes(self.image)

        def start(dev, data):
            self.assertEqual(int(self.sidecar.read_text(), 16), self.crc)
            return True

        with mock.patch("sys.argv", args), mock.patch.object(ota, "open_device"), \
                mock.patch.object(ota.os, "close"), mock.patch.object(ota, "get_fw_version") as query, \
                mock.patch.object(ota, "flash_firmware", side_effect=start) as flash, \
                contextlib.redirect_stdout(io.StringIO()):
            query.return_value = (None, None)
            with self.assertRaises(SystemExit):
                ota.main()
            flash.assert_not_called()
            query.return_value = (0, self.crc)
            ota.main()
            flash.assert_called_once()

    @contextlib.contextmanager
    def stage_two(self, product="Rainy 75 Bridge"):
        app = self.directory / "combined.bin"
        app.write_bytes(self.image)
        args = ["restore_original.py", "--yes", "--no-verify", "--port", "/dev/ttyACM0",
                "--backup-stock", str(self.directory), str(app)]
        with mock.patch("sys.argv", args), mock.patch.object(smp, "SMPClient") as client, \
                mock.patch.object(smp, "restore_firmware") as stage, mock.patch.object(smp.time, "sleep"), \
                mock.patch.object(rainy75_rgb, "sysfs_product", return_value=product), \
                mock.patch.object(rainy75_rgb, "sysfs_interface", return_value=0), \
                contextlib.redirect_stdout(io.StringIO()):
            client.return_value.flash_read.side_effect = self.bank.flash_read
            yield stage

    def test_backup_before_staging(self):
        def stage(client, data, verify):
            self.assertFalse(verify)
            self.assertEqual(self.target.read_bytes(), self.image)
            return True

        with self.stage_two() as write:
            write.side_effect = stage
            smp.main()
            write.assert_called_once()

    def test_no_staging_if_backup_fails_even_with_yes_and_no_verify(self):
        with self.stage_two() as write:
            with mock.patch.object(backup.os, "link", side_effect=OSError("disk full")), \
                    self.assertRaises(SystemExit):
                smp.main()
            self.assertFalse(self.target.exists())
            self.sidecar.unlink()
            with self.assertRaises(SystemExit):
                smp.main()
            write.assert_not_called()

    def test_do_not_resume_on_zmk(self):
        with self.stage_two("Rainy 75 Pro") as write:
            with self.assertRaises(SystemExit):
                smp.main()
            write.assert_not_called()
