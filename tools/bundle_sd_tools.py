#!/usr/bin/env python3
"""Refresh the prebuilt tools used by the offline SD preparation script."""

from pathlib import Path
from tempfile import TemporaryDirectory
from zipfile import ZIP_DEFLATED, ZipFile, ZipInfo

from payload_common import BUILD, MODELS, ROOT


def main() -> None:
    assets = ROOT / "assets"
    with TemporaryDirectory(dir=assets) as directory:
        target = assets / "camera-tools.zip"
        staging = Path(directory) / target.name
        with ZipFile(staging, "w") as archive:
            for model in MODELS.values():
                for program in sorted(model.programs):
                    entry = ZipInfo(f"{model.arch}/bin/{program}")
                    entry.external_attr = 0o100755 << 16
                    archive.writestr(entry, (BUILD / entry.filename).read_bytes(), ZIP_DEFLATED)
        staging.replace(target)


if __name__ == "__main__":
    main()
