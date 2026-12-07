# LSC Solar Camera Toolkit

Add local RTSP, ONVIF and shell access to Action / LSC solar cameras while keeping
stock Wi-Fi, recording and Tuya operation.

| | 1K (`3222494`) | 2K (`3225729`) |
| --- | --- | --- |
| Box | <a href="assets/camera-1k.png"><img src="assets/camera-1k.png" alt="LSC Smart Solar IP Camera 1K box" width="120"></a> | <a href="assets/camera-2k.png"><img src="assets/camera-2k.png" alt="LSC Smart Solar IP Camera 2K box" width="120"></a> |
| Board | Ingenic T23, MIPS | Anyka AK3918AV130, ARM |
| RTSP | `rtsp://CAMERA_IP:8554/main_ch` (1920×1080) | `rtsp://CAMERA_IP:8554/main_ch` (2304×1296), `/sub_ch` (640×360) |
| ONVIF | Discovery, video, snapshots and motion | Discovery, main and sub video profiles, snapshots and motion |
| Shell | SSH on `22`, root without password | SSH on `22`, root without password |
| First boot from stock | SD card with firmware-specific setup files | SD card using the stock SD startup hook |
| Toolkit updates | SD card or SCP | SD card or SCP |

ONVIF uses `http://CAMERA_IP:8899/onvif/device_service` and `admin` / `admin` on
both models. Use the camera services on a trusted LAN. Both models run the
same RTSP server for up to four clients, over TCP or UDP, and also offer the
main stream as raw H.264 on TCP `8555`. Any path other than `/sub_ch` serves the
main stream, so older 2K setups using `/live` keep working. The 2K's
sub-stream has much smaller frames, which arrive sooner over weak Wi-Fi. The 1K
firmware has a 640×360 encoder too, and `/sub_ch` reads it, but that path is not
yet tested on a camera or listed in ONVIF.

Both models raise the ONVIF `tns1:VideoSource/MotionAlarm` event. The 2K uses
the camera's own motion and person detection: each detection holds the event
for 10 seconds, and `logs/motion.log` on the card records when it starts and
ends. In the default power mode the 2K stays awake for 30 seconds after each
wake, and longer while the motion event is on, up to 10 minutes after it
started. When the motion sensor woke it, the event starts at boot and stays on
until a recorder has pulled it over ONVIF and 10 seconds more, for up to 90
seconds. UniFi Protect only subscribes to a camera's events about once a
minute, so a motion wake usually lasts 30 to 90 seconds. Change
`WAKE_SECONDS` in `custom/config.sh` to set the shortest wake, or set it to 0
to leave sleep to the stock app.
`logs/ak3918.log` records when each wake starts and ends.

The 2K's ONVIF snapshot (`/snapshot.jpg` on port 8899) is a 640×360 JPEG that
the camera's own media process encodes from the sub-stream. UniFi Protect uses
it for event thumbnails.

## Install or update the toolkit

You need Python 3.10+. The prepare script uses the files included in this repo
and writes the same SD layout for installation and updates. It runs offline and
expects an empty output directory.

### Prepare the files

```sh
./tools/prepare_sd.py 1k build/sd-1k
./tools/prepare_sd.py 2k build/sd-2k
```

Use the command for your model. The 2K uses the same command for the first
install and every update. The 1K needs the extra step below once when starting
from stock.

### Extra step for a stock 1K

A stock 1K only runs the SD payload after its factory-mode flag is set. The
first-time card adds a `tuya.dat` that the stock firmware imports at boot. The
trigger is built from the exact `stone/main` of the firmware installed on the
camera. Never use a trigger generated for another firmware version.

Download the installed firmware's OTA with the [Tuya tools](#optional-tuya-tools),
then extract and pass its `stone/main`:

```sh
python3 tools/extract_stone_main.py build/ota/firmware-6.2712.43.bin build/ota/stone-main-6.2712.43
./tools/prepare_sd.py 1k --stone-main build/ota/stone-main-6.2712.43 build/sd-1k
```

The script rejects a `stone/main` whose import parser or bootstrap address it
cannot verify. The first boot copies and patches the running Tuya executable
to `factory/stone-main.bin`, deletes `tuya.dat`, sets `/config/fmode` and
reboots into the toolkit. Keep the remaining files on the card.

After a firmware update, the toolkit refreshes its patched copy on the next
boot, so the card needs no new trigger. If the firmware layout is not
recognized, the camera runs the stock executable with SSH and the RTSP server
still started. To check another extracted `stone/main` offline, run
`./tools/compile.sh 1k` and `./tools/check_stone_compat.sh PATH`.

### Copy to the SD card

Copy the contents of the output directory to the root of a FAT32 card, merging
with any existing directories. Eject the card and power on the camera with it
inserted. On a 2K card with the earlier `test_shell/ssh-access.sh` launcher, move
that file out of `test_shell/` before booting. The camera keeps its existing
Wi-Fi and Tuya registration.

### Update over SCP

For either model, prepare the files as above. With the camera awake and running
an SCP-capable toolkit, trust its SSH host key and run the update helper with
your output directory:

```sh
./tools/push_camera_live.py build/sd-1k --camera-ip CAMERA_IP
```

