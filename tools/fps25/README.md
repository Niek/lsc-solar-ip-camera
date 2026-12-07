# Experimental 25 fps trial for the 2K camera

An opt-in, temporary trial for the Action 3225729 (AK3918AV130 / SC3332).
The original ISP service sets the sensor policy; a small ARM32 ptrace helper
calls the stock encoder setter in its existing idle `mpp_md` thread.
The encoder generates its own 25 fps SPS. No RTSP header rewriting,
additional encoder owner, boot hook, flash modification or 1K changes.

**Development use only.** The helper depends on the exact stock executable
layout. The runner checks its SHA-256, owner, channel, thread and memory
before attempting any change. An unknown image is rejected. Do not invoke
the low-level helpers separately or bypass these checks. The upstream
listener-discovery adaptation still requires a physical integration test.

## Build and run

Use an ARMv5 EABI musl cross compiler, GNU Make, Bash, OpenSSH, Python 3 and
FFmpeg on a Linux workstation. The physical build used Buildroot 2024.05-1,
GCC 13.3.0, ARMv5TE, ARM mode, soft float and static linking. The validated
FFmpeg version accepts `-stimeout` and `-enc_time_base -1`. This is a separate
source build; no prebuilt binaries or automatic SD-card startup are added.

Start with the 2K toolkit installed, camera awake on USB power, a working
RTSP listener on port 8554 and a trusted, isolated LAN. Pin the camera SSH
host key. Close other RTSP viewers while running the trial.

~~~sh
cd tools/fps25
make CROSS_COMPILE=/path/to/armv5-musl-toolchain/bin/arm-linux-
mkdir -m 700 private-evidence
./trial.sh --run ./private-evidence "root@$CAMERA_IPV4" -F "$PINNED_SSH_CONFIG"
~~~

The runner discovers the existing toolkit RTSP listener by socket inode and
executable path, stages the helpers in tmpfs, saves the complete 1852-byte
ISP profile and checks the stock encoder's 15 fps / GOP 30 starting state.
The sensor profile is accepted only for the observed 10 or 15 fps two-level
layouts with the original exposure limits and gain thresholds. The encoder
update changes its FPS only; the two ISP FPS/exposure pairs become 25/1354.

Retention requires a full 60-second run with nominal 25 fps SPS, decoded
2304x1296 H.264, near-25 fps capture/encode/stream cadence, unchanged sampled
error/drop counters and exact profile readback. Start and operating memory
floors are 3000 and 2500 KiB. Readbacks, rather than setter status alone,
determine success. The sensor guard uses `/proc/uptime` because the stock
kernel's clock interface was unreliable during the earlier trial.

On failure the sensor worker restores the saved profile and the host runner
attempts to restore the original encoder configuration. Encoder recovery
depends on the host connection; if recovery cannot be verified or the stock
call is left in an uncertain state, use the normal stock reboot and confirm
SSH, Wi-Fi and RTSP again. Wi-Fi reprovisioning may be needed. Successful
settings are volatile; a normal stock reboot restores the original boot
configuration. Keep private evidence outside tracked files.

## Validation and tests

See [physical measurements](VALIDATION.md). To run the offline tests:

~~~sh
python3 -m unittest discover -s tests -p test_fps25_tools.py -v
~~~

Run that command from the repository root. Tests use synthetic proc entries
and a mock ISP server bound to an ephemeral loopback port. A host C compiler
and Linux `/proc/uptime` are needed for the sensor-protocol cases. The native
ARM encoder helper needs the target toolchain and matching firmware. This
experiment changes neither ONVIF advertised settings nor power-management
policy. Battery life, low-light quality, policy persistence and extended
stability have not been qualified.
