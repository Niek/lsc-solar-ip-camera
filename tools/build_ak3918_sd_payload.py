#!/usr/bin/env python3
"""Prepare the Anyka 2K SD payload. The shared entry point is build_sd_payload.py."""
import hashlib
import io
from pathlib import Path
from zipfile import ZipFile

from sd_onvif import BUILD, ROOT, START_ONVIF, copy_onvif
from sd_ssh import install_ssh

RC3_ZIP_SHA256 = "7ae98dbee642004c757fda78039d0818987bc437216a7371d58430f890c387e0"
RTSP_BINARY = ROOT / "assets/rtsp/lsc2k-h264"
RTSP_SHA256 = "e620ad825cf25d639ef4051ba38fd5ae28a4179b630123220e9fdbce3ad4fd0c"

BOOT_HOOK = r'''#!/bin/sh
trap '' HUP
umask 077
SD=/tmp/sdcard
BIN="$SD/custom/bin"
LOGDIR="$SD/logs"
RTSP=/tmp/lsc2k-rtsp
mkdir -p "$LOGDIR"
mkdir "$RTSP" || exit 0

log() { echo "$*" >> "$LOGDIR/ak3918.log"; }
''' + START_ONVIF + r'''
if [ __KEEP_AWAKE__ = 1 ] && [ -x "$BIN/ak3918_keep_awake" ]; then
    {
        printf 'Keep-awake hook at uptime '
        cat /proc/uptime
        "$BIN/ak3918_keep_awake" || echo 'Keep-awake could not be verified.'
    } > "$LOGDIR/keep-awake.log" 2>&1
    sync
fi
"$BIN/lsc2k-h264" --service </dev/null > "$RTSP/status.log" 2>&1 &
"$SD/custom/scripts/start_ssh.sh" "$SD" </dev/null > "$LOGDIR/ssh.log" 2>&1 &
start_onvif iot0 LSC%20Solar%202K
'''


def write_payload(root: Path, zip_path: Path | None, *, no_low_power: bool, build_dir: Path = BUILD) -> None:
    if zip_path is None:
        rtsp = RTSP_BINARY.read_bytes()
    else:
        archive_data = zip_path.read_bytes()
        if hashlib.sha256(archive_data).hexdigest() != RC3_ZIP_SHA256:
            raise ValueError(f"{zip_path} does not match the issue #3 v0.6-rc3 archive")
        with ZipFile(io.BytesIO(archive_data)) as archive:
            rtsp = archive.read("sd-card/tools/lsc2k-h264")
    if hashlib.sha256(rtsp).hexdigest() != RTSP_SHA256:
        raise ValueError("The 2K RTSP binary does not match the approved release")
    binaries = {"lsc2k-h264": rtsp}
    if no_low_power:
        keep_awake = build_dir / "armel/bin/ak3918_keep_awake"
        if not keep_awake.is_file():
            raise ValueError("Missing AK3918 helper. Run ./tools/compile.sh 2k first.")
        binaries[keep_awake.name] = keep_awake.read_bytes()

    install_ssh(root, "2k", build_dir)
    copy_onvif(root, "2k", build_dir)
    for name, data in binaries.items():
        target = root / "custom/bin" / name
        target.write_bytes(data)
        target.chmod(0o755)
    hook = root / "test_shell/lsc.sh"
    hook.parent.mkdir(exist_ok=True)
    hook.write_text(BOOT_HOOK.replace("__KEEP_AWAKE__", str(int(no_low_power))), encoding="ascii")
    hook.chmod(0o755)


def main() -> None:
    from build_sd_payload import main as build
    build(default_model="2k")


if __name__ == "__main__":
    main()
