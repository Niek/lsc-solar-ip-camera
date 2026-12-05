#!/usr/bin/env python3
"""Exercise the server's 2K clock handling, reconstruction and Annex B walk."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

import shutil
import sys
import unittest

SOURCE = Path(__file__).resolve().parents[1] / "tools/src/rtsp_server.c"

pre = r'''
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <time.h>
#define SOURCE_AK3918
#define RTP_CLOCK 90000U
#define MAIN_CHANNEL 0
#define SMOLRTSP_H264_NAL_UNIT_CODED_SLICE_NON_IDR 1
typedef struct { int unused; } RtspSink;
typedef struct { int unused; } MotionDetector;
static const unsigned char *expected_base;
static size_t expected_size, sent, marked, motion_samples;
static uint32_t expected_timestamp;
static const unsigned char expected_types[] = {7, 8, 5, 1};
static bool clock_fails;
static int fake_clock_gettime(clockid_t clock, struct timespec *ts) {
    assert(clock == CLOCK_MONOTONIC);
    if (clock_fails) {
        errno = EIO;
        return -1;
    }
    *ts = (struct timespec){2, 345000000};
    return 0;
}
#define clock_gettime fake_clock_gettime
static void motion_detector_update(MotionDetector *m, size_t n) {
    (void)m;
    assert(n == 2);
    motion_samples++;
}
static int send_h264_nal(RtspSink *s, uint32_t ts, const unsigned char *nal, size_t n, bool end) {
    (void)s;
    assert(ts == expected_timestamp);
    assert(n && nal >= expected_base && nal+n <= expected_base+expected_size);
    assert(!marked && sent < sizeof(expected_types));
    assert((nal[0] & 0x1f) == expected_types[sent]);
    sent++;
    if (end) marked++;
    return 0;
}
'''
main = r'''
static const unsigned char payload[] = {
    0,0,0,0,1,0x67,0x42, 0,0,1,0x68,0x12, 0,0,1,0x65,0xaa,
    0,0,1,0x61,0xbb, 0,0,1,0,0
};

static void put16(unsigned char *p, uint16_t v) {
    p[0] = v;
    p[1] = v >> 8;
}

static void put32(unsigned char *p, uint32_t v) {
    for (unsigned i = 0; i < 4; i++)
        p[i] = v >> (8 * i);
}

static size_t fragment(unsigned char *out, uint32_t seq, size_t total,
                       uint16_t index, uint16_t count, const unsigned char *data, size_t len) {
    out[0] = out[1] = 'h';
    put32(out + 2, seq);
    put32(out + 6, total);
    put16(out + 10, index);
    put16(out + 12, count);
    put16(out + 14, len);
    memcpy(out + AK_FRAGMENT_HEADER, data, len);
    return AK_FRAGMENT_HEADER + len;
}

static void frame(unsigned char *record, uint32_t seq, uint64_t pts, unsigned channel) {
    put16(record + 4, AK_TYPE_VIDEO);
    put16(record + 6, channel);
    put32(record + 8, seq);
    put32(record + 12, (uint32_t)pts);
    put32(record + 16, pts >> 32);
    if (channel == MAIN_CHANNEL) {
        record[20] = 1;
        put32(record + 21, sizeof(payload));
        memcpy(record + AK_MEDIA_HEADER, payload, sizeof(payload));
    } else {
        memcpy(record + AK_LEGACY_SUB_HEADER, payload, sizeof(payload));
    }
}

static int feed_frame(VideoSource *src, VideoChunk *chunk, const unsigned char *record,
                      uint32_t seq, size_t size) {
    unsigned char bytes[128];
    fragment(bytes, seq, size, 1, 1, record, size);
    return ak_fragment(src, bytes, chunk);
}

static void test_main(void) {
    const uint64_t pts = (UINT64_C(1) << 40) + UINT32_MAX / 90;
    unsigned char storage[128], record[AK_MEDIA_HEADER + sizeof(payload)] = {0};
    VideoSource src = {.message = storage, .channel = MAIN_CHANNEL};
    VideoChunk chunk = {0};
    RtspSink sink = {0};
    MotionDetector motion = {0};
    uint32_t before;

    frame(record, UINT32_MAX, pts, MAIN_CHANNEL);
    assert(feed_frame(&src, &chunk, record, 42, sizeof(record)) == 1);
    assert(chunk.len == sizeof(payload) && chunk.data == storage + AK_MEDIA_HEADER);
    assert(src.last_frame_seq == UINT32_MAX && src.last_pts == pts);
    before = chunk.timestamp;
    expected_base = chunk.data;
    expected_size = chunk.len;
    expected_timestamp = chunk.timestamp;
    assert(process_complete_frame(&sink, &motion, chunk.data, chunk.len, chunk.timestamp) == 0);
    assert(sent == 4 && marked == 1 && motion_samples == 1);

    frame(record, 0, pts + 100, MAIN_CHANNEL);
    assert(feed_frame(&src, &chunk, record, 45, sizeof(record)) == 1);
    assert(chunk.timestamp < before && chunk.timestamp - before == 9000);
    assert(src.last_frame_seq == 0 && src.sequence_gaps == 0);
    assert(src.cadence_intervals == 1 && src.cadence_ms == 100);

    frame(record, 2, pts + 300, MAIN_CHANNEL);
    assert(feed_frame(&src, &chunk, record, 46, sizeof(record)) == 1);
    assert(src.sequence_gaps == 1 && src.cadence_intervals == 1);
    frame(record, 3, pts + 250, MAIN_CHANNEL);
    assert(feed_frame(&src, &chunk, record, 47, sizeof(record)) == 1);
    frame(record, 4, pts + 250, MAIN_CHANNEL);
    assert(feed_frame(&src, &chunk, record, 48, sizeof(record)) == 1);
    frame(record, 5, pts + 2000, MAIN_CHANNEL);
    assert(feed_frame(&src, &chunk, record, 49, sizeof(record)) == 1);
    assert(src.pts_discontinuities == 3 && src.cadence_intervals == 1);

    /* A complete IPC record can still contain a truncated media header. */
    for (size_t size = 1; size <= AK_MEDIA_HEADER; size++)
        assert(feed_frame(&src, &chunk, record, 50, size) == 0);
    put32(record + 21, sizeof(payload) + 1);
    assert(feed_frame(&src, &chunk, record, 51, sizeof(record)) == 0);
    put32(record + 21, sizeof(payload) - 1);
    assert(feed_frame(&src, &chunk, record, 52, sizeof(record)) == 0);
    put32(record + 21, sizeof(payload));
    record[AK_MEDIA_HEADER] = 0xff;
    assert(feed_frame(&src, &chunk, record, 53, sizeof(record)) == 0);
    assert(src.malformed == AK_MEDIA_HEADER + 3 && src.frames == 6);
    assert(src.last_frame_seq == 5 && src.last_pts == pts + 2000);

    src = (VideoSource){.message = storage, .channel = 1};
    frame(record, 3, pts, 1);
    assert(feed_frame(&src, &chunk, record, 54, sizeof(record) - 1) == 1);
    assert(chunk.data == storage + AK_LEGACY_SUB_HEADER && chunk.len == sizeof(payload));
    assert(chunk.timestamp == (uint32_t)pts * 90U && !src.have_frame);
}

static void test_ipc(void) {
    unsigned char stream[AK_STREAM_BUFFER], storage[128], bytes[128];
    unsigned char record[AK_MEDIA_HEADER + sizeof(payload)] = {0};
    VideoSource src = {.stream = stream, .message = storage, .channel = MAIN_CHANNEL};
    VideoChunk chunk = {0};
    size_t size;
    uint32_t tcp = UINT32_MAX - 10;

    frame(record, 50, 1000, MAIN_CHANNEL);
    assert(feed_frame(&src, &chunk, record, 65535, sizeof(record)) == 1);
    frame(record, 51, 1100, MAIN_CHANNEL);
    size = fragment(bytes, 65536, sizeof(record), 1, 2, record, 20);
    ak_tcp_segment(&src, 123, tcp, 0, bytes, 10, 0);
    assert(ak_next_frame(&src, &chunk) == 0);
    ak_tcp_segment(&src, 123, tcp + 8, 0, bytes + 8, size - 8, 1);
    tcp += size;
    assert(ak_next_frame(&src, &chunk) == 0 && src.next_fragment == 2);
    size = fragment(bytes, 65536, sizeof(record), 2, 2, record + 20, sizeof(record) - 20);
    ak_tcp_segment(&src, 123, tcp, 0, bytes, size - 1, 2);
    assert(ak_next_frame(&src, &chunk) == 0);
    ak_tcp_segment(&src, 123, tcp + size - 1, 0, bytes + size - 1, 1, 3);
    tcp += size;
    assert(ak_next_frame(&src, &chunk) == 1 && src.message_seq == 65536);
    assert(src.last_frame_seq == 51 && src.tcp_gaps == 0 && src.ipc_errors == 0);

    size = fragment(bytes, 65537, sizeof(record), 1, 2, record, 20);
    ak_tcp_segment(&src, 123, tcp, 0, bytes, size, 4);
    assert(ak_next_frame(&src, &chunk) == 0 && src.next_fragment == 2);
    tcp += size;
    frame(record, 53, 1300, MAIN_CHANNEL);
    size = fragment(bytes, 65538, sizeof(record), 1, 1, record, sizeof(record));
    ak_tcp_segment(&src, 123, tcp + 1, 0, bytes, size, 5);
    assert(ak_next_frame(&src, &chunk) == 1);
    assert(src.sequence_gaps == 1 && src.tcp_gaps == 1 && src.ipc_errors == 1);

    fragment(bytes, 65539, sizeof(record), 1, 2, record, 20);
    assert(ak_fragment(&src, bytes, &chunk) == 0 && src.next_fragment == 2);
    fragment(bytes, 65539, sizeof(record), 2, 3, record + 20, sizeof(record) - 20);
    assert(ak_fragment(&src, bytes, &chunk) == 0 && src.ipc_errors == 2);
    fragment(bytes, 65540, sizeof(record), 1, 1, record, sizeof(record) - 1);
    assert(ak_fragment(&src, bytes, &chunk) == 0 && src.ipc_errors == 3);
}

int main(void) {
    assert(monotonic_ms() == 2345);
    clock_fails = true;
    assert(monotonic_ms() == -1 && errno == EIO);
    test_main();
    test_ipc();
    puts("PASS: monotonic clock errors, media bounds, PTS and sequence wrap, cadence, Annex B marker and motion, "
         "secondary offset, fragmented IPC and loss recovery");
}
'''
def run_synthetic(source_path, compiler, sanitize=False):
    source = source_path.read_text()
    def region(start, end):
        return source[source.index(start):source.index(end, source.index(start))]


    parts = [
        region("#define AK_MEDIA_PORT", "#else\n/* High profile"),
        region("static long long monotonic_ms(", "static int lock_fd("),
        region("/* A piece of Annex-B", "#ifndef SOURCE_AK3918\n/*"),
        region("typedef struct {\n    int fd;\n    uint16_t channel;", "static uint16_t be16"),
        region("static int ak_fragment_header_valid(", "static void ak_packet("),
        region("static ssize_t find_start_code(", "/*\n * Sends every NAL"),
        region("static int process_complete_frame(", "#endif\n\nstatic int discard_interleaved_frame"),
    ]
    flags = ["-O1", "-g", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
             "-fno-sanitize-recover=all"] if sanitize else ["-O2"]
    if sanitize and sys.platform.startswith("linux"):
        flags.append("-no-pie")
    with tempfile.TemporaryDirectory() as d:
        p = Path(d) / "test.c"
        p.write_text(pre + "\n".join(parts) + main)
        exe = Path(d) / "test"
        subprocess.run([compiler, "-std=c11", "-Wall", "-Wextra", "-Werror",
                        *flags, str(p), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)


class Rtsp2kSyntheticTests(unittest.TestCase):
    def test_synthetic(self):
        compiler = shutil.which(os.environ.get("CC", "cc"))
        if compiler is None:
            self.skipTest("C compiler not available")
        run_synthetic(SOURCE, compiler)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", nargs="?", type=Path, default=SOURCE)
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    compiler = shutil.which(os.environ.get("CC", "cc"))
    if compiler is None:
        parser.exit(0, "SKIP: C compiler not available\n")
    run_synthetic(args.source, compiler, args.sanitize)
