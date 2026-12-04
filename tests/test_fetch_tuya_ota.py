"""Regression checks for read-only OTA discovery; no live requests."""
import contextlib
import io
import os
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import AsyncMock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
try:
    import fetch_tuya_ota as ota
except ModuleNotFoundError as error:
    raise unittest.SkipTest(f"{error.name} missing; run with uv, see README") from error


class DiscoveryTests(unittest.IsolatedAsyncioTestCase):
    def client(self, *responses):
        return SimpleNamespace(
            _call=AsyncMock(side_effect=responses),
            get_device_credentials=AsyncMock(return_value=SimpleNamespace(sec_key="test-key")),
        )

    async def test_device_query_runs_without_version_report(self):
        metadata = [{"type": "0", "currentVersion": "6.1.23", "upgradeStatus": 1}]
        client = self.client(metadata, metadata)
        offer = {"type": 0, "version": "6.1.24", "cdnUrl": "https://example.com/ota.bin"}
        with patch.object(ota, "device_call", AsyncMock(return_value=offer)) as device:
            current, actual, queries = await ota.query_ota(client, "test-device")
        self.assertEqual(current, "6.1.23")
        self.assertEqual(actual, offer)
        self.assertEqual(len(queries), 3)
        device.assert_awaited_once_with(client, "test-device", "test-key",
                                        "tuya.device.upgrade.get", "4.4", {"type": 0})

    async def test_new_endpoint_unavailable_uses_legacy(self):
        offer = {"type": 0, "currentVersion": "6.1.23", "url": "https://example.com/ota.bin"}
        client = self.client(RuntimeError("sensitive request text"), {"result": [offer]})
        with patch.object(ota, "device_call", AsyncMock()) as device:
            current, actual, queries = await ota.query_ota(client, "test-device")
        self.assertEqual(actual, offer)
        self.assertEqual(current, "6.1.23")
        self.assertEqual(queries[0]["errorType"], "RuntimeError")
        self.assertNotIn("sensitive", str(queries))
        device.assert_not_awaited()

    async def test_debug_queries_all_sources_and_redacts_credentials(self):
        offer = {"type": 0, "currentVersion": "6.1.23", "url": "https://example.com/ota.bin",
                 "secKey": "secret", "localKey": "secret", "devId": "private-id"}
        client = self.client([offer], [offer])
        with patch.object(ota, "device_call", AsyncMock(return_value=offer)) as device:
            _, _, queries = await ota.query_ota(client, "test-device", debug=True)
        self.assertEqual(len(queries), 3)
        self.assertNotIn("secret", str(queries))
        self.assertNotIn("private-id", str(queries))
        device.assert_awaited_once()

    async def test_unusable_offer_does_not_hide_full_ota(self):
        full = {"type": 0, "version": "6.1.24", "url": "https://example.com/full.bin"}
        for rejected in (dict(full, diffOta=True), dict(full, url="http://example.com/full.bin")):
            with self.subTest(rejected=rejected):
                client = self.client([rejected], [full])
                current, offer, queries = await ota.query_ota(client, "test-device")
                self.assertEqual(offer, full)
                self.assertEqual(len(queries), 2)
                client.get_device_credentials.assert_not_awaited()

    async def test_other_channel_is_not_downloaded_as_camera_firmware(self):
        other = {"type": 9, "version": "1.0", "url": "https://example.com/mcu.bin"}
        client = self.client([other], [other])
        with patch.object(ota, "device_call", AsyncMock(return_value=other)):
            _, offer, _ = await ota.query_ota(client, "test-device")
        self.assertEqual(offer, {})

    async def test_normal_run_never_spoofs_when_no_url(self):
        client = self.client()
        client.login_with_password = AsyncMock()
        client.get_local_keys = AsyncMock(return_value=[{"device_id": "test-device"}])
        with tempfile.TemporaryDirectory() as directory:
            args = SimpleNamespace(output=Path(directory), debug=False, email="test@example.com",
                                   country="31", device="test-device", allow_version_report=False)
            with patch.dict(os.environ, {"TUYA_PASSWORD": "test-password"}), \
                 patch.object(ota.TuyaPasswordClient, "for_application", return_value=client), \
                 patch.object(ota, "query_ota", AsyncMock(return_value=("6.1.23", {}, []))), \
                 patch.object(ota, "fallback", AsyncMock()) as fallback, \
                 contextlib.redirect_stdout(io.StringIO()):
                with self.assertRaisesRegex(ota.Error, "reported version unchanged"):
                    await ota.run(args)
            fallback.assert_not_awaited()
            self.assertFalse((args.output / "restore.json").exists())

    async def test_debug_ignores_version_report_opt_in(self):
        client = self.client()
        client.login_with_password = AsyncMock()
        client.get_local_keys = AsyncMock(return_value=[{"device_id": "test-device"}])
        with tempfile.TemporaryDirectory() as directory:
            args = SimpleNamespace(output=Path(directory), debug=True, email="test@example.com",
                                   country="31", device="test-device", allow_version_report=True)
            with patch.dict(os.environ, {"TUYA_PASSWORD": "test-password"}), \
                 patch.object(ota.TuyaPasswordClient, "for_application", return_value=client), \
                 patch.object(ota, "query_ota", AsyncMock(return_value=("6.1.23", {}, []))), \
                 patch.object(ota, "fallback", AsyncMock()) as fallback, \
                 contextlib.redirect_stdout(io.StringIO()):
                await ota.run(args)
            fallback.assert_not_awaited()


class URLTests(unittest.TestCase):
    def test_cdn_url_and_https_preference(self):
        self.assertEqual(ota.download_url({"url": "http://example.com/ota.bin",
                                          "cdnUrl": "https://example.com/ota.bin"}),
                         "https://example.com/ota.bin")
        self.assertEqual(ota.download_url({"cdnUrl": "https://example.com/ota.bin"}),
                         "https://example.com/ota.bin")
        self.assertIsNone(ota.download_url({}))


if __name__ == "__main__":
    unittest.main()
