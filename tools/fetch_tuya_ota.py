#!/usr/bin/env -S uv run --script
# /// script
# requires-python = ">=3.10"
# dependencies = ["tuya-mobile==1.2.0"]
# ///
"""Download a Smart Life camera OTA. Read-only by default; never requests installation."""
import argparse
import asyncio
import base64
import getpass
import hashlib
import json
import os
from pathlib import Path
import re
import time
from urllib.parse import urlencode, urljoin

import aiohttp
from cryptography.hazmat.primitives import padding
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
from tuya_mobile import TuyaMobileApp, TuyaPasswordClient


class Error(Exception):
    pass


def unwrap(value):
    while isinstance(value, dict):
        if value.get("success") is False or value.get("errorCode"):
            raise Error("Tuya rejected the request.")
        if "result" not in value:
            break
        value = value["result"]
    return value


def debug_channel(channel):
    """Keep firmware metadata and download URLs, excluding identity and keys."""
    if not isinstance(channel, dict):
        return {"unexpectedType": type(channel).__name__}
    fields = (
        "type", "typeDesc", "currentVersion", "version", "upgradeStatus",
        "upgradeMode", "upgradeType", "devType", "canUpgrade", "remind",
        "hasMore", "fileSize", "size", "md5", "url", "httpsUrl", "cdnUrl",
        "firmwareKey", "diffOta",
    )
    return {key: channel[key] for key in fields if key in channel
            and (channel[key] is None or isinstance(channel[key], (str, int, float, bool)))}


def download_url(offer):
    urls = [offer.get(key) for key in ("httpsUrl", "cdnUrl", "url")]
    urls = [url for url in urls if isinstance(url, str) and url]
    return next((url for url in urls if url.startswith("https://")), next(iter(urls), None))


def full_download_url(offer):
    url = download_url(offer)
    if url and url.startswith("https://") and offer.get("diffOta") in (None, False, 0, "false", "0"):
        return url
    return None


async def query_ota(client, device_id, debug=False):
    """Try current/legacy app metadata, then the device query, without reporting a version."""
    current, offer, queries = None, {}, []
    for api, version in (("m.thing.firmware.upgrade.info.get", "1.1"),
                         ("thing.m.device.upgrade.info", "1.2")):
        record = {"api": api, "apiVersion": version}
        try:
            metadata = unwrap(await client._call(api, {"devId": device_id}, version=version))
            channels = metadata if isinstance(metadata, list) else [metadata] if metadata else []
            record["channels"] = [debug_channel(channel) for channel in channels]
            for channel in channels:
                if not isinstance(channel, dict) or str(channel.get("type")) != "0":
                    continue
                current = current or channel.get("currentVersion")
                if not offer and full_download_url(channel):
                    offer = channel
        except Exception as error:
            # API errors may contain signed requests or account data.
            record["errorType"] = type(error).__name__
        queries.append(record)
        if offer and not debug:
            return current, offer, queries

    record = {"api": "tuya.device.upgrade.get", "apiVersion": "4.4"}
    try:
        credentials = await client.get_device_credentials(device_id)
        candidate = await device_call(client, device_id, credentials.sec_key,
                                      record["api"], record["apiVersion"], {"type": 0})
        record["channels"] = [debug_channel(candidate)] if candidate else []
        if (isinstance(candidate, dict) and str(candidate.get("type", 0)) == "0"
                and not offer and full_download_url(candidate)):
            offer = candidate
    except Exception as error:
        record["errorType"] = type(error).__name__
    queries.append(record)
    return current, offer, queries


async def device_call(client, device_id, key, action, version, body):
    """Device HTTP protocol; mobile session tokens cannot sign these calls."""
    params = dict(a=action, et=1, t=int(time.time()), devId=device_id, v=version)
    query = urlencode(sorted(params.items()))
    params["sign"] = hashlib.md5((query.replace("&", "||") + "||" + key).encode()).hexdigest()
    pad = padding.PKCS7(128).padder()
    plain = json.dumps(dict(body, t=params["t"]), separators=(",", ":")).encode()
    encrypt = Cipher(algorithms.AES(key.encode()), modes.ECB()).encryptor()
    data = encrypt.update(pad.update(plain) + pad.finalize()) + encrypt.finalize()
    async with client.session.post(
        urljoin(client.mobile_url, "d.json"), params=params,
        data={"data": data.hex().upper()}, headers={"User-Agent": "TUYA_IOT_SDK"},
        allow_redirects=False, timeout=aiohttp.ClientTimeout(total=20),
    ) as response:
        response.raise_for_status()
        envelope = await response.json(content_type=None)
    if isinstance(envelope.get("result"), str):
        decrypt = Cipher(algorithms.AES(key.encode()), modes.ECB()).decryptor()
        plain = decrypt.update(base64.b64decode(envelope["result"])) + decrypt.finalize()
        unpad = padding.PKCS7(128).unpadder()
        envelope = json.loads(unpad.update(plain) + unpad.finalize())
    if envelope.get("success") is not True:
        raise Error("Tuya rejected the device request.")
    return unwrap(envelope)