Use `build/sd-2k` for the 2K. The helper stages the files on the card before
installing them and reboots the camera once the update is applied. Use
`--no-reboot` to reboot later. For manual file transfers, use `scp -O`.
[OpenSSH scp manual](https://man.openbsd.org/scp.1)

If the installed toolkit predates SCP support, copy the new files to the SD
card once.

### SSH on either camera

Both payloads start SSH with password-free root login.

```sh
ssh root@CAMERA_IP
```

The 2K can show a terminal allocation notice and open the shell without job control. The camera saves its
public host key to `ssh-lab-hostkey.pub` on the card.

### Keep the camera awake

Add `--no-low-power` to either model's build command for continuous streaming.
Use USB power for this mode. With the default power policy, local services can
be unavailable until the camera wakes. To restore the default power policy,
prepare and install an update without `--no-low-power`.

- **1K** patches the SD copy of `stone/main` and uses video-based motion events.
  The default power policy uses the camera's existing PIR settings.
- **2K** finds the sleep branches in the running `app_boot` and checks the stock
  instructions before changing them in RAM. The hook records the result in
  `logs/keep-awake.log`. The supported layout passed a fresh wake and streamed
  over RTSP with the Tuya preview closed. In this mode the 2K also pings its
  router and reboots when the router stops answering for a minute, which it
  logs to `logs/ak3918.log`. The 2K's Wi-Fi chip can
  stop getting traffic through while it stays connected to the access point,
  and only a fresh association clears that. Turning off Wi-Fi 6 (802.11ax) for
  2.4 GHz on the router avoids the problem.

### Return to stock

Power the camera off, remove the SD card, then power it on. The 2K starts
normally. On the checked 1K firmware, the camera can spend up to 15 seconds
waiting for the card before starting normally. That boot consumes the 1K's
toolkit startup flag. To use the toolkit again, repeat the 1K first-time setup.

## Experimental 2K frame rate

An optional, volatile [25 fps trial](tools/fps25/README.md) is available for
the verified 2K firmware. This is a development tool, not an automatic SD
setting; the standard installation and 1K camera are unchanged.

## Firmware compatibility

- **1K 3222494**. Toolkit operation tested on Ingenic T23 hardware with
  `6.2712.35` and `6.2712.43`.
- **1K PTZ 3218152**. `6.2163.49` passed offline firmware checks.
  [PTZ compatibility report](https://github.com/Niek/lsc-solar-ip-camera/issues/1#issuecomment-6200723690)
- **2K 3225729**. The SD hook and services were tested on the AK3918AV130 with
  Linux `4.4.302-cip94` and Anyka SDK `V0.10.01`. Other firmware builds need
  verification. [2K compatibility discussion](https://github.com/Niek/lsc-solar-ip-camera/issues/3)

## Optional Tuya tools

With [uv](https://docs.astral.sh/uv/), query and download an eligible OTA or open
an unattended preview to wake a paired camera:

```sh
uv run tools/fetch_tuya_ota.py --email you@example.com --country 31 --debug
uv run tools/wake_tuya_camera.py --email you@example.com --country 31
```

Remove `--debug` to download an offered update. The downloader never requests
installation. `--allow-version-report` opts into temporarily reporting an older
version, then restoring it. If interrupted during restoration, rerun with the
same account and output directory. Set `TUYA_EMAIL`, `TUYA_PASSWORD` and
`TUYA_COUNTRY` in the ignored `.env` and use `uv run --env-file .env …` to reuse
credentials. Press Ctrl+C to end an unattended preview.

## Development

Run the offline tests with [uv](https://docs.astral.sh/uv/), which also provides
the Tuya tools' dependencies:

```sh
uv run --no-project --with tuya-mobile==1.2.0 python -m unittest discover -s tests
```

Plain `python3 -m unittest discover -s tests` skips the Tuya tool tests. The 2K synthetic C regression is discovered automatically and skips when no C compiler is available.

For the optional sanitizer run (GCC or Clang with ASan/UBSan):

```sh
python3 tests/test_rtsp_2k_synthetic.py --sanitize
```

The linked 2K loopback integration test is separate from unit discovery. On Linux, build the host server from the vendored sources and run it in a fresh network namespace (requires a C compiler, iproute2 and permission to create user/network namespaces):

```sh
bash tools/build_rtsp_2k_host.sh
unshare --user --map-root-user --net sh -c 'ip link set lo up && python3 tools/test_rtsp_2k_loopback.py build/host/rtsp_server'
```

If user namespaces are disabled, use an explicitly authorized isolated Linux test environment instead. Never run this test in the normal network namespace.

The camera startup scripts live in `tools/src/*.sh`; `prepare_sd.py` copies them
and writes the power setting to `custom/config.sh`.

`tools/src/rtsp_server.c` serves both models. On the 1K it reads the H.264 that
the stock app writes to `/mnt/mountdir/dump.bs` (main) or `dump1.bs` (sub) while
that file exists. On the 2K the stock `app_media` sends every encoded frame of
both channels to `app_boot` over TCP `127.0.0.1:5002`; each client process
captures that loopback traffic with a packet socket and rebuilds the frames of
the channel it serves, without touching the stock processes.

## Credits

- 1K support builds on [lsc-tuya-toolkit](https://github.com/tasarren/lsc-tuya-toolkit).
- Both models use [smolRTSP](https://github.com/OpenIPC/smolrtsp) for RTSP.
- WDTY and Jef contributed the [2K SD hook and the first 2K RTSP work](https://github.com/Niek/lsc-solar-ip-camera/issues/3), which showed the video on the local `app_media` connection.
- Both models use [onvif_simple_server](https://github.com/roleoroleo/onvif_simple_server) and [Dropbear](https://github.com/mkj/dropbear/releases/tag/DROPBEAR_2026.94).

See [bundled sources and rebuild instructions](vendor/README.md) to refresh the
prebuilt tools.
