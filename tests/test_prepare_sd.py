"""Offline checks for the 1K first-time SD setup; uses a synthetic stone/main."""
import contextlib
import io
import re
import shutil
import subprocess
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import payload_1k as overflow
import prepare_sd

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
                prepare_sd.main()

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

    def test_power_policy_is_written_to_config(self):
        cases = (("1k", [], "STONE_LOW_POWER=1"),
                 ("1k", ["--no-low-power"], "STONE_LOW_POWER=0"),
                 ("2k", [], "KEEP_AWAKE=0"),
                 ("2k", [], "WAKE_SECONDS=30"),
                 ("2k", ["--no-low-power"], "KEEP_AWAKE=1"))
        with tempfile.TemporaryDirectory() as directory:
            for index, (model, flag, expected) in enumerate(cases):
                card = Path(directory) / str(index)
                self.prepare(model, *flag, card)
                self.assertIn(expected + "\n", (card / "custom/config.sh").read_text())

    def test_2k_payload_uses_stock_sd_hook(self):
        with tempfile.TemporaryDirectory() as directory:
            card = Path(directory) / "card"
            self.prepare("2k", card)
            self.assertTrue((card / "test_shell/lsc.sh").is_file())
            self.assertTrue((card / "custom/bin/rtsp_server").is_file())
            self.assertFalse((card / "factory").exists())

    def test_both_models_serve_main_ch(self):
        with tempfile.TemporaryDirectory() as directory:
            for model in ("1k", "2k"):
                card = Path(directory) / model
                self.prepare(model, card)
                config = (card / "custom/onvif/onvif_simple_server.conf").read_text()
                self.assertIn("name=Profile_0\nwidth=", config)
                self.assertIn("url=rtsp://%s:8554/main_ch\n", config)
                self.assertIn("snapurl=http://%s:8899/snapshot.jpg\n", config)
                self.assertEqual("sub_ch" in config, model == "2k")

    def test_both_models_raise_onvif_motion_events(self):
        with tempfile.TemporaryDirectory() as directory:
            for model in ("1k", "2k"):
                card = Path(directory) / model
                self.prepare(model, card)
                config = (card / "custom/onvif/onvif_simple_server.conf").read_text()
                self.assertIn("topic=tns1:VideoSource/MotionAlarm\n", config)
                self.assertIn("input_file=/tmp/onvif_notify_server/motion_alarm\n", config)
                self.assertTrue((card / "custom/onvif/notify_files/Notify.xml").is_file())
                self.assertTrue((card / "custom/bin/onvif_notify_server").is_file())
            hook = (Path(directory) / "2k/test_shell/lsc.sh").read_text()
            self.assertIn("start_onvif iot0 LSC%20Solar%202K motion\n", hook)
            self.assertIn('"$BIN/ak3918_motion"', hook)

    def test_2k_hook_defines_the_functions_it_starts(self):
        with tempfile.TemporaryDirectory() as directory:
            card = Path(directory)
            self.prepare("2k", card)
            hook = (card / "test_shell/lsc.sh").read_text()
            defined = set(re.findall(r"^(\w+)\(\) \{", hook, re.M))
            started = set(re.findall(r"^\s*(\w+) .*</dev/null.*&$", hook, re.M))
            self.assertEqual(started, {"wifi_watchdog", "hold_wake"})
            self.assertLessEqual(started, defined)

    @unittest.skipUnless(shutil.which("shellcheck"), "shellcheck not installed")
    def test_camera_scripts_pass_shellcheck(self):
        with tempfile.TemporaryDirectory() as directory:
            scripts = []
            for model in ("1k", "2k"):
                card = Path(directory) / model
                self.prepare(model, card)
                scripts += [path for path in card.rglob("*")
                            if path.is_file() and path.read_bytes().startswith((b"#!/bin/sh", b"# "))
                            and path.suffix in ("", ".sh")]
            result = subprocess.run(["shellcheck", "-s", "sh", "-S", "warning", *map(str, scripts)],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout)


if __name__ == "__main__":
    unittest.main()
