"""Anyka AK3918 (2K) SD payload, started by the stock SD hook test_shell/lsc.sh."""
from pathlib import Path

from payload_common import install_common, install_script


def write_payload(root: Path, *, low_power: bool, build_dir: Path) -> None:
    install_common(root, "2k", build_dir, {"KEEP_AWAKE": int(not low_power)})
    install_script(root, "test_shell/lsc.sh", "ak3918_hook.sh")
