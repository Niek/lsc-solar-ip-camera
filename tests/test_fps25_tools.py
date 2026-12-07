"""Offline tests: synthetic /proc and a private loopback ISP fixture, never a camera."""
import os
from pathlib import Path
import shutil
import socketserver
import struct
import subprocess
import tempfile
import threading
import unittest

TOOLS = Path(__file__).resolve().parents[1] / "tools" / "fps25"


class RtspOwnerTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.proc = Path(self.tmp.name)
        (self.proc / "net").mkdir()
        self.tcp("0A")

    def tcp(self, state):
        (self.proc / "net/tcp").write_text(
            f"  0: 00000000:216A 00000000:0000 {state} 00000000:00000000 00:00000000 00000000 0 0 12345 1\n"
        )

    def process(self, pid, inode, exe="/tmp/sdcard/custom/bin/rtsp_server"):
        p = self.proc / str(pid)
        (p / "fd").mkdir(parents=True)
        (p / "comm").write_text("rtsp_server\n")
        (p / "exe").symlink_to(exe)
        (p / "fd/4").symlink_to(f"socket:[{inode}]")

    def resolve(self):
        return subprocess.run(
            ["sh", "-c", '. "$1"; rtsp_owner "$2"', "sh", str(TOOLS / "rtsp-owner.sh"), str(self.proc)],
            capture_output=True, text=True, timeout=5,
        )

    def test_listener_not_client(self):
        self.process(42, 12345)
        self.process(43, 12346)
        r = self.resolve()
        self.assertEqual((r.returncode, r.stdout.strip()), (0, "42"))

    def test_ambiguous_owner_rejected(self):
        self.process(42, 12345)
        self.process(43, 12345)
        self.assertNotEqual(self.resolve().returncode, 0)

    def test_unrelated_executable_rejected(self):
        self.process(42, 12345, "/other/rtsp_server")
        self.assertNotEqual(self.resolve().returncode, 0)

    def test_nonlistener_rejected(self):
        self.tcp("01")
        self.process(42, 12345)
        self.assertNotEqual(self.resolve().returncode, 0)


def profile(fps=15):
    result = bytearray((i * 13 + 7) % 256 for i in range(1852))
    result[:4] = bytes((20, 0, 0x3c, 7))
    limit = {10: 3399, 15: 2266, 25: 1354}[fps]
    struct.pack_into("<6i", result, 1828, fps, limit, 12, fps, limit, 12)
    return bytes(result)


class MockISP(socketserver.StreamRequestHandler):
    def handle(self):
        request = self.rfile.read(6)
        if request == bytes((20, 0, 0, 0, 0, 0)):
            self.wfile.write(bytes((20, 0, 1, 0, 0, 0, 0x3c, 7, 0, 0)) + self.server.profile)
        elif request == bytes((20, 0, 2, 0, 0, 0)):
            if self.rfile.read(4) != bytes((0x3c, 7, 0, 0)):
                raise ValueError("bad SET length")
            body = self.rfile.read(1852)
            if len(body) != 1852:
                raise ValueError("short SET")
            self.server.writes.append(body)
            if not self.server.ignore_set:
                self.server.profile = body
            self.wfile.write(bytes((20, 0, 3, 0, 0, 0, 4, 0, 0, 0)) + struct.pack("<i", self.server.status))
        else:
            raise ValueError("unexpected request")


@unittest.skipUnless(shutil.which(os.environ.get("CC", "cc")) and os.name == "posix" and Path("/proc/uptime").is_file(), "Linux host C compiler required")
class SensorProtocolTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        cls.build = Path(cls.tmp.name)
        try:
            cls.server = socketserver.TCPServer(("127.0.0.1", 0), MockISP)
        except OSError as error:
            raise unittest.SkipTest(f"private loopback unavailable: {error}") from error
        cls.addClassCleanup(cls.server.server_close)
        port = cls.server.server_address[1]
        for name in ("isp20-get", "isp20-trial"):
            subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2", f"-DISP20_PORT={port}", "-DTEST_WINDOW=3", str(TOOLS / f"{name}.c"), "-o", str(cls.build / name)], check=True)
        thread = threading.Thread(target=cls.server.serve_forever, daemon=True)
        thread.start()
        cls.addClassCleanup(thread.join, 5)
        cls.addClassCleanup(cls.server.shutdown)

    def setUp(self):
        self.server.profile = profile()
        self.server.status = 0
        self.server.ignore_set = False
        self.server.writes = []

    def trial(self, original, *args):
        return subprocess.run([str(self.build / "isp20-trial"), *args], input=original, capture_output=True, timeout=10)

    def test_get_exact(self):
        r = subprocess.run([str(self.build / "isp20-get")], capture_output=True, timeout=5)
        self.assertEqual((r.returncode, r.stdout), (0, profile()))

    def test_ambiguous_error_rolls_back_exactly(self):
        self.server.status = 0x109
        r = self.trial(profile())
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn(b"applied readback matched", r.stdout)
        self.assertIn(b"restore readback matched", r.stdout)
        self.assertEqual(self.server.writes, [profile(25), profile()])
        self.assertEqual(self.server.profile, profile())

    def test_success_without_change_not_accepted(self):
        self.server.ignore_set = True
        r = self.trial(profile())
        self.assertNotIn(b"applied readback matched", r.stdout)
        self.assertIn(b"reason=readback-mismatch", r.stdout)
        self.assertEqual(self.server.profile, profile())

    def test_stale_baseline_no_write(self):
        self.server.profile = profile(10)
        r = self.trial(profile())
        self.assertNotEqual(r.returncode, 0)
        self.assertEqual(self.server.writes, [])

    def test_restore_only(self):
        self.server.profile = profile(25)
        r = self.trial(profile(), "--restore")
        self.assertEqual(r.returncode, 0, r.stdout)
        self.assertEqual(self.server.writes, [profile()])
        self.assertEqual(self.server.profile, profile())

    def test_unknown_profile_no_write(self):
        original = bytearray(profile())
        struct.pack_into("<i", original, 1828, 20)
        r = self.trial(bytes(original))
        self.assertNotEqual(r.returncode, 0)
        self.assertEqual(self.server.writes, [])


if __name__ == "__main__":
    unittest.main()
