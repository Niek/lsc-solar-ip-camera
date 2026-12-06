/*
 * RTSP (port 8554) and raw Annex-B H.264 (port 8555) server for both cameras.
 * A path containing "sub_ch" selects the 640x360 sub-stream; any other path is
 * the main stream, so /main_ch and older URLs such as /live work. The raw port
 * serves the main stream.
 *
 * Video source, chosen at build time:
 * - 1K (Ingenic T23): the stock app appends each encoder's H.264 to dump.bs
 *   (main) or dump1.bs (sub) while that file exists.
 * - 2K (Anyka AK3918, -DSOURCE_AK3918): app_media streams media to app_boot
 *   over TCP 127.0.0.1:5002; each client process captures that loopback
 *   traffic passively and rebuilds the main channel's frames.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifdef SOURCE_AK3918
#include <linux/filter.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <linux/sockios.h>
#include <net/if.h>
#ifdef __arm__
#include <sys/syscall.h>
#endif
#endif

#include <smolrtsp.h>
#include <smolrtsp/nal/h264.h>

#define RAW_PORT 8555
#define RTSP_PORT 8554
#ifdef SOURCE_AK3918
/* Main profile, level 5.0 (2304x1296). */
#define SDP_PROFILE_LEVEL_ID "4d0032"
#define AK_MEDIA_PORT 5002
#define AK_FRAGMENT_HEADER 16
#define AK_FRAGMENT_MAX 0x4000
#define AK_FRAGMENT_COUNT_MAX 128
#define AK_MEDIA_HEADER 25
#define AK_LEGACY_SUB_HEADER 24
#define AK_REPORT_MS 60000
/* Treat a pause of more than a second as a discontinuity in cadence stats. */
#define AK_PTS_GAP_MS 1000
#define AK_TYPE_VIDEO 0x1000
#define AK_MESSAGE_MAX (1024 * 1024)
#define AK_STREAM_BUFFER (128 * 1024)
#define AK_PACKET_MAX 65600
/*
 * Capture buffer per client. The kernel doubles it and charges every client
 * for each packet on lo:5002, so a client stuck in send() pins this much
 * memory; 4 MiB each ran the 30 MB camera out of memory in a Wi-Fi stall.
 */
#define AK_SOCKET_BUFFER (128 * 1024)
/* Follow another consumer's connection only after the current one goes quiet. */
#define AK_FLOW_IDLE_MS 2000
#else
/* High profile, level 4.0 (1920x1080). */
#define SDP_PROFILE_LEVEL_ID "640028"
#endif
#define DUMP_DIR "/mnt/mountdir"
#define DUMP_PATH "/mnt/mountdir/dump.bs"
#define DUMP_NEW_PATH "/mnt/mountdir/dump.bs.new"
#define DUMP1_PATH "/mnt/mountdir/dump1.bs"
#define DUMP1_NEW_PATH "/mnt/mountdir/dump1.bs.new"
#define ROTATE_LOCK_PATH "/tmp/stone_dump_relay.rotate.lock"
#define ROTATE_AFTER (512 * 1024)
/* stone reopens dump.bs per write; give a write that raced a rotation time to land. */
#define ROTATE_DRAIN_MS 200
#define MAX_CLIENTS 4
#define MAIN_CHANNEL 0
#define SUB_CHANNEL 1
#define MOTION_FILE "/tmp/onvif_notify_server/motion_alarm"
#define MOTION_LOG "/tmp/mnt/sdcard/logs/video_motion.log"
#define MOTION_LOCK_PATH "/tmp/stone_dump_relay.motion.lock"

#define RTSP_SESSION "12345678"
#define RTP_PAYLOAD_TYPE 96
#define RTP_SSRC 0x5344554dU
#define RTP_CLOCK 90000U
#define VIDEO_FPS 15U
#define RTP_TS_STEP (RTP_CLOCK / VIDEO_FPS)
#define NAL_BUFFER_SIZE (1024 * 1024)
#define MOTION_WARMUP_FRAMES 120U
#define MOTION_HOLD_SECONDS 8
#define MOTION_MIN_SAMPLE_BYTES 18000U
#define MOTION_ABS_DELTA_BYTES 8000U
#define LISTEN_BACKLOG 8
#define CLIENT_IO_TIMEOUT_SECONDS 5
/* Fixed (doubled by the kernel), so autotuning cannot grow it on a slow link. */
#define CLIENT_SEND_BUFFER (64 * 1024)

typedef struct {
    int fd;
} SocketWriter;

typedef struct {
    int fd;
    SocketWriter writer;
    SmolRTSP_NalTransport *nal_transport;
    bool started; /* an SPS was sent, so the client can decode what follows */
    int channel;
} RtspSink;

/*
 * Follows a dump file across rotations. A reader keeps its descriptor on the
 * file it started with and drains it before moving to the file now at path.
 */
typedef struct {
    const char *path;
    const char *new_path;
    int fd;
    off_t offset;
    dev_t dev;
    ino_t ino;
    long long drain_until_ms;
} DumpReader;

typedef struct {
    unsigned int samples;
    uint32_t ema_q8;
    time_t active_until;
    int active;
} MotionDetector;

static int send_all(int fd, const void *buf, size_t len) {
    const unsigned char *p = buf;
    size_t pos = 0;

    while (pos < len) {
        ssize_t n = send(fd, p + pos, len - pos, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            return -1;
        }
        pos += (size_t)n;
    }
    return 0;
}

static void motion_log(const char *state, size_t sample, uint32_t avg) {
    FILE *fp = fopen(MOTION_LOG, "a");
    time_t now;

    if (fp == NULL) {
        return;
    }
    now = time(NULL);
    fprintf(fp, "%ld %s sample=%lu avg=%lu\n", (long)now, state,
            (unsigned long)sample, (unsigned long)avg);
    fclose(fp);
}

static void set_motion_file(int active, size_t sample, uint32_t avg) {
    if (active) {
        int fd;
        mkdir("/tmp/onvif_notify_server", 0777);
        fd = open(MOTION_FILE, O_CREAT | O_WRONLY, 0666);
        if (fd >= 0) {
            close(fd);
        }
        motion_log("motion-on", sample, avg);
    } else {
        unlink(MOTION_FILE);
        motion_log("motion-off", sample, avg);
    }
}

static int byte_motion_enabled(void) {
    const char *value = getenv("STONE_MOTION_BYTES");

    return value != NULL && strcmp(value, "1") == 0;
}

static void motion_detector_update(MotionDetector *det, size_t sample) {
    uint32_t avg;
    size_t threshold;
    time_t now;

    if (sample == 0) {
        return;
    }

    now = time(NULL);
    if (det->active && now >= det->active_until) {
        det->active = 0;
        set_motion_file(0, sample, det->ema_q8 >> 8);
    }

    if (det->ema_q8 == 0) {
        det->ema_q8 = (uint32_t)sample << 8;
    }
    avg = det->ema_q8 >> 8;
    threshold = (size_t)avg + (avg / 3U) + MOTION_ABS_DELTA_BYTES;

    if (det->samples >= MOTION_WARMUP_FRAMES &&
        sample > MOTION_MIN_SAMPLE_BYTES && sample > threshold) {
        det->active_until = now + MOTION_HOLD_SECONDS;
        if (!det->active) {
            det->active = 1;
            set_motion_file(1, sample, avg);
        }
    }

    if (det->samples < MOTION_WARMUP_FRAMES || !det->active) {
        det->ema_q8 = ((det->ema_q8 * 15U) + ((uint32_t)sample << 8)) / 16U;
    }
    det->samples++;
}

