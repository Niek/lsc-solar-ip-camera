#!/usr/bin/env python3
"""Refresh the prebuilt tools used by the offline SD preparation script."""

from pathlib import Path
from tempfile import TemporaryDirectory
from zipfile import ZIP_DEFLATED, ZipFile, ZipInfo

from sd_onvif import BUILD, ROOT


def main() -> None:
    assets = ROOT / "assets"
    common = ("dropbearmulti", "onvif_cgi_httpd", "onvif_simple_server", "wsd_simple_server")
    extra = {
        "mipsel": ("aic_filter", "onvif_notify_server", "patch_stone_main", "stone_dump_relay"),
        "armel": ("ak3918_keep_awake",),
    }
    with TemporaryDirectory(dir=assets) as directory:
        target = assets / "camera-tools.zip"
        staging = Path(directory) / target.name
        with ZipFile(staging, "w") as archive:
            for arch, programs in extra.items():
                for program in sorted(common + programs):
                    entry = ZipInfo(f"{arch}/bin/{program}")
                    entry.external_attr = 0o100755 << 16
                    archive.writestr(entry, (BUILD / entry.filename).read_bytes(), ZIP_DEFLATED)
        staging.replace(target)


if __name__ == "__main__":
    main()