async def fallback(client, device_id, current, journal):
    credentials = await client.get_device_credentials(device_id)

    async def report(version):
        await device_call(client, device_id, credentials.sec_key,
                          "tuya.device.versions.update", "4.1",
                          {"versions": json.dumps([{"otaChannel": 0, "softVer": version}])})

    if journal.exists():
        state = json.loads(journal.read_text())
        await report(state["original_version"])
        journal.unlink()
        raise Error("Restored the interrupted version report. Run again to query OTA.")
    if not current or not re.fullmatch(r"\d+(?:\.\d+)+", current):
        raise Error("Cannot determine the original version; refusing to change it.")
    branch, patch = current.rsplit(".", 1)
    if int(patch) == 0:
        raise Error(f"Cannot report an older patch version within {branch} for {current}.")
    reported = f"{branch}.{int(patch) - 1}"
    journal.parent.mkdir(parents=True, exist_ok=True)
    with journal.open("x") as output:
        journal.chmod(0o600)
        json.dump({"device_id": device_id, "original_version": current}, output)
    try:
        print(f"Temporarily reporting {reported} (original: {current}).")
        await report(reported)
        return await device_call(client, device_id, credentials.sec_key,
                                 "tuya.device.upgrade.get", "4.4", {"type": 0})
    finally:
        try:
            await report(current)
        except BaseException:
            print(f"RESTORE PENDING: rerun this command with the same output directory ({journal.parent}).")
            raise
        journal.unlink()
        print(f"Restored reported version to {current}.")


async def run(args):
    journal = args.output / "restore.json"
    if args.debug and journal.exists():
        raise Error("Version restoration is pending. Rerun without --debug using the same output directory first.")
    password = os.environ.get("TUYA_PASSWORD") or getpass.getpass("Smart Life password: ")
    async with aiohttp.ClientSession() as session:
        client = TuyaPasswordClient.for_application(
            TuyaMobileApp.SMART_LIFE, session, username=args.email, max_login_attempts=1)
        await client.login_with_password(password, country_code=args.country)
        del password
        devices = await client.get_local_keys([])
        wanted = json.loads(journal.read_text())["device_id"] if journal.exists() else args.device
        if wanted:
            device = next((d for d in devices if d["device_id"] == wanted), None)
            if device is None:
                raise Error("Device not found in this account.")
        else:
            if not devices:
                raise Error("No devices found in this account.")
            for index, device in enumerate(devices, 1):
                print(f"{index}. {device.get('name') or 'Unnamed device'}")
            choice = input("Camera number: ")
            if not choice.isdigit() or not 1 <= int(choice) <= len(devices):
                raise Error("Invalid camera number.")
            device = devices[int(choice) - 1]
        device_id = device["device_id"]
        if journal.exists():
            await fallback(client, device_id, None, journal)
        current, offer, queries = await query_ota(client, device_id, args.debug)
        if args.debug:
            print(json.dumps({"queries": queries}, indent=2))
            return
        print(f"Current firmware: {current or 'unknown'}")
        if not offer and args.allow_version_report:
            offer = await fallback(client, device_id, current, journal) or {}
        url = full_download_url(offer)
        if not url:
            if args.allow_version_report:
                raise Error("Tuya offered no complete OTA over HTTPS, even with an older version report.")
            raise Error("No complete OTA download over HTTPS found; reported version unchanged. "
                        "Use --debug for query results. The optional --allow-version-report "
                        "workaround temporarily reports an older version; it is not a firmware archive.")
        version = str(offer.get("version", "unknown"))
        target = args.output / ("firmware-" + re.sub(r"[^\w.-]", "_", version) + ".bin")
        if target.exists():
            raise Error(f"Already exists: {target}")
        async with session.get(url, timeout=aiohttp.ClientTimeout(total=180)) as response:
            response.raise_for_status()
            data = await response.read()
        expected_size = offer.get("fileSize") or offer.get("size")
        if expected_size and len(data) != int(expected_size):
            raise Error("Downloaded size does not match Tuya's metadata.")
        if offer.get("md5") and hashlib.md5(data).hexdigest() != offer["md5"].lower():
            raise Error("Downloaded MD5 does not match Tuya's metadata.")
        args.output.mkdir(parents=True, exist_ok=True)
        with target.open("xb") as output:
            output.write(data)
        print(f"Firmware: {version}\nFile: {target}\nSHA-256: {hashlib.sha256(data).hexdigest()}\nURL: {url}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--email", default=os.environ.get("TUYA_EMAIL"),
                        required=not os.environ.get("TUYA_EMAIL"), help="Smart Life account email")
    parser.add_argument("--country", default=os.environ.get("TUYA_COUNTRY"),
                        required=not os.environ.get("TUYA_COUNTRY"),
                        help="account country calling code, e.g. 31")
    parser.add_argument("--device", help="device ID (otherwise choose from the account's device list)")
    parser.add_argument("--output", type=Path, default=Path("build/ota"))
    parser.add_argument("--allow-version-report", action="store_true",
                        help="if read-only queries find no URL, temporarily report the previous patch version")
    parser.add_argument("--debug", action="store_true",
                        help="print read-only app/device query results for all channels; do not change versions or download")
    args = parser.parse_args()
    try:
        asyncio.run(run(args))
    except KeyboardInterrupt:
        parser.exit(1, "Interrupted. If restore.json remains, rerun with the same output directory.\n")
    except Exception as error:
        parser.exit(1, f"Error: {error if isinstance(error, Error) else type(error).__name__}\n")


if __name__ == "__main__":
    main()
