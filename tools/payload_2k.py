"""Anyka AK3918 (2K) SD payload, started by the stock SD hook test_shell/lsc.sh."""
import hashlib
import io
from pathlib import Path
from zipfile import ZipFile

from payload_common import ROOT, install, install_common, install_script

RC3_ZIP_SHA256 = "7ae98dbee642004c757fda78039d0818987bc437216a7371d58430f890c387e0"
RTSP_BINARY = ROOT / "assets/rtsp/lsc2k-h264"
RTSP_SHA256 = "e620ad825cf25d639ef4051ba38fd5ae28a4179b630123220e9fdbce3ad4fd0c"


def write_payload(root: Path, zip_path: Path | None, *, low_power: bool, build_dir: Path) -> None:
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

    install_common(root, "2k", build_dir, {"KEEP_AWAKE": int(not low_power)})
    install(root, "custom/bin/lsc2k-h264", rtsp, 0o755)
    install_script(root, "test_shell/lsc.sh", "ak3918_hook.sh")
