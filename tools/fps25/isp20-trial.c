#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#ifndef ISP20_PORT
#define ISP20_PORT 8765
#endif

enum {SIZE = 1852, FPS = 1828, FLOOR = 2500, TEST_SECONDS = 77};
#ifdef TEST_WINDOW
#define WINDOW TEST_WINDOW
#define MIN_KEEP_MS 1000
#else
#define WINDOW TEST_SECONDS
#define MIN_KEEP_MS 60000
#endif
static volatile sig_atomic_t interrupted;
static void handle_stop(int sig) { interrupted = sig; }

static int transfer(int fd, void *b, size_t remaining, int transmit)
{
    unsigned char *p = b;
    while (remaining) {
        ssize_t size = transmit ? send(fd,p,remaining,MSG_NOSIGNAL) : recv(fd,p,remaining,0);
        if (size <= 0)
            return -1;
        p += size;
        remaining -= (size_t)size;
    }
    return 0;
}

static int command(int set, unsigned char body[SIZE], int32_t *status)
{
    const struct sockaddr_in local = {
        .sin_family = AF_INET, .sin_port = htons(ISP20_PORT),
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
    };
    const struct timeval timeout = {3,0};
    unsigned char header[10] = {20,0,set ? 2 : 0,0,0,0,0x3c,0x07,0,0};
    const unsigned char expected[10] = {20,0,set ? 3 : 1,0,0,0,set ? 4 : 0x3c,set ? 0 : 7,0,0};
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    int result = setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout)) ||
                 setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof(timeout)) ||
                 connect(fd,(const struct sockaddr *)&local,sizeof(local));
    if (!result)
        result = transfer(fd,header,set ? sizeof(header) : 6,1);
    if (!result && set)
        result = transfer(fd,body,SIZE,1);
    if (!result)
        result = transfer(fd,header,sizeof(header),0) || memcmp(header,expected,sizeof(header));
    if (!result)
        result = transfer(fd,set ? (void *)status : body,set ? sizeof(*status) : SIZE,0);
    close(fd);
    return result;
}

static int memory_ok(const char *phase)
{
    FILE *f = fopen("/proc/meminfo","r");
    char line[128];
    int available = -1;
    if (!f) {
        printf("stop phase=%s reason=memory-unavailable errno=%d\n", phase, errno);
        return 0;
    }
    while (fgets(line,sizeof(line),f)) {
        if (sscanf(line,"MemAvailable: %d",&available) == 1)
            break;
    }
    fclose(f);
    if (available < 0)
        printf("stop phase=%s reason=memory-unavailable\n", phase);
    else if (available < FLOOR)
        printf("stop phase=%s reason=memory-limit available=%d minimum=%d\n",
               phase, available, FLOOR);
    return available >= FLOOR;
}

static int64_t monotonic_ms(void)
{
    FILE *f = fopen("/proc/uptime", "r");
    if (!f)
        return -1;
    char line[64];
    unsigned seconds, hundredths;
    int digits = 0;
    int ok = fgets(line, sizeof(line), f) &&
             sscanf(line, "%u.%2u%n", &seconds, &hundredths, &digits) == 2 &&
             digits >= 4 && line[digits - 3] == '.' && line[digits] == ' ';
    fclose(f);
    if (!ok) {
        errno = EINVAL;
        return -1;
    }
    return (int64_t)seconds * 1000 + hundredths * 10;
}

enum readback_state { PROFILE_MATCH, PROFILE_MISMATCH, PROFILE_TRANSPORT };

static enum readback_state readback(const unsigned char wanted[SIZE])
{
    unsigned char actual[SIZE];
    if (command(0, actual, NULL) != 0)
        return PROFILE_TRANSPORT;
    return memcmp(actual, wanted, SIZE) == 0 ? PROFILE_MATCH : PROFILE_MISMATCH;
}

static int verify_profile(const unsigned char wanted[SIZE], const char *phase)
{
    enum readback_state state = readback(wanted);
    if (state == PROFILE_MATCH)
        return 1;
    printf("stop phase=%s reason=%s\n", phase,
           state == PROFILE_TRANSPORT ? "readback-transport" : "readback-mismatch");
    return 0;
}

static int guard_active(const char *phase)
{
    if (interrupted) {
        printf("stop phase=%s reason=signal signal=%d\n", phase, (int)interrupted);
        return 0;
    }
    return memory_ok(phase);
}

static int64_t elapsed_ms(int64_t started, const char *phase)
{
    int64_t now = monotonic_ms();
    if (now < 0) {
        printf("stop phase=%s reason=clock-error errno=%d\n", phase, errno);
        return -1;
    }
    if (now < started) {
        printf("stop phase=%s reason=clock-backward\n", phase);
        return -1;
    }
    int64_t elapsed = now - started;
    if (elapsed >= WINDOW * 1000) {
        printf("stop phase=%s reason=deadline elapsed_ms=%lld\n", phase, (long long)elapsed);
        return -1;
    }
    return elapsed;
}

