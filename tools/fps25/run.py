
import ipaddress
import json
from pathlib import Path
import queue
import re
import statistics
import struct
import subprocess as sp
import sys
import threading
import time

if not __debug__:
    raise SystemExit("Python optimization disables trial checks")

dest, sampling = map(Path, sys.argv[1:3])
ssh = sys.argv[3:]
addr = str(ipaddress.IPv4Address(ssh[-1].split("@", 1)[1]))
url = f"rtsp://{addr}:8554/live"
get, trial = (dest / "paths.private").read_text().splitlines()
original = (dest / "original.private").read_bytes()
wanted = bytearray(original)
assert len(original) == 1852
struct.pack_into("<6i", wanted, 1828, 25, 1354, 12, 25, 1354, 12)
owner_lines = (dest / "owner.private").read_text().splitlines()
owner = int(owner_lines[0].split()[1])
owner_birth = owner_lines[1].split()[21]
owner_helper = Path(__file__).with_name("rtsp-owner.sh").read_text()
owner_check = owner_helper + "\n" + f"""read -r n < /proc/{owner}/comm && [ "$n" = app_media ] &&
grep -Eq '^TracerPid:[[:space:]]*0$' /proc/{owner}/status &&
r=$(rtsp_owner) && [ -r "/proc/$r/comm" ] &&
grep -Eq ':216A[[:space:]]+00000000:0000[[:space:]]+0A' /proc/net/tcp &&
cat /proc/{owner}/stat &&
while read -r name value unit rest; do
    if [ "$name" = MemAvailable: ]; then printf '%s %s %s\\n' "$name" "$value" "$unit"; break; fi
done < /proc/meminfo"""
result = {"rtsp": url, "worker_started": False}
threads = []
processes = []
decoder = []
remote = []
trial_events = queue.Queue()
observer_stops = queue.SimpleQueue()
first_frame = threading.Event()
frame_pattern = re.compile(r"showinfo.*?\bn:\s*(\d+).*?\bpts_time:\s*(-?[0-9.]+).*?\bs:(\d+x\d+)")
codec_pattern = re.compile(r"Stream #.*Video: h264.*?2304x1296", re.I)

def ssh_run(command, data=None, timeout=9, independent=False):
    transport = ssh[:ssh.index("-S")] + [ssh[-1]] if independent else ssh
    return sp.run(transport + [command], input=data or b"", capture_output=True, timeout=timeout, check=True).stdout

def health(minimum):
    proc, memory = ssh_run(owner_check).decode().splitlines()
    assert proc.split()[21] == owner_birth, "stock owner start time changed"
    amount = int(memory.split()[1])
    assert amount >= minimum, f"MemAvailable {amount} KiB < {minimum} KiB"
    return amount

def drain(stream, name, on_line):
    with (dest / name).open("w", buffering=1) as log:
        for line in iter(stream.readline, b""):
            timestamp = time.monotonic_ns()
            line = line.decode(errors="replace").rstrip("\r\n")
            log.write(f"{timestamp} {line}\n")
            on_line(timestamp, line)

def follow(stream, name, callback):
    thread = threading.Thread(target=drain, args=(stream, name, callback), daemon=True)
    thread.start()
    threads.append(thread)
    return thread

def decoder_line(timestamp, line):
    decoder.append((timestamp, line))
    if frame_pattern.search(line):
        first_frame.set()

def remote_line(timestamp, line):
    remote.append((timestamp, line))
    if line.startswith("STOP "):
        observer_stops.put(line)

def trial_line(timestamp, line):
    trial_events.put(line)
    print(line, flush=True)

def launch(command, stdin=sp.DEVNULL):
    child = sp.Popen(command, stdin=stdin, stdout=sp.PIPE, stderr=sp.PIPE)
    processes.append(child)
    return child

