"""Anyka AK3918 (2K) SD payload, started by the stock SD hook test_shell/lsc.sh."""
from pathlib import Path

from payload_common import install_common, install_script

# In the default power mode, seconds a wake lasts at least; the camera also stays
# awake while the ONVIF motion event is on. 0 leaves sleep to the stock app.
WAKE_SECONDS = 30


def write_payload(root: Path, *, low_power: bool, build_dir: Path) -> None:
    install_common(root, "2k", build_dir,
                   {"KEEP_AWAKE": int(not low_power), "WAKE_SECONDS": WAKE_SECONDS})
    install_script(root, "test_shell/lsc.sh", "ak3918_hook.sh")