static ssize_t SocketWriter_write(VSelf, CharSlice99 data) {
    VSELF(SocketWriter);

    if (send_all(self->fd, data.ptr, data.len) < 0) {
        return -1;
    }
    return (ssize_t)data.len;
}

static void SocketWriter_lock(VSelf) {
    VSELF(SocketWriter);
    (void)self;
}

static void SocketWriter_unlock(VSelf) {
    VSELF(SocketWriter);
    (void)self;
}

static size_t SocketWriter_filled(VSelf) {
    VSELF(SocketWriter);
    (void)self;
    return 0;
}

static int SocketWriter_vwritef(VSelf, const char *restrict fmt, va_list ap) {
    VSELF(SocketWriter);
    char stack_buf[1024];
    char *buf = stack_buf;
    va_list copy;
    int needed;
    int ret;

    va_copy(copy, ap);
    needed = vsnprintf(stack_buf, sizeof(stack_buf), fmt, copy);
    va_end(copy);
    if (needed < 0) {
        return -1;
    }
    if ((size_t)needed >= sizeof(stack_buf)) {
        buf = malloc((size_t)needed + 1);
        if (buf == NULL) {
            return -1;
        }
        ret = vsnprintf(buf, (size_t)needed + 1, fmt, ap);
        if (ret != needed) {
            free(buf);
            return -1;
        }
    }

    ret = send_all(self->fd, buf, (size_t)needed) < 0 ? -1 : needed;
    if (buf != stack_buf) {
        free(buf);
    }
    return ret;
}

static int SocketWriter_writef(VSelf, const char *restrict fmt, ...) {
    VSELF(SocketWriter);
    va_list ap;
    int ret;

    va_start(ap, fmt);
    ret = SocketWriter_vwritef(self, fmt, ap);
    va_end(ap);
    return ret;
}

impl(SmolRTSP_Writer, SocketWriter);

static int make_server(int port) {
    int fd;
    int yes = 1;
    struct sockaddr_in addr;

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("socket");
        return -1;
    }
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        close(fd);
        return -1;
    }
    if (listen(fd, LISTEN_BACKLOG) < 0) {
        perror("listen");
        close(fd);
        return -1;
    }
    return fd;
}

static void set_client_timeouts(int fd) {
    struct timeval tv;

    tv.tv_sec = CLIENT_IO_TIMEOUT_SECONDS;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

/* The 2K has about 1.5 MB free; cap what a stalled client can queue. */
static void set_client_buffers(int fd) {
#ifdef SOURCE_AK3918
    int size = CLIENT_SEND_BUFFER;

    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
#else
    (void)fd;
#endif
}

/*
 * A socket closed with unsent data lives on as an orphan, holding its send
 * queue until TCP gives up (minutes when the link is stalled). Reset it
 * instead; a client that still had data queued is gone anyway.
 */
static void close_client(int fd) {
#ifdef SIOCOUTQNSD
    int unsent = 0;

    if (ioctl(fd, SIOCOUTQNSD, &unsent) == 0 && unsent > 0) {
        struct linger reset = {1, 0};

        fprintf(stderr, "resetting client with %d unsent bytes\n", unsent);
        setsockopt(fd, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset));
    }
#endif
    close(fd);
}

static long long monotonic_ms(void) {
#if defined(SOURCE_AK3918) && defined(__arm__)
    /* Stock AK3918 Linux 4.4 returns success from clock_gettime64 without
     * writing a time. Use the working ARM time32 syscall for monotonic time. */
    struct {
        int32_t tv_sec;
        int32_t tv_nsec;
    } ts;

    if (syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &ts) < 0)
        return -1;
#else
    struct timespec ts;

#ifdef SOURCE_AK3918
    if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0)
        return -1;
#else
    clock_gettime(CLOCK_MONOTONIC, &ts);
#endif
#endif
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int lock_fd(int fd, int wait) {
    struct flock fl;

    memset(&fl, 0, sizeof(fl));
    fl.l_type = F_WRLCK;
    fl.l_whence = SEEK_SET;
    return fcntl(fd, wait ? F_SETLKW : F_SETLK, &fl);
}