def ident(lines):
    block = [line for line in lines if line.startswith(("PROC ", "MAIN_THREAD ", "RTSP_PID ", "TracerPid:"))]
    assert f"PROC {owner} app_media" in block
    assert sum(line.startswith("MAIN_THREAD ") for line in block) == 1
    assert sum(line.startswith("RTSP_PID ") for line in block) == 1
    tracers = [int(line.split()[1]) for line in block if line.startswith("TracerPid:")]
    assert len(tracers) == 2 and tracers == [0, 0]
    return set(line for line in block if not line.endswith(" dropbear"))

def measure():
    rows = list(remote)
    starts = [(t, float(m[2])) for t, line in rows if (m := re.match(r"SAMPLE_BEGIN (\d+) (\d+\.\d+)", line))]
    assert len(starts) == 5 and sum(l.startswith("SAMPLE_END ") for _, l in rows) == 5, "incomplete camera samples"
    first, end = starts[0][0], starts[-1][0]
    seconds = starts[-1][1] - starts[0][1]
    wall = (end - first) / 1e9
    assert min(seconds, wall) >= 60, "under 60 seconds"
    split = next(i for i, (_, l) in enumerate(rows) if l == "IDENTITY end")
    b = next(i for i, (_, l) in enumerate(rows) if l.startswith("GUARD "))
    assert ident([l for _, l in rows[:b]]) == ident([l for _, l in rows[split:]]), "stock ownership changed"
    isp, vi, bridge, drops, venc, faults, guard = [], [], [], [], [], [], []
    for i, (_, line) in enumerate(rows):
        if line.startswith("GUARD "):
            guard.append(int(line.split()[-2]))
        if "GlbCropL" in line and "FrameEnd" in line:
            isp.append(int(rows[i + 1][1].split()[5]))
        if re.match(r"^\s*0\s+0\s+2304\s+1296\s+2304\s+1296\s+Slice", line):
            vi.append(int(line.split()[7]))
        if re.match(r"^\s*0,0,0\s+\S+\s+\S+\s+H264", line):
            bridge.append(line.split())
        if re.match(r"^\s*0,0,0\s+(?:\d+\s+){6}\d+", line):
            drops.append(line.split()[4:6])
        if re.match(r"^\s*0\s+2304\s+1296\s+k-k slice", line):
            venc.append(line.split())
        if re.match(r"^\s*0\s+(?:\d+\s+){9}\d+\s*$", line):
            faults.append(line.split())
    assert len(isp) == len(vi) == len(bridge) == len(drops) == len(venc) == len(faults) == 5, (
        f"unexpected counter layout: {[len(x) for x in (isp, vi, bridge, drops, venc, faults)]}"
    )
    frame_rows = [(t, float(m[2]), m[3]) for t, l in decoder if first <= t < end and (m := frame_pattern.search(l))]
    assert len(frame_rows) > 1, "too few decoded RTSP frames"
    deltas = [b[1] - a[1] for a, b in zip(frame_rows, frame_rows[1:])]
    cadence = {
        label: (data[-1] - data[0]) / seconds
        for label, data in {"isp": isp, "vi": vi,
                            "bridge_in": [int(r[6]) for r in bridge],
                            "venc": [int(r[7]) for r in bridge]}.items()
    }
    pts_period = frame_rows[-1][1] - frame_rows[0][1]
    if pts_period > 0:
        cadence["rtsp_pts"] = (len(frame_rows) - 1) / pts_period
    warnings = [l for t, l in decoder if first <= t < end and re.search(r"corrupt|non.monoton|error", l, re.I)]
    result.update(seconds=seconds, wall_seconds=wall, frames=len(frame_rows), fps=cadence,
                  rtsp_wall_fps=len(frame_rows) / wall, rtsp_camera_window_fps=len(frame_rows) / seconds,
                  pts_seconds=pts_period,
                  median_pts_ms=statistics.median(deltas) * 1000,
                  max_pts_ms=max(deltas) * 1000, min_pts_ms=min(deltas) * 1000,
                  min_mem_kib=min(guard), drops_unchanged=all(r == drops[0] for r in drops),
                  venc_faults_unchanged=all(r == faults[0] for r in faults), decoder_warnings=len(warnings),
                  bridge_period=[r[2] for r in bridge])
    print("Measurement " + json.dumps(result, sort_keys=True), flush=True)
    assert len(guard) == 31 and min(guard) >= 2500, "memory guard did not pass"
    assert result["drops_unchanged"] and result["venc_faults_unchanged"], "drop or encoder errors changed"
    assert not warnings and all(r[2] == "2304x1296" for r in frame_rows), "decoder or resolution changed"
    result["nominal_h264_25"] = any(codec_pattern.search(l) and re.search(r"\b25 fps\b", l)
                                    for _, l in decoder)
    assert result["nominal_h264_25"], "fresh RTSP connection did not expose nominal 25 fps"
    assert len(cadence) == 5 and all(24.5 <= rate <= 25.5 for rate in cadence.values()), "pipeline did not sustain 25 fps"
    assert 24 <= result["rtsp_camera_window_fps"] <= 26 and pts_period >= 60, "RTSP did not deliver a full 60 seconds at 25 fps"
    assert min(deltas) >= 0.020 and max(deltas) <= 0.075, "unstable frame PTS"

