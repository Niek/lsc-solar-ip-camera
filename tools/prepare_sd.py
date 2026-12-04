#!/usr/bin/env python3
"""Prepare SD files for an LSC solar camera from the bundled tools."""
import argparse
from pathlib import Path
from tempfile import TemporaryDirectory
from zipfile import BadZipFile, ZipFile

from payload_common import BUILD, ROOT


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("model", choices=("1k", "2k"), help="camera model")
    parser.add_argument("output", type=Path, help="empty output directory (created if needed)")
    parser.add_argument("--no-low-power", action="store_true", help="keep the camera awake")
    parser.add_argument("--rtsp-zip", type=Path, help="use a local copy of the 2K RTSP release ZIP")
    parser.add_argument("--stone-main", type=Path,
                        help="1K first-time setup: exact stone/main of the firmware installed on the camera")
    parser.add_argument("--local-build", action="store_true",
                        help="use ./tools/compile.sh outputs in build/ instead of assets/camera-tools.zip")
    args = parser.parse_args()

    if args.model == "1k" and args.rtsp_zip is not None:
        parser.error("--rtsp-zip is for the 2K model")
    if args.model == "2k" and args.stone_main is not None:
        parser.error("--stone-main is for the 1K model")

    try:
        args.output.mkdir(parents=True, exist_ok=True)
        if any(not entry.name.startswith(".") for entry in args.output.iterdir()):
            parser.error(f"{args.output} contains existing files; use an empty output directory")
        with TemporaryDirectory(prefix=".lsc-build-", dir=args.output) as directory:
            staging = Path(directory) / "card"
            staging.mkdir()
            build_dir = BUILD
            if not args.local_build:
                build_dir = Path(directory) / "tools"
                with ZipFile(ROOT / "assets/camera-tools.zip") as archive:
                    archive.extractall(build_dir)
            low_power = not args.no_low_power
            if args.model == "1k":
                import payload_1k
                trigger = None if args.stone_main is None else payload_1k.bootstrap_trigger(args.stone_main)
                payload_1k.write_payload(staging, trigger, low_power=low_power, build_dir=build_dir)
            else:
                import payload_2k
                payload_2k.write_payload(staging, args.rtsp_zip, low_power=low_power, build_dir=build_dir)
            for entry in staging.iterdir():
                entry.rename(args.output / entry.name)
    except (OSError, ValueError, BadZipFile) as error:
        parser.error(str(error))
    setup = " with first-time tuya.dat trigger" if args.stone_main is not None else ""
    print(f"Built {args.model} payload{setup} in {args.output}")


if __name__ == "__main__":
    main()