static int try_lock_motion_fd(void) {
    int fd = open(MOTION_LOCK_PATH, O_CREAT | O_RDWR, 0666);

    if (fd < 0) {
        return -1;
    }
    if (lock_fd(fd, 0) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int client_closed(int fd) {
    fd_set rfds;
    struct timeval tv;
    char c;
    int ret;

    FD_ZERO(&rfds);
    FD_SET(fd, &rfds);
    tv.tv_sec = 0;
    tv.tv_usec = 0;

    ret = select(fd + 1, &rfds, NULL, NULL, &tv);
    if (ret <= 0 || !FD_ISSET(fd, &rfds)) {
        return 0;
    }

    ret = (int)recv(fd, &c, 1, MSG_PEEK);
    return ret == 0 || (ret < 0 && errno != EAGAIN && errno != EINTR);
}

/* A piece of Annex-B H.264. A complete chunk is one whole frame with its own timestamp. */
typedef struct {
    const unsigned char *data;
    size_t len;
    int complete;
    uint32_t timestamp;
} VideoChunk;

#ifndef SOURCE_AK3918
/*
 * 1K source: dump.bs or dump1.bs. Each reader follows its file across
 * rotations. stone appends frames only while the file exists: a client
 * creates the file it reads, and the parent removes both after the last
 * client exits.
 */
static void stop_dump(void) {
    unlink(DUMP_PATH);
    unlink(DUMP_NEW_PATH);
    unlink(DUMP1_PATH);
    unlink(DUMP1_NEW_PATH);
}

static int dump_open(DumpReader *reader, int from_end) {
    struct stat st;

    reader->fd = open(reader->path, O_RDONLY);
    if (reader->fd < 0) {
        perror("open dump read");
        return -1;
    }
    if (fstat(reader->fd, &st) < 0) {
        perror("fstat dump");
        close(reader->fd);
        reader->fd = -1;
        return -1;
    }
    reader->dev = st.st_dev;
    reader->ino = st.st_ino;
    reader->offset = from_end ? st.st_size : 0;
    reader->drain_until_ms = 0;
    return 0;
}

static void dump_close(DumpReader *reader) {
    if (reader->fd >= 0) {
        close(reader->fd);
        reader->fd = -1;
    }
}

/*
 * Replace dump.bs with an empty file in one rename, so the path always exists
 * and frames written to the old file stay readable through open descriptors.
 */
static void dump_rotate(const DumpReader *reader) {
    struct stat st;
    int lock;
    int fd;

    lock = open(ROTATE_LOCK_PATH, O_CREAT | O_RDWR, 0666);
    if (lock < 0 || lock_fd(lock, 1) < 0) {
        perror("dump rotate lock");
        if (lock >= 0) {
            close(lock);
        }
        return;
    }
    /* Another reader may have rotated first. */
    if (stat(reader->path, &st) == 0 && st.st_dev == reader->dev && st.st_ino == reader->ino) {
        fd = open(reader->new_path, O_CREAT | O_TRUNC | O_WRONLY, 0666);
        if (fd < 0) {
            perror("open new dump");
        } else {
            close(fd);
            if (rename(reader->new_path, reader->path) < 0) {
                perror("rotate dump");
            }
        }
    }
    close(lock);
}

/* Returns bytes read, 0 when no new data is available yet, or -1 on error. */
static ssize_t dump_read(DumpReader *reader, unsigned char *buf, size_t len) {
    struct stat st;
    ssize_t n;
    long long now;

    n = pread(reader->fd, buf, len, reader->offset);
    if (n > 0) {
        reader->offset += n;
        return n;
    }
    if (n < 0) {
        if (errno == EINTR) {
            return 0;
        }
        perror("pread");
        return -1;
    }

    if (stat(reader->path, &st) < 0) {
        return 0;
    }
    if (st.st_dev == reader->dev && st.st_ino == reader->ino) {
        if (reader->offset >= ROTATE_AFTER) {
            dump_rotate(reader);
        }
        return 0;
    }

    /* The file was rotated: drain late writes, then follow the new file. */
    now = monotonic_ms();
    if (reader->drain_until_ms == 0) {
        reader->drain_until_ms = now + ROTATE_DRAIN_MS;
        return 0;
    }
    if (now < reader->drain_until_ms) {
        return 0;
    }
    dump_close(reader);
    return dump_open(reader, 0) < 0 ? -1 : 0;
}

typedef struct {
    DumpReader reader;
    unsigned char buf[8192];
} VideoSource;

/* Start live: SPS and PPS precede every IDR, so playback begins at the next one. */
static int source_open(VideoSource *src, int channel) {
    int fd;

    src->reader.path = channel == SUB_CHANNEL ? DUMP1_PATH : DUMP_PATH;
    src->reader.new_path = channel == SUB_CHANNEL ? DUMP1_NEW_PATH : DUMP_NEW_PATH;
    mkdir(DUMP_DIR, 0777);
    fd = open(src->reader.path, O_CREAT | O_RDWR, 0666);
    if (fd < 0) {
        perror("open dump trigger");
        return -1;
    }
    close(fd);
    return dump_open(&src->reader, 1);
}

/* Returns 1 with a chunk, 0 when nothing new arrived yet, or -1 on error. */
static int source_read(VideoSource *src, VideoChunk *chunk) {
    ssize_t n = dump_read(&src->reader, src->buf, sizeof(src->buf));

    if (n <= 0) {
        if (n == 0) {
            usleep(20000);
        }
        return (int)n;
    }
    chunk->data = src->buf;
    chunk->len = (size_t)n;
    chunk->complete = 0;
    chunk->timestamp = 0;
    return 1;
}

static void source_close(VideoSource *src) {
    dump_close(&src->reader);
}

#else /* SOURCE_AK3918 */

/* app_media streams continuously, so there is no dump file to manage. */
static void stop_dump(void) {}

/*
 * The 127.0.0.1:5002 stream is a sequence of fragments:
 *   "hh", u32 message seq, u32 message length,
 *   u16 fragment index (from 1), u16 fragment count, u16 fragment length
 * (little-endian), each followed by its part of the message. A message has a
 * Main video: 25-byte header (type +4, channel +6, encoder sequence +8,
 * 64-bit PTS ms +12, picture type +20, H.264 length +21), then Annex-B.
 * The substream layout has not been independently validated; retain its
 * existing 24-byte offset until physical evidence is available.
 */
typedef struct {
    int fd;
    uint16_t channel;
    unsigned char *packet;
    unsigned char *stream;
    size_t stream_len;
    unsigned char *message;
    size_t message_len;
    uint32_t message_total;
    uint32_t message_seq;
    uint16_t message_count;
    uint16_t next_fragment; /* 0 while waiting for the start of a message */
    int framed;             /* stream_len starts at a fragment header */
    int tcp_synced;
    uint32_t next_tcp_seq;
    uint16_t flow_port;
    long long flow_seen_ms;
    long long report_ms, opened_ms;
    bool capture_started;
    uint64_t frames, malformed, ipc_errors, sequence_gaps, pts_discontinuities;
    uint64_t tcp_gaps, stream_overflows, packets, drops, stats_errors;
    uint64_t last_pts, cadence_intervals, cadence_ms;
    uint32_t last_frame_seq;
    bool have_frame;
} VideoSource;

static uint16_t le16(const unsigned char *p) {
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t le32(const unsigned char *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint16_t be16(const unsigned char *p) {
    return (uint16_t)((p[0] << 8) | p[1]);
}

static uint32_t be32(const unsigned char *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) |
           (uint32_t)p[3];
}

static int ak_fragment_header_valid(const unsigned char *p) {
    uint32_t total = le32(p + 6);
    uint16_t index = le16(p + 10);
    uint16_t count = le16(p + 12);
    uint16_t len = le16(p + 14);

    return p[0] == 'h' && p[1] == 'h' && total > 0 &&
           total <= AK_MESSAGE_MAX && count > 0 && count <= AK_FRAGMENT_COUNT_MAX &&
           index >= 1 && index <= count && len > 0 && len <= AK_FRAGMENT_MAX &&
           len <= total;
}

static void ak_lose_sync(VideoSource *src) {
    if (src->next_fragment)
        src->ipc_errors++;
    src->framed = 0;
    src->next_fragment = 0;
}

static int ak_main_frame(VideoSource *src, const unsigned char *m, uint32_t total,
                         VideoChunk *chunk) {
    const unsigned char *data = m + AK_MEDIA_HEADER;
    size_t len = total - AK_MEDIA_HEADER;
    size_t prefix = 0;
    uint32_t frame_seq = le32(m + 8);
    uint64_t pts = (uint64_t)le32(m + 12) | ((uint64_t)le32(m + 16) << 32);

    if (le32(m + 21) != len)
        return 0;
    /* Annex B permits leading zero bytes before the first start code. */
    while (prefix < len && data[prefix] == 0)
        prefix++;
    if (prefix < 2 || prefix + 1 >= len || data[prefix] != 1 ||
        (data[prefix + 1] & 0x80) || !(data[prefix + 1] & 0x1f))
        return 0;

    if (src->have_frame) {
        bool consecutive = frame_seq == src->last_frame_seq + 1U;
        uint64_t delta = pts - src->last_pts;

        if (!consecutive)
            src->sequence_gaps++;
        if (pts <= src->last_pts || delta > AK_PTS_GAP_MS) {
            src->pts_discontinuities++;
        } else if (consecutive) {
            src->cadence_intervals++;
            src->cadence_ms += delta;
        }
    }
    src->have_frame = true;
    src->last_frame_seq = frame_seq;
    src->last_pts = pts;
    chunk->data = data;
    chunk->len = len;
    /* Truncate before multiplying because the RTP clock wraps modulo 2^32. */
    chunk->timestamp = (uint32_t)pts * (RTP_CLOCK / 1000U);
    return 1;
}

/* Adds one fragment; returns 1 when it completes a video frame of the channel read. */
static int ak_fragment(VideoSource *src, const unsigned char *p, VideoChunk *chunk) {
    uint32_t seq = le32(p + 2);
    uint32_t total = le32(p + 6);
    uint16_t index = le16(p + 10);
    uint16_t count = le16(p + 12);
    uint16_t len = le16(p + 14);
    const unsigned char *m = src->message;

    if (index == 1) {
        if (src->next_fragment)
            src->ipc_errors++;
        src->message_len = 0;
        src->message_total = total;
        src->message_seq = seq;
        src->message_count = count;
        src->next_fragment = 1;
    }
    if (index != src->next_fragment || seq != src->message_seq ||
        total != src->message_total || count != src->message_count ||
        src->message_len + len > total) {
        src->ipc_errors++;
        src->next_fragment = 0;
        return 0;
    }
    memcpy(src->message + src->message_len, p + AK_FRAGMENT_HEADER, len);
    src->message_len += len;
    src->next_fragment++;
    if (index < count) {
        return 0;
    }
    src->next_fragment = 0;
    if (src->message_len != total) {
        src->ipc_errors++;
        return 0;
    }
    if (total < 8) {
        src->malformed++;
        return 0;
    }
    if (le16(m + 4) != AK_TYPE_VIDEO || le16(m + 6) != src->channel)
        return 0;
    if (total <= (src->channel == MAIN_CHANNEL ? AK_MEDIA_HEADER : AK_LEGACY_SUB_HEADER)) {
        src->malformed++;
        return 0;
    }
    if (src->channel == MAIN_CHANNEL) {
        if (!ak_main_frame(src, m, total, chunk)) {
            src->malformed++;
            return 0;
        }
    } else {
        chunk->data = m + AK_LEGACY_SUB_HEADER;
        chunk->len = total - AK_LEGACY_SUB_HEADER;
        chunk->timestamp = le32(m + 12) * (RTP_CLOCK / 1000U);
    }
    src->frames++;
    chunk->complete = 1;
    return 1;
}

/* Consumes buffered stream bytes; returns 1 with a frame, 0 when it needs more data. */
static int ak_next_frame(VideoSource *src, VideoChunk *chunk) {
    size_t pos = 0;
    int found = 0;

    while (!found) {
        const unsigned char *p = src->stream + pos;
        size_t avail = src->stream_len - pos;
        uint16_t len;

        if (!src->framed) {
            /* After a gap, resynchronise on the first fragment of a message. */
            while (avail >= AK_FRAGMENT_HEADER &&
                   !(ak_fragment_header_valid(p) && le16(p + 10) == 1)) {
                p++;
                avail--;
            }
            pos = (size_t)(p - src->stream);
            if (avail < AK_FRAGMENT_HEADER) {
                break;
            }
            src->framed = 1;
        }
        if (avail < AK_FRAGMENT_HEADER) {
            break;
        }
        if (!ak_fragment_header_valid(p)) {
            src->ipc_errors++;
            ak_lose_sync(src);
            pos++;
            continue;
        }
        len = le16(p + 14);
        if (avail < AK_FRAGMENT_HEADER + (size_t)len) {
            break;
        }
        found = ak_fragment(src, p, chunk);
        pos += AK_FRAGMENT_HEADER + (size_t)len;
    }
    memmove(src->stream, src->stream + pos, src->stream_len - pos);
    src->stream_len -= pos;
    return found;
}

/* Appends a TCP segment from app_media in sequence order; a gap forces a resync. */
static void ak_tcp_segment(VideoSource *src, uint16_t port, uint32_t seq, int syn,
                           const unsigned char *data, size_t len, long long now) {
    int32_t diff;

    if (src->tcp_synced && port != src->flow_port) {
        if (now - src->flow_seen_ms < AK_FLOW_IDLE_MS) {
            return;
        }
        src->tcp_synced = 0;
    }
    if (syn) {
        src->tcp_synced = 0;
        seq++;
    }
    if (!src->tcp_synced) {
        src->tcp_synced = 1;
        src->flow_port = port;
        src->next_tcp_seq = seq;
        src->stream_len = 0;
        ak_lose_sync(src);
    }
    src->flow_seen_ms = now;

    diff = (int32_t)(seq - src->next_tcp_seq);
    if (diff > 0) {
        src->tcp_gaps++;
        src->stream_len = 0;
        ak_lose_sync(src);
        src->next_tcp_seq = seq;
    } else if (diff < 0) {
        /* Retransmission: keep only bytes not seen yet. */
        if ((size_t)-(int64_t)diff >= len) {
            return;
        }
        data += -(int64_t)diff;
        len -= (size_t)-(int64_t)diff;
    }
    if (len == 0) {
        return;
    }
    if (src->stream_len + len > AK_STREAM_BUFFER) {
        src->stream_overflows++;
        src->stream_len = 0;
        ak_lose_sync(src);
    }
    memcpy(src->stream + src->stream_len, data, len);
    src->stream_len += len;
    src->next_tcp_seq += (uint32_t)len;
}

static void ak_packet(VideoSource *src, const unsigned char *ip, size_t len, long long now) {
    const unsigned char *tcp;
    size_t ihl;
    size_t total;
    size_t doff;

    if (len < 20 || (ip[0] >> 4) != 4) {
        return;
    }
    ihl = (size_t)(ip[0] & 0x0f) * 4;
    total = be16(ip + 2);
    if (ihl < 20 || total < ihl + 20 || total > len || ip[9] != IPPROTO_TCP ||
        (be16(ip + 6) & 0x3fff) != 0) {
        return;
    }
    tcp = ip + ihl;
    doff = (size_t)(tcp[12] >> 4) * 4;
    if (be16(tcp) != AK_MEDIA_PORT || doff < 20 || ihl + doff > total) {
        return;
    }
    ak_tcp_segment(src, be16(tcp + 2), be32(tcp + 4), (tcp[13] & 0x02) != 0, tcp + doff,
                   total - ihl - doff, now);
}

/* Cumulative, bounded logging; PACKET_STATISTICS resets on read. */
static void source_report(VideoSource *src, long long now) {
    struct tpacket_stats stats;
    socklen_t len = sizeof(stats);
    if (getsockopt(src->fd, SOL_PACKET, PACKET_STATISTICS, &stats, &len) == 0 &&
        len >= sizeof(stats)) {
        src->packets += stats.tp_packets;
        src->drops += stats.tp_drops;
    } else {
        src->stats_errors++;
    }
    fprintf(stderr, "2K capture ch=%u elapsed_ms=%lld frames=%llu malformed=%llu "
            "ipc_errors=%llu seq_gap_events=%llu pts_discontinuities=%llu tcp_gaps=%llu "
            "stream_overflows=%llu packets=%llu capture_drops=%llu packet_stats_errors=%llu "
            "last_encoder_seq=%u last_pts_ms=%llu cadence_intervals=%llu cadence_ms=%llu\n",
            (unsigned)src->channel, now - src->opened_ms,
            (unsigned long long)src->frames, (unsigned long long)src->malformed,
            (unsigned long long)src->ipc_errors, (unsigned long long)src->sequence_gaps,
            (unsigned long long)src->pts_discontinuities,
            (unsigned long long)src->tcp_gaps, (unsigned long long)src->stream_overflows,
            (unsigned long long)src->packets, (unsigned long long)src->drops,
            (unsigned long long)src->stats_errors, (unsigned)src->last_frame_seq,
            (unsigned long long)src->last_pts, (unsigned long long)src->cadence_intervals,
            (unsigned long long)src->cadence_ms);
    src->report_ms = now;
}

static void source_close(VideoSource *src) {
    if (src->fd >= 0) {
        if (src->capture_started) {
            long long now = monotonic_ms();

            if (now >= 0)
                source_report(src, now);
            else
                perror("monotonic clock");
        }
        close(src->fd);
        src->fd = -1;
    }
    free(src->packet);
    free(src->stream);
    free(src->message);
    src->packet = src->stream = src->message = NULL;
}

static int source_open(VideoSource *src, int channel) {
    /* Keep incoming IPv4 TCP segments from port 5002; drop the loopback's outgoing copy. */
    static struct sock_filter code[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (uint32_t)(SKF_AD_OFF + SKF_AD_PKTTYPE)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, PACKET_OUTGOING, 8, 0),
        BPF_STMT(BPF_LD | BPF_B | BPF_ABS, 9),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, IPPROTO_TCP, 0, 6),
        BPF_STMT(BPF_LD | BPF_H | BPF_ABS, 6),
        BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, 0x3fff, 4, 0),
        BPF_STMT(BPF_LDX | BPF_B | BPF_MSH, 0),
        BPF_STMT(BPF_LD | BPF_H | BPF_IND, 0),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AK_MEDIA_PORT, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, AK_PACKET_MAX),
        BPF_STMT(BPF_RET | BPF_K, 0),
    };
    struct sock_fprog prog = {sizeof(code) / sizeof(code[0]), code};
    struct sockaddr_ll addr;
    struct timeval tv = {0, 100000};
    int size = AK_SOCKET_BUFFER;

    memset(src, 0, sizeof(*src));
    src->channel = (uint16_t)channel;
    src->packet = malloc(AK_PACKET_MAX);
    src->stream = malloc(AK_STREAM_BUFFER);
    src->message = malloc(AK_MESSAGE_MAX);
    /* Protocol 0 receives nothing until bind, so no packet skips the filter. */
    src->fd = socket(AF_PACKET, SOCK_DGRAM, 0);
    if (src->packet == NULL || src->stream == NULL || src->message == NULL || src->fd < 0) {
        perror("loopback capture");
        source_close(src);
        return -1;
    }
    if (setsockopt(src->fd, SOL_SOCKET, SO_ATTACH_FILTER, &prog, sizeof(prog)) < 0) {
        perror("attach filter");
        source_close(src);
        return -1;
    }
    if (setsockopt(src->fd, SOL_SOCKET, SO_RCVBUFFORCE, &size, sizeof(size)) < 0) {
        setsockopt(src->fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
    }
    setsockopt(src->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    memset(&addr, 0, sizeof(addr));
    addr.sll_family = AF_PACKET;
    addr.sll_protocol = htons(ETH_P_IP);
    addr.sll_ifindex = (int)if_nametoindex("lo");
    if (addr.sll_ifindex == 0 || bind(src->fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind lo");
        source_close(src);
        return -1;
    }
    src->opened_ms = src->report_ms = monotonic_ms();
    if (src->opened_ms < 0) {
        perror("monotonic clock");
        source_close(src);
        return -1;
    }
    src->capture_started = true;
    return 0;
}

/* Returns 1 with a frame, 0 when none completed within the receive timeout, or -1. */
/* Reads at most one packet, so callers check their client between packets even
 * while the stream carries no frame of their channel. */
static int source_read(VideoSource *src, VideoChunk *chunk) {
    struct sockaddr_ll from;
    socklen_t from_len = sizeof(from);
    ssize_t n;
    int receive_error;
    long long now;

    if (ak_next_frame(src, chunk)) {
        return 1;
    }
    n = recvfrom(src->fd, src->packet, AK_PACKET_MAX, 0, (struct sockaddr *)&from, &from_len);
    receive_error = n < 0 ? errno : 0;
    now = monotonic_ms();
    if (now < 0) {
        perror("monotonic clock");
        return -1;
    }
    if (now - src->report_ms >= AK_REPORT_MS)
        source_report(src, now);
    if (n < 0) {
        if (receive_error == EAGAIN || receive_error == EWOULDBLOCK || receive_error == EINTR) {
            return 0;
        }
        errno = receive_error;
        perror("recvfrom");
        return -1;
    }
    if (from.sll_pkttype != PACKET_OUTGOING) {
        ak_packet(src, src->packet, (size_t)n, now);
    }
    return ak_next_frame(src, chunk);
}

#endif /* SOURCE_AK3918 */

static void relay_raw_client(int cfd) {
    VideoSource source;
    VideoChunk chunk;

    printf("raw client connected\n");
    if (source_open(&source, MAIN_CHANNEL) < 0) {
        return;
    }
    while (!client_closed(cfd)) {
        int ret = source_read(&source, &chunk);

        if (ret < 0) {
            break;
        }
        if (ret > 0 && send_all(cfd, chunk.data, chunk.len) < 0) {
            break;
        }
    }
    source_close(&source);
    printf("raw client disconnected\n");
}

static int method_is(const SmolRTSP_Request *req, const char *method) {
    size_t len = strlen(method);

    return req->start_line.method.len == len &&
           memcmp(req->start_line.method.ptr, method, len) == 0;
}

static int read_rtsp_request(int fd, char *buf, size_t buf_len,
                             SmolRTSP_Request *req) {
    size_t pos = 0;

    while (pos + 1 < buf_len) {
        SmolRTSP_ParseResult result;
        ssize_t n = recv(fd, buf + pos, buf_len - pos - 1, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            return 0;
        }
        pos += (size_t)n;
        buf[pos] = '\0';

        *req = SmolRTSP_Request_uninit();
        result = SmolRTSP_Request_parse(req, CharSlice99_new(buf, pos));
        if (SmolRTSP_ParseResult_is_complete(result)) {
            return 1;
        }
        if (SmolRTSP_ParseResult_is_failure(result)) {
            return -1;
        }
    }
    return -1;
}

static ssize_t rtsp_respond(RtspSink *sink, const SmolRTSP_Request *req,
                            SmolRTSP_StatusCode code, const char *reason) {
    SmolRTSP_Writer writer = DYN(SocketWriter, SmolRTSP_Writer, &sink->writer);
    SmolRTSP_Context *ctx = SmolRTSP_Context_new(writer, req->cseq);
    ssize_t ret;

    smolrtsp_header(ctx, SMOLRTSP_HEADER_SERVER, "LSC-Tuya-smolrtsp");
    ret = smolrtsp_respond(ctx, code, reason);
    VTABLE(SmolRTSP_Context, SmolRTSP_Droppable).drop(ctx);
    return ret;
}

static ssize_t rtsp_options(RtspSink *sink, const SmolRTSP_Request *req) {
    SmolRTSP_Writer writer = DYN(SocketWriter, SmolRTSP_Writer, &sink->writer);
    SmolRTSP_Context *ctx = SmolRTSP_Context_new(writer, req->cseq);
    ssize_t ret;

    smolrtsp_header(ctx, SMOLRTSP_HEADER_SERVER, "LSC-Tuya-smolrtsp");
    smolrtsp_header(ctx, SMOLRTSP_HEADER_PUBLIC,
                    "OPTIONS, DESCRIBE, SETUP, PLAY, TEARDOWN, GET_PARAMETER");
    ret = smolrtsp_respond_ok(ctx);
    VTABLE(SmolRTSP_Context, SmolRTSP_Droppable).drop(ctx);
    return ret;
}

static ssize_t rtsp_describe(RtspSink *sink, const SmolRTSP_Request *req) {
    static char sdp[] =
        "v=0\r\n"
        "o=- 0 0 IN IP4 0.0.0.0\r\n"
        "s=LSC Camera\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "t=0 0\r\n"
        "a=control:*\r\n"
        "m=video 0 RTP/AVP 96\r\n"
        "a=rtpmap:96 H264/90000\r\n"
        "a=fmtp:96 packetization-mode=1;profile-level-id=" SDP_PROFILE_LEVEL_ID "\r\n"
#ifndef SOURCE_AK3918
        "a=framerate:15\r\n"
#endif
        "a=control:trackID=0\r\n";
    SmolRTSP_Writer writer = DYN(SocketWriter, SmolRTSP_Writer, &sink->writer);
    SmolRTSP_Context *ctx = SmolRTSP_Context_new(writer, req->cseq);
    ssize_t ret;

    smolrtsp_header(ctx, SMOLRTSP_HEADER_SERVER, "LSC-Tuya-smolrtsp");
    smolrtsp_header(ctx, SMOLRTSP_HEADER_CONTENT_TYPE, "application/sdp");
    smolrtsp_body(ctx, CharSlice99_from_str(sdp));
    ret = smolrtsp_respond_ok(ctx);
    VTABLE(SmolRTSP_Context, SmolRTSP_Droppable).drop(ctx);
    return ret;
}

static void rtsp_sink_close(RtspSink *sink) {
    if (sink->nal_transport != NULL) {
        VTABLE(SmolRTSP_NalTransport, SmolRTSP_Droppable).drop(sink->nal_transport);
        sink->nal_transport = NULL;
    }
}

static int setup_udp_transport(RtspSink *sink, const struct sockaddr_in *peer,
                               const SmolRTSP_PortPair *client_port,
                               uint16_t *server_port) {
    int fd;
    struct sockaddr_in local;
    struct sockaddr_in dest;
    socklen_t local_len = sizeof(local);
    SmolRTSP_Transport transport;
    SmolRTSP_RtpTransport *rtp_transport;

    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        perror("udp socket");
        return -1;
    }

    memset(&local, 0, sizeof(local));
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    local.sin_port = 0;
    if (bind(fd, (struct sockaddr *)&local, sizeof(local)) < 0) {
        perror("udp bind");
        close(fd);
        return -1;
    }
    if (getsockname(fd, (struct sockaddr *)&local, &local_len) < 0) {
        perror("getsockname");
        close(fd);
        return -1;
    }

    dest = *peer;
    dest.sin_port = htons(client_port->rtp_port);
    *server_port = ntohs(local.sin_port);

    transport = smolrtsp_transport_udp_address(fd, &dest, sizeof(dest));
    rtp_transport = SmolRTSP_RtpTransport_new_with_ssrc(
        transport, RTP_PAYLOAD_TYPE, RTP_CLOCK, RTP_SSRC);
    sink->nal_transport = SmolRTSP_NalTransport_new(rtp_transport);
    return 0;
}

static int rtsp_setup(RtspSink *sink, const struct sockaddr_in *peer,
                      const SmolRTSP_Request *req) {
    CharSlice99 transport_value;
    SmolRTSP_TransportConfig config;
    bool transport_found;
    char transport_reply[160];
    uint8_t channel = 0;
    uint16_t server_port = 0;

    transport_found =
        SmolRTSP_HeaderMap_find(&req->header_map, SMOLRTSP_HEADER_TRANSPORT,
                                &transport_value);
    if (!transport_found || smolrtsp_parse_transport(&config, transport_value) < 0) {
        rtsp_respond(sink, req, SMOLRTSP_STATUS_UNSUPPORTED_TRANSPORT,
                     "Unsupported Transport");
        return -1;
    }

    rtsp_sink_close(sink);
    if (config.lower == SmolRTSP_LowerTransport_TCP) {
        SmolRTSP_Writer writer = DYN(SocketWriter, SmolRTSP_Writer, &sink->writer);
        SmolRTSP_Transport transport;
        SmolRTSP_RtpTransport *rtp_transport;

        ifLet(config.interleaved, SmolRTSP_ChannelPair_Some, interleaved) {
            channel = interleaved->rtp_channel;
        }
        transport = smolrtsp_transport_tcp(writer, channel, 0);
        rtp_transport = SmolRTSP_RtpTransport_new_with_ssrc(
            transport, RTP_PAYLOAD_TYPE, RTP_CLOCK, RTP_SSRC);
        sink->nal_transport = SmolRTSP_NalTransport_new(rtp_transport);
        snprintf(transport_reply, sizeof(transport_reply),
                 "RTP/AVP/TCP;unicast;interleaved=%u-%u", channel, channel + 1);
    } else {
        bool ok = false;

        ifLet(config.client_port, SmolRTSP_PortPair_Some, client_port) {
            if (setup_udp_transport(sink, peer, client_port, &server_port) == 0) {
                snprintf(transport_reply, sizeof(transport_reply),
                         "RTP/AVP;unicast;client_port=%u-%u;server_port=%u-%u",
                         client_port->rtp_port, client_port->rtcp_port, server_port,
                         server_port + 1);
                ok = true;
            }
        }
        if (!ok) {
            rtsp_respond(sink, req, SMOLRTSP_STATUS_UNSUPPORTED_TRANSPORT,
                         "Unsupported Transport");
            return -1;
        }
    }

    {
        SmolRTSP_Writer writer = DYN(SocketWriter, SmolRTSP_Writer, &sink->writer);
        SmolRTSP_Context *ctx = SmolRTSP_Context_new(writer, req->cseq);
        ssize_t ret;

        smolrtsp_header(ctx, SMOLRTSP_HEADER_SERVER, "LSC-Tuya-smolrtsp");
        smolrtsp_header(ctx, SMOLRTSP_HEADER_TRANSPORT, "%s", transport_reply);
        smolrtsp_header(ctx, SMOLRTSP_HEADER_SESSION, RTSP_SESSION);
        ret = smolrtsp_respond_ok(ctx);
        VTABLE(SmolRTSP_Context, SmolRTSP_Droppable).drop(ctx);
        return ret < 0 ? -1 : 0;
    }
}

static ssize_t rtsp_play(RtspSink *sink, const SmolRTSP_Request *req) {
    SmolRTSP_Writer writer = DYN(SocketWriter, SmolRTSP_Writer, &sink->writer);
    SmolRTSP_Context *ctx = SmolRTSP_Context_new(writer, req->cseq);
    ssize_t ret;

    smolrtsp_header(ctx, SMOLRTSP_HEADER_SERVER, "LSC-Tuya-smolrtsp");
    smolrtsp_header(ctx, SMOLRTSP_HEADER_SESSION, RTSP_SESSION);
    smolrtsp_header(ctx, SMOLRTSP_HEADER_RANGE, "npt=now-");
    ret = smolrtsp_respond_ok(ctx);
    VTABLE(SmolRTSP_Context, SmolRTSP_Droppable).drop(ctx);
    return ret;
}

static int send_h264_nal(RtspSink *sink, uint32_t timestamp,
#ifdef SOURCE_AK3918
                         const unsigned char *nal, size_t nal_len, bool is_au_end) {
#else
                         const unsigned char *nal, size_t nal_len) {
#endif
    uint8_t nal_type;
#ifndef SOURCE_AK3918
    bool is_au_end;
#endif
    SmolRTSP_NalUnit nalu;

    if (nal_len == 0) {
        return 0;
    }
    if (sink->nal_transport == NULL) {
        return -1;
    }

    nal_type = nal[0] & 0x1f;
    if (!sink->started) {
        if (nal_type != SMOLRTSP_H264_NAL_UNIT_SPS) {
            return 0;
        }
        sink->started = true;
    }
#ifndef SOURCE_AK3918
    is_au_end = nal_type == SMOLRTSP_H264_NAL_UNIT_CODED_SLICE_NON_IDR ||
                nal_type == SMOLRTSP_H264_NAL_UNIT_CODED_SLICE_IDR;
#endif
    nalu = (SmolRTSP_NalUnit){
        .header = SmolRTSP_NalHeader_H264(SmolRTSP_H264NalHeader_parse(nal[0])),
        .payload = U8Slice99_new((uint8_t *)nal + 1, nal_len - 1),
    };
    return SmolRTSP_NalTransport_send_packet(
        sink->nal_transport, SmolRTSP_RtpTimestamp_Raw(timestamp), is_au_end, nalu);
}

static ssize_t find_start_code(const unsigned char *buf, size_t len, size_t from,
                               size_t *start_len) {
    size_t i;

    for (i = from; i + 3 <= len; i++) {
        if (buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1) {
            *start_len = 3;
            return (ssize_t)i;
        }
        if (i + 4 <= len && buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 0 &&
            buf[i + 3] == 1) {
            *start_len = 4;
            return (ssize_t)i;
        }
    }
    return -1;
}

/*
 * Sends every NAL unit in buf that is followed by a start code and keeps the
 * rest for the next call. A complete frame is sent whole with the timestamp
 * given; otherwise the timestamp advances one frame period per slice.
 */
#ifndef SOURCE_AK3918
static int process_nal_buffer(RtspSink *sink, MotionDetector *motion, unsigned char *buf,
                              size_t *len, uint32_t *timestamp, int complete) {
    for (;;) {
        size_t first_len = 0;
        size_t next_len = 0;
        ssize_t first = find_start_code(buf, *len, 0, &first_len);
        ssize_t next;
        size_t nal_start;
        size_t nal_len;
        uint8_t nal_type;

        if (first < 0) {
            *len = 0;
            return 0;
        }
        if (first > 0) {
            memmove(buf, buf + first, *len - (size_t)first);
            *len -= (size_t)first;
            first = 0;
        }

        next = find_start_code(buf, *len, first_len, &next_len);
        (void)next_len;
        if (next < 0) {
            if (!complete) {
                return 0;
            }
            next = (ssize_t)*len;
        }

        nal_start = first_len;
        nal_len = (size_t)next - nal_start;
        while (nal_len > 0 && buf[nal_start + nal_len - 1] == 0) {
            nal_len--;
        }

        if (nal_len > 0) {
            nal_type = buf[nal_start] & 0x1f;
            if (motion != NULL &&
                nal_type == SMOLRTSP_H264_NAL_UNIT_CODED_SLICE_NON_IDR) {
                motion_detector_update(motion, nal_len);
            }
            if (send_h264_nal(sink, *timestamp, buf + nal_start, nal_len) < 0) {
                return -1;
            }
            if (!complete && (nal_type == SMOLRTSP_H264_NAL_UNIT_CODED_SLICE_NON_IDR ||
                              nal_type == SMOLRTSP_H264_NAL_UNIT_CODED_SLICE_IDR)) {
                *timestamp += RTP_TS_STEP;
            }
        }

        memmove(buf, buf + next, *len - (size_t)next);
        *len -= (size_t)next;
    }
}

#else
/* Complete 2K access units live in the source buffer until the next read.
 * Walk the bytes directly: no separate NAL buffer, no frame copy or memmove.
 * Preserve the existing SPS gate; mark only the final nonempty NAL of an AU.
 */
static int process_complete_frame(RtspSink *sink, MotionDetector *motion,
                                  const unsigned char *buf, size_t len,
                                  uint32_t timestamp) {
    size_t prefix = 0, pending_len = 0;
    const unsigned char *pending = NULL;
    ssize_t first = find_start_code(buf, len, 0, &prefix);
    while (first >= 0) {
        size_t start = (size_t)first + prefix;
        size_t next_prefix = 0;
        ssize_t next = find_start_code(buf, len, start, &next_prefix);
        size_t end = next < 0 ? len : (size_t)next;
        while (end > start && buf[end - 1] == 0)
            end--;
        if (end > start) {
            if (pending && send_h264_nal(sink, timestamp, pending, pending_len, false) < 0)
                return -1;
            pending = buf + start;
            pending_len = end - start;
            if (motion != NULL && (pending[0] & 0x1f) == SMOLRTSP_H264_NAL_UNIT_CODED_SLICE_NON_IDR)
                motion_detector_update(motion, pending_len);
        }
        first = next;
        prefix = next_prefix;
    }
    return pending ? send_h264_nal(sink, timestamp, pending, pending_len, true) : 0;
}
#endif

static int discard_interleaved_frame(int fd) {
    unsigned char header[4];
    unsigned char scratch[256];
    uint16_t payload_len;
    uint8_t channel_id;

    if (recv(fd, header, sizeof(header), 0) != (ssize_t)sizeof(header)) {
        return -1;
    }
    smolrtsp_parse_interleaved_header(header, &channel_id, &payload_len);
    (void)channel_id;

    while (payload_len > 0) {
        ssize_t want = payload_len > sizeof(scratch) ? sizeof(scratch) : payload_len;
        ssize_t n = recv(fd, scratch, (size_t)want, 0);
        if (n <= 0) {
            return -1;
        }
        payload_len = (uint16_t)(payload_len - (uint16_t)n);
    }
    return 0;
}

static int rtsp_stream_control(RtspSink *sink) {
    fd_set rfds;
    struct timeval tv;
    unsigned char peek[4];
    ssize_t n;
    char req_buf[1024];
    SmolRTSP_Request req;

    FD_ZERO(&rfds);
    FD_SET(sink->fd, &rfds);
    tv.tv_sec = 0;
    tv.tv_usec = 0;

    if (select(sink->fd + 1, &rfds, NULL, NULL, &tv) <= 0 ||
        !FD_ISSET(sink->fd, &rfds)) {
        return 0;
    }

    n = recv(sink->fd, peek, sizeof(peek), MSG_PEEK);
    if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
        return 1;
    }
    if (n < 0) {
        return 0;
    }
    if (peek[0] == '$') {
        return discard_interleaved_frame(sink->fd) < 0;
    }

    if (read_rtsp_request(sink->fd, req_buf, sizeof(req_buf), &req) <= 0) {
        return 1;
    }
    if (method_is(&req, "GET_PARAMETER") || method_is(&req, "OPTIONS")) {
        rtsp_respond(sink, &req, SMOLRTSP_STATUS_OK, "OK");
        return 0;
    }
    if (method_is(&req, "TEARDOWN")) {
        rtsp_respond(sink, &req, SMOLRTSP_STATUS_OK, "OK");
    }
    return 1;
}

