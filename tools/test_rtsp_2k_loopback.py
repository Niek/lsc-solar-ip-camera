#!/usr/bin/env python3
"""Run the linked 2K host binary inside a network namespace with only loopback."""
import argparse
from pathlib import Path
import socket
import struct
import sys
import subprocess
import time


LOCAL = "127.0.0.1"
PREFIX = b"\0\0\0\1"
SPS = b"\x67\x4d\x00\x32"
PPS = b"\x68\xce\x06"
IDR = b"\x65" + b"\x88" * 3000
PTS = (1 << 40) + (2**32 - 1) // 90


def await_condition(check):
    deadline = time.monotonic() + 4
    while not check():
        if time.monotonic() >= deadline:
            raise AssertionError("timed out waiting for server state")
        time.sleep(0.01)


def send_record(source, ipc, record):
    parts = [record[:17], record[17:]] if len(record) > 17 else [record]
    for index, part in enumerate(parts, 1):
        source.sendall(struct.pack("<2sIIHHH", b"hh", ipc, len(record), index, len(parts),
                                  len(part)) + part)


def send_frame(source, ipc, seq, pts, channel, payload):
    header = struct.pack("<IHHIQB", 0, 0x1000, channel, seq, pts, 1)
    header += struct.pack("<I", len(payload))
    send_record(source, ipc, header + payload)


def packet_socket_open():
    # Packet sockets appear before filter installation and bind. Wait for
    # the IPv4 protocol and the actual loopback interface to be bound.
    lo = socket.if_nametoindex("lo")
    for line in Path("/proc/net/packet").read_text().splitlines()[1:]:
        fields = line.split()
        if len(fields) >= 5 and fields[3].lower() == "0800" and int(fields[4]) == lo:
            return True
    return False


def read_exact(reader, size):
    data = reader.read(size)
    assert len(data) == size, (len(data), size)
    return data


def rtsp_request(client, reader, path, method, seq, headers=""):
    client.sendall(f"{method} rtsp://{LOCAL}:8554/{path} RTSP/1.0\r\n"
                   f"CSeq: {seq}\r\n{headers}\r\n".encode())
    status = reader.readline()
    assert status.startswith(b"RTSP/1.0 200 "), status
    response = {}
    while (line := reader.readline()) != b"\r\n":
        key, value = line.split(b":", 1)
        response[key.lower()] = value.strip()
    return response


def rtp_unit(read_packet, pts):
    payloads = []
    while len(payloads) < 16:
        packet = read_packet()
        assert packet[0] == 0x80 and (packet[1] & 0x7f) == 96
        assert struct.unpack_from("!I", packet, 4)[0] == (pts * 90) % 2**32
        payloads.append(packet[12:])
        if packet[1] & 0x80:
            return payloads
    raise AssertionError("missing RTP marker")


def exercise_rtsp(source, transport, channel):
    path = "main_ch" if channel == 0 else "sub_ch"
    with (socket.create_connection((LOCAL, 8554), 2) as client,
          client.makefile("rb") as reader,
          socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as udp):
        if transport == "tcp":
            requested = "RTP/AVP/TCP;unicast;interleaved=0-1"
        else:
            udp.bind((LOCAL, 0))
            udp.settimeout(2)
            port = udp.getsockname()[1]
            requested = f"RTP/AVP;unicast;client_port={port}-{port + 1}"
        response = rtsp_request(client, reader, path, "SETUP", 1, f"Transport: {requested}\r\n")
        rtsp_request(client, reader, path, "PLAY", 2,
                     f"Session: {response[b'session'].decode()}\r\n")
        await_condition(packet_socket_open)

        def packet():
            if transport == "udp":
                return udp.recv(4096)
            header = read_exact(reader, 4)
            assert header[:2] == b"$\0", header
            return read_exact(reader, int.from_bytes(header[2:], "big"))

        # A pre-SPS picture must be gated and an AU with two IDR slices must
        # mark only its end, including when the final slice is fragmented.
        send_frame(source, 65535, 40, PTS - 100, channel, PREFIX + b"\x61\xaa")
        send_frame(source, 65536, 41, PTS, channel, PREFIX.join((b"", SPS, PPS, b"\x65\xaa", IDR)))
        units = rtp_unit(packet, PTS)
        assert units[:3] == [SPS, PPS, b"\x65\xaa"], units[:3]
        assert len(units) > 4
        assert all(unit[0] & 0x1f == 28 for unit in units[3:])
        assert units[3][1] == 0x85 and units[-1][1] == 0x45
        assert b"".join(unit[2:] for unit in units[3:]) == IDR[1:]
        send_frame(source, 65537, 42, PTS + 100, channel, PREFIX + b"\x61\xbb")
        assert rtp_unit(packet, PTS + 100) == [b"\x61\xbb"]

    # Keep other traffic flowing after the viewer closes.
    for ipc in range(65538, 65938):
        send_record(source, ipc, bytes(24))
        if not packet_socket_open():
            return
        time.sleep(0.005)
    raise AssertionError("capture socket remained open during non-video traffic")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--h264", type=Path, help="optional encoded one-frame Annex B fixture")
    parser.add_argument("--raw-output", type=Path, help="optional output for decoder verification")
    args = parser.parse_args()
    if not sys.platform.startswith("linux") or set(socket.if_nameindex()) != {(socket.if_nametoindex("lo"), "lo")}:
        parser.error("run inside an isolated Linux network namespace with only lo")
    raw_payload = args.h264.read_bytes() if args.h264 else PREFIX + SPS + PREFIX + PPS
    with socket.socket() as source:
        source.bind((LOCAL, 5002))
        source.listen(1)
        with (socket.create_connection(source.getsockname(), 2),
              subprocess.Popen([args.binary.resolve()], stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT) as server):
            sender, _ = source.accept()
            try:
                # Poll the listener through procfs so startup has a deadline.
                await_condition(lambda: any(
                    line.split()[1].endswith(f":{8554:04X}") and line.split()[3] == "0A"
                    for line in Path("/proc/net/tcp").read_text().splitlines()[1:]
                ))
                with sender:
                    exercise_rtsp(sender, "tcp", 0)
                    exercise_rtsp(sender, "udp", 1)
                    with (socket.create_connection((LOCAL, 8555), 2) as raw,
                          raw.makefile("rb") as reader):
                        await_condition(packet_socket_open)
                        send_frame(sender, 70000, 50, PTS, 0, raw_payload)
                        received = read_exact(reader, len(raw_payload))
                        assert received == raw_payload
                    if args.raw_output:
                        args.raw_output.write_bytes(received)
                    await_condition(lambda: not packet_socket_open())
                    children = Path(f"/proc/{server.pid}/task/{server.pid}/children")
                    await_condition(lambda: not children.read_text().strip())
            finally:
                server.terminate()
                out, _ = server.communicate(timeout=4)
                print(out.decode(), end="")
    stats = f"last_encoder_seq=42 last_pts_ms={PTS + 100} cadence_intervals=2 cadence_ms=200"
    reports = [line for line in out.decode().splitlines() if line.startswith("2K capture ")]
    for channel in (0, 1):
        assert any(line.startswith(f"2K capture ch={channel} ") and stats in line
                   for line in reports), (channel, reports)
    print("PASS: real TCP/UDP RTP, SPS gate, FU-A marker, timestamp wrap, raw and client cleanup")


if __name__ == "__main__":
    main()
