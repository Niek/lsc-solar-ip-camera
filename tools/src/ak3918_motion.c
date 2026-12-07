/*
 * Motion events for the 2K (Anyka AK3918).
 *
 * app_media runs the chip's motion detection and its person/face detector on
 * every boot and sends each result to app_boot over TCP 127.0.0.1:5002 as one
 * 182-byte message: type 0x1000, sub-type 0x16, u32 box count at 8, then ten
 * 17-byte boxes (u8 kind: 0 person, 1 face, 2 motion; u32 left, top, right,
 * bottom). This program captures those messages passively on lo, like the
 * RTSP server does for video, and keeps the ONVIF notify server's input file
 * present while detections keep coming. With --wake, for a boot the motion
 * sensor caused, the event starts at once and stays on until an ONVIF client
 * has pulled it (plus the usual hold), at most WAKE_MAX_MS: a recorder such as
 * UniFi Protect only subscribes once a minute.
 *
 * The filter only sees a detection at the start of a TCP segment. If TCP
 * merges one into a video segment it is missed, but detections repeat at
 * 5 fps while something moves.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/filter.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define MEDIA_PORT 5002
#define FRAGMENT_HEADER 16
#define DETECTION_LENGTH 0xb6
#define BOX_SIZE 17
#define BOX_MAX 10
#define CAPTURE_MAX 1024
#define HOLD_MS 10000
#define WAKE_MAX_MS 90000
#define PULLED_MARKER "/tmp/onvif_events_pulled"
#define ALARM_DIR "/tmp/onvif_notify_server"
#define ALARM_FILE ALARM_DIR "/motion_alarm"

static const char *const kinds[] = {"person", "face", "motion"};

static uint32_t le16(const unsigned char *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }

static uint32_t le32(const unsigned char *p) { return le16(p) | le16(p + 2) << 16; }

static long long monotonic_ms(void) {
    /* The stock kernel answers glibc's clock_gettime64 without writing a
     * time (see rtsp_server.c), so use the ARM time32 syscall. */
    struct {
        int32_t tv_sec;
        int32_t tv_nsec;
    } ts;

    if (syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &ts) < 0)
        return -1;
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void log_line(const char *format, ...) __attribute__((format(printf, 1, 2)));

static void log_line(const char *format, ...) {
    time_t now = time(NULL); /* wrapped, see ak3918_time.c */
    struct tm tm;
    char stamp[32] = "";
    va_list args;

    if (now != (time_t)-1 && gmtime_r(&now, &tm) != NULL)
        strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%SZ", &tm);
    printf("[%s] ", stamp);
    va_start(args, format);
    vprintf(format, args);
    va_end(args);
    putchar('\n');
}

static int capture_open(void) {
    /* Keep incoming TCP segments from port 5002 whose payload starts with a
     * fragment header ("hh") followed by a 0x1000/0x16 message; video and
     * audio never reach user space. The loopback's outgoing copy is dropped. */
    static struct sock_filter code[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (uint32_t)(SKF_AD_OFF + SKF_AD_PKTTYPE)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, PACKET_OUTGOING, 17, 0),
        BPF_STMT(BPF_LD | BPF_B | BPF_ABS, 9),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, IPPROTO_TCP, 0, 15),
        BPF_STMT(BPF_LD | BPF_H | BPF_ABS, 6),
        BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, 0x3fff, 13, 0),
        BPF_STMT(BPF_LDX | BPF_B | BPF_MSH, 0),
        BPF_STMT(BPF_LD | BPF_H | BPF_IND, 0),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, MEDIA_PORT, 0, 10),
        /* X += TCP header length, so X points at the TCP payload. */
        BPF_STMT(BPF_LD | BPF_B | BPF_IND, 12),
        BPF_STMT(BPF_ALU | BPF_AND | BPF_K, 0xf0),
        BPF_STMT(BPF_ALU | BPF_RSH | BPF_K, 2),
        BPF_STMT(BPF_ALU | BPF_ADD | BPF_X, 0),
        BPF_STMT(BPF_MISC | BPF_TAX, 0),
        BPF_STMT(BPF_LD | BPF_H | BPF_IND, 0),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0x6868, 0, 4),
        BPF_STMT(BPF_LD | BPF_W | BPF_IND, FRAGMENT_HEADER + 4),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0x00101600, 0, 2),
        BPF_STMT(BPF_RET | BPF_K, CAPTURE_MAX),
        BPF_STMT(BPF_RET | BPF_K, 0),
        BPF_STMT(BPF_RET | BPF_K, 0),
    };
    struct sock_fprog prog = {sizeof(code) / sizeof(code[0]), code};
    struct sockaddr_ll addr;
    struct timeval tv = {1, 0};
    /* Protocol 0 receives nothing until bind, so no packet skips the filter. */
    int fd = socket(AF_PACKET, SOCK_DGRAM, 0);

    if (fd < 0) {
        perror("loopback capture");
        return -1;
    }
    if (setsockopt(fd, SOL_SOCKET, SO_ATTACH_FILTER, &prog, sizeof(prog)) < 0) {
        perror("attach filter");
        close(fd);
        return -1;
    }
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    memset(&addr, 0, sizeof(addr));
    addr.sll_family = AF_PACKET;
    addr.sll_protocol = htons(ETH_P_IP);
    addr.sll_ifindex = (int)if_nametoindex("lo");
    if (addr.sll_ifindex == 0 || bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind lo");
        close(fd);
        return -1;
    }
    return fd;
}