static int stream_rtsp_h264(RtspSink *sink) {
#ifndef SOURCE_AK3918
    static unsigned char nal_buf[NAL_BUFFER_SIZE];
#endif
    MotionDetector motion;
    VideoSource source;
    VideoChunk chunk;
#ifndef SOURCE_AK3918
    size_t nal_len = 0;
#endif
    int motion_lock_fd = -1;
    /* The byte thresholds are tuned for the main stream. */
    int detect_motion = sink->channel == MAIN_CHANNEL && byte_motion_enabled();
#ifndef SOURCE_AK3918
    uint32_t timestamp = (uint32_t)time(NULL) * RTP_CLOCK;
#endif
    time_t next_motion_lock_try = 0;

    memset(&motion, 0, sizeof(motion));
    if (source_open(&source, sink->channel) < 0) {
        return -1;
    }

    while (!rtsp_stream_control(sink)) {
        int ret = source_read(&source, &chunk);

        if (ret < 0) {
            break;
        }
        if (ret == 0) {
            continue;
        }
#ifndef SOURCE_AK3918
        if (nal_len + chunk.len > sizeof(nal_buf)) {
            fprintf(stderr, "NAL parser buffer overflow; resyncing\n");
            nal_len = 0;
            if (chunk.len > sizeof(nal_buf)) {
                continue;
            }
        }
        memcpy(nal_buf + nal_len, chunk.data, chunk.len);
        nal_len += chunk.len;
        if (chunk.complete) {
            timestamp = chunk.timestamp;
        }
#endif
        if (detect_motion && motion_lock_fd < 0) {
            time_t now = time(NULL);
            if (now >= next_motion_lock_try) {
                motion_lock_fd = try_lock_motion_fd();
                next_motion_lock_try = now + 1;
            }
        }
#ifdef SOURCE_AK3918
        if (process_complete_frame(sink, detect_motion && motion_lock_fd >= 0 ? &motion : NULL,
                                   chunk.data, chunk.len, chunk.timestamp) < 0) {
            break;
        }
#else
        if (process_nal_buffer(sink, detect_motion && motion_lock_fd >= 0 ? &motion : NULL,
                               nal_buf, &nal_len, &timestamp, chunk.complete) < 0) {
            break;
        }
#endif
    }

    source_close(&source);
    if (detect_motion && motion_lock_fd >= 0 && motion.active) {
        set_motion_file(0, 0, motion.ema_q8 >> 8);
    }
    if (motion_lock_fd >= 0) {
        close(motion_lock_fd);
    }
    return 0;
}