worker = None
worker_thread = None
keep = False
exit_error = None
try:
    viewer = launch(["ffmpeg", "-nostdin", "-hide_banner", "-nostats", "-loglevel", "info",
                     "-xerror", "-threads", "2", "-rtsp_transport", "tcp", "-stimeout", "9000000",
                     "-i", url, "-map", "0:v:0", "-an", "-vsync", "0", "-vf", "showinfo",
                     "-enc_time_base", "-1", "-f", "null", "-"])
    follow(viewer.stdout, "viewer-out.private", lambda *_: None)
    follow(viewer.stderr, "decoder.private", decoder_line)
    assert first_frame.wait(16) and viewer.poll() is None, "RTSP preflight could not decode"
    assert ssh_run(f"'{get}'") == original, "live original profile changed before apply"
    rtsp_identity_check = owner_helper + "\n" + 'r=$(rtsp_owner) && cat "/proc/$r/stat"'
    rtsp_identity = ssh_run(rtsp_identity_check).decode().split()
    result["pre_apply_mem_kib"] = health(3000)
    worker = launch(ssh + [f"'{trial}'"], sp.PIPE)
    result["worker_started"] = True
    worker_thread = follow(worker.stdout, "trial.private", trial_line)
    follow(worker.stderr, "trial-error.private", lambda *_: None)
    worker.stdin.write(original)
    worker.stdin.flush()
    until = time.monotonic() + 8
    while True:
        remaining = until - time.monotonic()
        if remaining <= 0:
            raise RuntimeError("no applied readback confirmation within 8 seconds")
        try:
            line = trial_events.get(timeout=min(0.1, remaining))
        except queue.Empty:
            if worker.poll() is not None:
                raise RuntimeError(f"worker ended before applied readback: SSH exit {worker.returncode}")
            continue
        if line == "applied readback matched":
            break
        if line.startswith(("stop ", "restore ")):
            raise RuntimeError(line)
    time.sleep(0.7)
    combined_sampling = dest / "sample.private.sh"
    combined_sampling.write_text(owner_helper + "\n" + sampling.read_text())
    with combined_sampling.open("rb") as sh:
        observer = launch(ssh + ["sh -s"], sh)
    obs_thread = follow(observer.stdout, "camera.private", remote_line)
    follow(observer.stderr, "camera-error.private", lambda *_: None)
    limit = time.monotonic() + 70
    while observer.poll() is None:
        if worker.poll() is not None:
            raise RuntimeError(f"worker ended during measurement: SSH exit {worker.returncode}")
        if not observer_stops.empty():
            raise RuntimeError(f"camera observer: {observer_stops.get_nowait()}")
        assert viewer.poll() is None, "RTSP decoder ended during measurement"
        assert time.monotonic() < limit, "measurement exceeded the retention deadline"
        time.sleep(0.1)
    obs_thread.join(2)
    if not observer_stops.empty():
        raise RuntimeError(f"camera observer: {observer_stops.get_nowait()}")
    assert observer.returncode == 0 and viewer.poll() is None, f"camera observer exit {observer.returncode}; decoder exit {viewer.poll()}"
    measure()
    keep = True
