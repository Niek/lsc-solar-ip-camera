#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#ifndef ISP20_PORT
#define ISP20_PORT 8765
#endif

static int read_exact(int fd, void *b, size_t remaining)
{
    unsigned char *p = b;
    while (remaining > 0) {
        ssize_t size = recv(fd, p, remaining, 0);
        if (size <= 0)
            return -1;
        p += size;
        remaining -= (size_t)size;
    }
    return 0;
}

int main(void)
{
    static unsigned char profile[1852];
    const unsigned char request[] = {20,0,0,0,0,0};
    unsigned char response[10];
    const struct timeval timeout = {3,0};
    const struct sockaddr_in local = {
        .sin_family = AF_INET, .sin_port = htons(ISP20_PORT),
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
    };
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return 2;
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) ||
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) ||
        connect(fd, (const struct sockaddr *)&local, sizeof(local)) ||
        send(fd, request, sizeof(request), MSG_NOSIGNAL) != sizeof(request) ||
        read_exact(fd, response, sizeof(response))) {
        perror("read-only stock ISP module 20 exchange");
        close(fd);
        return 3;
    }
    const unsigned char expected[] = {20,0,1,0,0,0,0x3c,0x07,0,0};
    for (unsigned int i = 0; i < sizeof(expected); ++i) {
        if (expected[i] != response[i]) {
            fprintf(stderr, "unexpected stock ISP GET header at byte %u\n", i);
            close(fd);
            return 4;
        }
    }
    int result = read_exact(fd, profile, sizeof(profile));
    close(fd);
    if (result || profile[0] != 20 || profile[1] ||
        profile[2] != 0x3c || profile[3] != 7)
        return 5;
    return write(STDOUT_FILENO, profile, sizeof(profile)) == sizeof(profile) ? 0 : 6;
}