static int request_channel(const SmolRTSP_Request *req) {
    CharSlice99 uri = req->start_line.uri;
    static const char sub[] = "sub_ch";
    size_t i;

    for (i = 0; i + sizeof(sub) - 1 <= uri.len; i++) {
        if (memcmp(uri.ptr + i, sub, sizeof(sub) - 1) == 0) {
            return SUB_CHANNEL;
        }
    }
    return MAIN_CHANNEL;
}

static void handle_rtsp_client(int cfd, const struct sockaddr_in *peer) {
    char req_buf[4096];
    SmolRTSP_Request req;
    RtspSink sink;

    memset(&sink, 0, sizeof(sink));
    sink.fd = cfd;
    sink.writer.fd = cfd;

    printf("smolrtsp client connected\n");
    for (;;) {
        int ret = read_rtsp_request(cfd, req_buf, sizeof(req_buf), &req);
        if (ret <= 0) {
            break;
        }
        /* Track URLs extend the stream URL; a session never switches back to main. */
        if (request_channel(&req) == SUB_CHANNEL) {
            sink.channel = SUB_CHANNEL;
        }

        if (method_is(&req, "OPTIONS")) {
            if (rtsp_options(&sink, &req) < 0) {
                break;
            }
        } else if (method_is(&req, "DESCRIBE")) {
            if (rtsp_describe(&sink, &req) < 0) {
                break;
            }
        } else if (method_is(&req, "SETUP")) {
            if (rtsp_setup(&sink, peer, &req) < 0) {
                break;
            }
        } else if (method_is(&req, "PLAY")) {
            if (rtsp_play(&sink, &req) < 0) {
                break;
            }
            stream_rtsp_h264(&sink);
            break;
        } else if (method_is(&req, "GET_PARAMETER")) {
            if (rtsp_respond(&sink, &req, SMOLRTSP_STATUS_OK, "OK") < 0) {
                break;
            }
        } else if (method_is(&req, "TEARDOWN")) {
            rtsp_respond(&sink, &req, SMOLRTSP_STATUS_OK, "OK");
            break;
        } else {
            rtsp_respond(&sink, &req, SMOLRTSP_STATUS_METHOD_NOT_ALLOWED,
                         "Method Not Allowed");
        }
    }

    rtsp_sink_close(&sink);
    printf("smolrtsp client disconnected\n");
}