except Exception as error:
    exit_error = f"{type(error).__name__}: {error}"
    result["reason"] = exit_error
    print(exit_error, flush=True)
finally:
    if worker is not None:
        try:
            if worker.poll() is None:
                worker.stdin.write(b"K" if keep else b"R")
                worker.stdin.flush()
        except (BrokenPipeError, OSError):
            pass
        try:
            worker.wait(14)
        except sp.TimeoutExpired:
            result["worker_exit_timeout"] = True
            worker.terminate()
            try:
                worker.wait(5)
            except sp.TimeoutExpired:
                worker.kill()
                worker.wait()
        worker.stdin.close()
        worker_thread.join(2)
        log = (dest / "trial.private").read_text()
        result["worker_exit"] = worker.returncode
        result["worker_stops"] = [line.split(" ", 1)[1] for line in log.splitlines()
                                  if " stop phase=" in line]
        retained = keep and worker.returncode == 0 and "keep confirmed" in log
        try:
            if retained:
                try:
                    live = ssh_run(f"'{get}'", independent=True)
                    if live != wanted:
                        raise RuntimeError("final candidate readback did not match exactly")
                    result["post_mem_kib"] = health(2500)
                    current_rtsp = ssh_run(rtsp_identity_check).decode().split()
                    if (current_rtsp[0], current_rtsp[21]) != (rtsp_identity[0], rtsp_identity[21]):
                        raise RuntimeError("RTSP owner changed after retention")
                    if viewer.poll() is not None:
                        raise RuntimeError("RTSP decoder ended before final confirmation")
                    result["retained"] = True
                    result["restored"] = False
                except Exception as error:
                    result["retention_check_error"] = f"{type(error).__name__}: {error}"
                    retained = False
            if not retained:
                # Restore-only refuses to overwrite a profile other than the exact trial candidate.
                live = ssh_run(f"'{get}'", independent=True)
                if live != original:
                    output = ssh_run(f"'{trial}' --restore", original, independent=True)
                    (dest / "recovery.private").write_bytes(output)
                    live = ssh_run(f"'{get}'", independent=True)
                result["retained"] = False
                result["restored"] = live == original
                if not result["restored"]:
                    raise RuntimeError("final original readback did not match exactly")
                result["post_mem_kib"] = health(2500)
                current_rtsp = ssh_run(rtsp_identity_check).decode().split()
                result["rtsp_owner_unchanged"] = (
                    (current_rtsp[0], current_rtsp[21]) == (rtsp_identity[0], rtsp_identity[21])
                )
                if viewer.poll() is None:
                    start = time.monotonic_ns()
                    time.sleep(5)
                    after = [(t, float(m[2])) for t, l in decoder if t >= start and (m := frame_pattern.search(l))]
                    if len(after) > 1 and after[-1][1] > after[0][1]:
                        result["restored_rtsp_fps"] = (len(after) - 1) / (after[-1][1] - after[0][1])
                    result["rtsp_after_restore_decoding"] = viewer.poll() is None and len(after) > 1
            (dest / "final-readback.private").write_bytes(live)
            result["profile"] = list(struct.unpack_from("<6i", live, 1828))
        except Exception as error:
            result["verification_error"] = f"{type(error).__name__}: {error}"
    for child in reversed(processes):
        if child.poll() is None:
            child.terminate()
            try:
                child.wait(3)
            except sp.TimeoutExpired:
                child.kill()
                child.wait()
    (dest / "result.private.json").write_text(json.dumps(result, indent=2, sort_keys=True) + "\n")
    print("Result " + json.dumps(result, sort_keys=True), flush=True)