static int await_decision(const unsigned char candidate[SIZE])
{
    int64_t started = monotonic_ms();
    if (started < 0) {
        printf("stop phase=wait reason=clock-error errno=%d\n", errno);
        return 0;
    }
    struct pollfd control = {.fd = STDIN_FILENO, .events = POLLIN};
    while (guard_active("wait")) {
        int64_t elapsed = elapsed_ms(started, "wait");
        if (elapsed < 0)
            return 0;
        int remaining = WINDOW * 1000 - (int)elapsed;
        int ready = poll(&control, 1, remaining < 1000 ? remaining : 1000);
        if (ready == 0 || (ready < 0 && errno == EINTR))
            continue;
        if (ready < 0) {
            printf("stop phase=wait reason=poll-error errno=%d\n", errno);
            return 0;
        }
        if (control.revents & (POLLERR | POLLNVAL)) {
            printf("stop phase=wait reason=control-error revents=0x%x\n", (unsigned)control.revents);
            return 0;
        }
        if (control.revents & POLLHUP) {
            printf("stop phase=wait reason=control-disconnect revents=0x%x\n", (unsigned)control.revents);
            return 0;
        }
        if (!(control.revents & POLLIN)) {
            printf("stop phase=wait reason=control-event revents=0x%x\n", (unsigned)control.revents);
            return 0;
        }
        unsigned char decision;
        ssize_t size = read(STDIN_FILENO, &decision, 1);
        if (size < 0 && errno == EINTR)
            continue;
        if (size < 0) {
            printf("stop phase=wait reason=control-read-error errno=%d\n", errno);
            return 0;
        }
        if (size == 0) {
            puts("stop phase=wait reason=control-eof");
            return 0;
        }
        if (decision != 'K') {
            puts(decision == 'R' ? "stop phase=wait reason=host-restore"
                                 : "stop phase=wait reason=invalid-control-byte");
            return 0;
        }
        elapsed = elapsed_ms(started, "keep");
        if (elapsed < 0)
            return 0;
        if (elapsed < MIN_KEEP_MS) {
            printf("stop phase=keep reason=premature elapsed_ms=%lld\n", (long long)elapsed);
            return 0;
        }
        if (!guard_active("keep") || !verify_profile(candidate, "keep") ||
            !guard_active("keep") || elapsed_ms(started, "keep") < 0)
            return 0;
        puts("keep confirmed");
        return 1;
    }
    return 0;
}

static void print_footprint(const char *file, const char *prefix)
{
    FILE *f = fopen(file, "r");
    char line[128];
    if (!f)
        return;
    size_t start = strlen(prefix);
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, prefix, start) == 0) {
            fputs(line, stdout);
            break;
        }
    }
    fclose(f);
}

int main(int argc, char **argv)
{
    int restore_only = argc == 2 && strcmp(argv[1],"--restore") == 0;
    int footprint_only = argc == 2 && strcmp(argv[1],"--footprint") == 0;
    if (argc != 1 && !restore_only && !footprint_only)
        return 2;
    unsigned char saved[SIZE], candidate[SIZE];
    const unsigned char header[4] = {20,0,0x3c,0x07};
    const int32_t fields[] = {25,1354,12,25,1354,12};
    int32_t previous[6], status;
    const struct sigaction action = {.sa_handler = handle_stop};
    setvbuf(stdin,NULL,_IONBF,0);
    setvbuf(stdout,NULL,_IOLBF,0);
    if (fread(saved,1,SIZE,stdin) != SIZE || memcmp(saved,header,sizeof(header)))
        return 2;
    memcpy(previous,saved+FPS,sizeof(previous));
    if (previous[0] != previous[3] || (previous[0] != 10 && previous[0] != 15)
        || previous[1] != previous[4] || previous[1] != (previous[0] == 10 ? 3399 : 2266)
        || previous[2] != 12 || previous[5] != 12)
        return 2;
    memcpy(candidate,saved,SIZE);
    memcpy(candidate+FPS,fields,sizeof(fields));
    if (footprint_only) {
        if (!verify_profile(saved, "footprint") || !guard_active("footprint"))
            return 3;
        for (int i = 0; i < 4; ++i) {
            print_footprint("/proc/self/status", "VmRSS:");
            print_footprint("/proc/self/status", "RssAnon:");
            print_footprint("/proc/self/status", "VmHWM:");
            print_footprint("/proc/meminfo", "MemAvailable:");
            if (!guard_active("footprint"))
                return 3;
            if (i < 3)
                sleep(1);
        }
        return verify_profile(saved, "footprint") ? 0 : 3;
    }
    if (restore_only) {
        if (readback(saved) == PROFILE_MATCH) {
            puts("original profile already present");
            return 0;
        }
        if (!verify_profile(candidate, "restore-check"))
            return 3;
        goto restore;
    }
    if (!memory_ok("before-apply") || !verify_profile(saved, "before-apply"))
        return 3;
    if (monotonic_ms() < 0) {
        printf("stop phase=before-apply reason=clock-error errno=%d\n", errno);
        return 3;
    }
    if (sigaction(SIGINT,&action,NULL) || sigaction(SIGTERM,&action,NULL)
        || sigaction(SIGHUP,&action,NULL) || signal(SIGPIPE,SIG_IGN) == SIG_ERR) {
        printf("stop phase=before-apply reason=signal-setup errno=%d\n", errno);
        return 3;
    }
    status = 0;
    int ack = command(1,candidate,&status);
    printf("apply transport=%d status=%d\n",ack,status);
    if (guard_active("applied") && verify_profile(candidate, "applied")) {
        puts("applied readback matched");
        if (await_decision(candidate))
            return 0;
    }
restore:
    status = 0;
    int restore = command(1,saved,&status);
    printf("restore transport=%d status=%d\n",restore,status);
    if (!verify_profile(saved, "restored")) {
        puts("restore readback mismatch");
        return 4;
    }
    puts("restore readback matched");
    return 0;
}