/*
 * Each client runs in its own process. On the 1K the parent counts them and
 * removes the dump files after the last one exits, so a crashed client cannot
 * leave the stock app dumping forever.
 */
static int active_clients;

static void accept_client(int sfd, int other_sfd, int raw) {
    struct sockaddr_in peer;
    socklen_t peer_len = sizeof(peer);
    int cfd = accept(sfd, (struct sockaddr *)&peer, &peer_len);
    pid_t pid;

    if (cfd < 0) {
        if (errno != EINTR) {
            perror("accept");
        }
        return;
    }
    if (active_clients >= MAX_CLIENTS) {
        fprintf(stderr, "refusing client: %d already connected\n", active_clients);
        close(cfd);
        return;
    }
    set_client_timeouts(cfd);
    set_client_buffers(cfd);
    pid = fork();
    if (pid < 0) {
        perror("fork");
        close(cfd);
        return;
    }
    if (pid == 0) {
        close(sfd);
        close(other_sfd);
        if (raw) {
            relay_raw_client(cfd);
        } else {
            handle_rtsp_client(cfd, &peer);
        }
        close_client(cfd);
        _exit(0);
    }
    active_clients++;
    close(cfd);
}

static void reap_clients(void) {
    int had_clients = active_clients > 0;

    while (waitpid(-1, NULL, WNOHANG) > 0) {
        if (active_clients > 0) {
            active_clients--;
        }
    }
    if (had_clients && active_clients == 0) {
        stop_dump();
        if (byte_motion_enabled()) {
            unlink(MOTION_FILE);
        }
    }
}