/* Returns the TCP payload of a captured IPv4 packet, or NULL. */
static const unsigned char *tcp_payload(const unsigned char *packet, size_t length, size_t *size) {
    size_t ip_header, tcp_header, total;

    if (length < 20 || (packet[0] >> 4) != 4)
        return NULL;
    ip_header = (size_t)(packet[0] & 0x0f) * 4;
    total = (size_t)packet[2] << 8 | packet[3];
    if (total < length)
        length = total;
    if (ip_header < 20 || length < ip_header + 20)
        return NULL;
    tcp_header = (size_t)(packet[ip_header + 12] >> 4) * 4;
    if (tcp_header < 20 || length < ip_header + tcp_header)
        return NULL;
    *size = length - ip_header - tcp_header;
    return packet + ip_header + tcp_header;
}

/* Returns the first detected box, or -1 when the message holds none. */
static int first_box(const unsigned char *payload, size_t size) {
    const unsigned char *message = payload + FRAGMENT_HEADER;
    uint32_t count;

    if (size < FRAGMENT_HEADER + DETECTION_LENGTH || le32(payload + 6) != DETECTION_LENGTH ||
        le16(payload + 10) != 1 || le16(payload + 12) != 1 ||
        le16(payload + 14) != DETECTION_LENGTH || le16(message + 4) != 0x1000 ||
        le16(message + 6) != 0x16)
        return -1;
    count = le32(message + 8);
    if (count > BOX_MAX)
        count = BOX_MAX;
    for (uint32_t i = 0; i < count; i++) {
        if (message[12 + i * BOX_SIZE] <= 2)
            return (int)i;
    }
    return -1;
}

static void set_alarm(int on) {
    if (on) {
        int fd = open(ALARM_FILE, O_CREAT | O_WRONLY, 0644);

        if (fd >= 0)
            close(fd);
        else
            perror(ALARM_FILE);
    } else if (unlink(ALARM_FILE) < 0 && errno != ENOENT) {
        perror(ALARM_FILE);
    }
}

int main(int argc, char **argv) {
    static unsigned char packet[CAPTURE_MAX];
    long long until = 0;         /* hold after the last detection */
    long long pull_until = 0;    /* while a wake event waits to be pulled */
    int wake = argc == 2 && strcmp(argv[1], "--wake") == 0;
    int active = 0;
    int fd;

    if (argc != 1 && !wake) {
        fprintf(stderr, "Usage: %s [--wake]\n", argv[0]);
        return 2;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir(ALARM_DIR, 0755);
    set_alarm(0);
    fd = capture_open();
    if (fd < 0)
        return 1;
    log_line("watching 127.0.0.1:%d for detections", MEDIA_PORT);
    if (wake) {
        long long now = monotonic_ms();

        unlink(PULLED_MARKER);
        pull_until = (now < 0 ? 0 : now) + WAKE_MAX_MS;
        set_alarm(1);
        active = 1;
        log_line("motion-on pir wake");
    }

    for (;;) {
        ssize_t n = recv(fd, packet, sizeof(packet), 0);
        long long now = monotonic_ms();
        const unsigned char *payload;
        size_t size;
        int box;

        if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            perror("recv");
            sleep(1);
        }
        if (now < 0) {
            perror("monotonic clock");
            sleep(1);
            continue;
        }
        if (n > 0 && (payload = tcp_payload(packet, (size_t)n, &size)) != NULL &&
            (box = first_box(payload, size)) >= 0) {
            const unsigned char *b = payload + FRAGMENT_HEADER + 12 + box * BOX_SIZE;

            if (!active) {
                set_alarm(1);
                active = 1;
                log_line("motion-on %s %u,%u-%u,%u", kinds[b[0]], (unsigned)le32(b + 1),
                         (unsigned)le32(b + 5), (unsigned)le32(b + 9), (unsigned)le32(b + 13));
            }
            until = now + HOLD_MS;
        }
        if (pull_until) {
            /* onvif_cgi_httpd creates the marker once a pull returned the event. */
            if (access(PULLED_MARKER, F_OK) == 0) {
                log_line("motion event pulled by an ONVIF client");
                pull_until = 0;
                if (until < now + HOLD_MS)
                    until = now + HOLD_MS;
            } else if (now >= pull_until) {
                log_line("no ONVIF client pulled the motion event");
                pull_until = 0;
            }
        }
        if (active && !pull_until && now >= until) {
            set_alarm(0);
            active = 0;
            log_line("motion-off");
        }
    }
}
