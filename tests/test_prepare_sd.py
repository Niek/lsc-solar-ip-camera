"""Offline checks for the 1K first-time SD setup; uses a synthetic stone/main."""
import contextlib
import io
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import build_sd_payload
import build_tuya_dat_overflow as overflow

VADDR = 0x400000


def words(context):
    return b"".join(struct.pack("<I", value) for value, _mask in context)


def synthetic_stone_main() -> tuple[bytes, int]:
    """A minimal MIPS ELF holding the signatures the trigger builder needs."""
    body = bytearray(b"\0" * 0x40)
    body += words(overflow.TUYA_PARSER_PROLOGUE) + b"\0" * 0x40
    body += words(overflow.TUYA_FIRST_FIELD_CLEAR) + b"\0" * 0x400
    gadget = 52 + 32 + len(body) + overflow.SYSTEM_SP20_WORD_INDEX * 4
    body += words(overflow.SYSTEM_SP20_CONTEXT)
    body += b"%[^,],%[^,],%[^,],%[^,],\0"
    size = 52 + 32 + len(body)
    header = b"\x7fELF\x01\x01\x01" + b"\0" * 9
    header += struct.pack("<HHIIIIIHHHHHH", 2, 8, 1, VADDR, 52, 0, 0, 52, 32, 1, 0, 0, 0)
    phdr = struct.pack("<IIIIIIII", 1, 0, VADDR, VADDR, size, size, 5, 0x1000)
    return header + phdr + bytes(body), VADDR + gadget


class PrepareSdTests(unittest.TestCase):
    def prepare(self, *args):
        with patch.object(sys, "argv", ["prepare_sd.py", *map(str, args)]):
            with contextlib.redirect_stdout(io.StringIO()):
                build_sd_payload.main(bundled=True)

    def test_first_time_1k_setup_writes_trigger(self):
        data, gadget = synthetic_stone_main()
        with tempfile.TemporaryDirectory() as directory:
            stone = Path(directory) / "main"
            stone.write_bytes(data)
            card = Path(directory) / "card"
            self.prepare("1k", "--stone-main", stone, card)

            trigger = (card / "tuya.dat").read_bytes()
            self.assertEqual(trigger, overflow.bootstrap_trigger(stone))
            self.assertEqual(struct.unpack_from("<I", trigger, overflow.SAVED_RA_OFFSET_FROM_FIELD)[0], gadget)
            self.assertIn(overflow.BOOTSTRAP_COMMAND + b"\0", trigger)
            self.assertTrue((card / "factory/firstboot.sh").is_file())
            self.assertTrue((card / "custom/bin/patch_stone_main").is_file())
            entrypoint = (card / "custom/scripts/entrypoint_t23.sh").read_text()
            self.assertIn('start_ssh.sh" "$SD"', entrypoint)

    def test_1k_update_has_no_trigger(self):
        with tempfile.TemporaryDirectory() as directory:
            card = Path(directory) / "card"
            self.prepare("1k", card)
            self.assertFalse((card / "tuya.dat").exists())
            self.assertTrue((card / "factory/main").is_file())

    def test_rejects_unrecognized_stone_main(self):
        data, _gadget = synthetic_stone_main()
        mutated = bytearray(data)
        mutated[data.index(words(overflow.TUYA_PARSER_PROLOGUE))] ^= 1
        with tempfile.TemporaryDirectory() as directory:
            stone = Path(directory) / "main"
            stone.write_bytes(mutated)
            with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()):
                self.prepare("1k", "--stone-main", stone, Path(directory) / "card")
            self.assertFalse((Path(directory) / "card/tuya.dat").exists())


if __name__ == "__main__":
    unittest.main()
