#!/usr/bin/env python3
"""Build the SD payload for an LSC solar camera."""
import argparse
from pathlib import Path
from tempfile import TemporaryDirectory
from zipfile import BadZipFile, ZipFile

from sd_onvif import BUILD, ROOT


def main(default_model: str | None = None, *, bundled: bool = False) -> None:
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    if default_model:
        parser.set_defaults(model=default_model)
    else:
        parser.add_argument("model", choices=("1k", "2k"), help="camera model")
    parser.add_argument("output", type=Path, help="empty output directory (created if needed)")
    parser.add_argument("--no-low-power", action="store_true", help="keep the camera awake")
    parser.add_argument("--rtsp-zip", type=Path, help="use a local copy of the 2K RTSP release ZIP")
    parser.add_argument("--stone-main", type=Path,
                        help="1K first-time setup: exact stone/main of the firmware installed on the camera")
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
            if bundled:
                build_dir = Path(directory) / "tools"
                with ZipFile(ROOT / "assets/camera-tools.zip") as archive:
                    archive.extractall(build_dir)
            if args.model == "1k":
                from build_tuya_dat_overflow import bootstrap_trigger, write_mount
                trigger = None if args.stone_main is None else bootstrap_trigger(args.stone_main)
                write_mount(staging, trigger, stone_low_power=not args.no_low_power, build_dir=build_dir)
            else:
                from build_ak3918_sd_payload import write_payload
                write_payload(staging, args.rtsp_zip, no_low_power=args.no_low_power, build_dir=build_dir)
            for entry in staging.iterdir():
                entry.rename(args.output / entry.name)
    except (OSError, ValueError, BadZipFile) as error:
        parser.error(str(error))
    setup = " with first-time tuya.dat trigger" if args.stone_main is not None else ""
    print(f"Built {args.model} payload{setup} in {args.output}")


if __name__ == "__main__":
    main()