int main(void) {
    int raw_sfd;
    int rtsp_sfd;

    signal(SIGPIPE, SIG_IGN);
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IOLBF, 0);
    stop_dump();

    raw_sfd = make_server(RAW_PORT);
    rtsp_sfd = make_server(RTSP_PORT);
    if (raw_sfd < 0 || rtsp_sfd < 0) {
        return 1;
    }

#ifdef SOURCE_AK3918
    printf("rtsp server listening raw=%d rtsp=%d source=lo:%d\n", RAW_PORT, RTSP_PORT,
           AK_MEDIA_PORT);
#else
    printf("rtsp server listening raw=%d rtsp=%d source=%s\n", RAW_PORT, RTSP_PORT,
           DUMP_PATH);
#endif
    for (;;) {
        fd_set rfds;
        struct timeval tv;
        int max_fd = raw_sfd > rtsp_sfd ? raw_sfd : rtsp_sfd;
        int ret;

        FD_ZERO(&rfds);
        FD_SET(raw_sfd, &rfds);
        FD_SET(rtsp_sfd, &rfds);
        tv.tv_sec = 1;
        tv.tv_usec = 0;

        ret = select(max_fd + 1, &rfds, NULL, NULL, &tv);
        reap_clients();
        if (ret < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("select");
            sleep(1);
            continue;
        }
        if (ret > 0 && FD_ISSET(rtsp_sfd, &rfds)) {
            accept_client(rtsp_sfd, raw_sfd, 0);
        }
        if (ret > 0 && FD_ISSET(raw_sfd, &rfds)) {
            accept_client(raw_sfd, rtsp_sfd, 1);
        }
    }
}
