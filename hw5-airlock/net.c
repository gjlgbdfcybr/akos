#include "net.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

volatile sig_atomic_t stopped;

static void stop_handler(int value) {
    (void)value;
    stopped = 1;
}

void setup_signals(void) {
    struct sigaction action = {0};
    action.sa_handler = stop_handler;
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);
}

long long now_ms(void) {
    struct timespec value;
    clock_gettime(CLOCK_MONOTONIC, &value);
    return (long long)value.tv_sec * 1000 + value.tv_nsec / 1000000;
}

bool number(const char *text, int minimum, int maximum, int *value) {
    char *end;
    errno = 0;
    long parsed = strtol(text, &end, 10);
    if (errno || end == text || *end || parsed < minimum || parsed > maximum) return false;
    *value = (int)parsed;
    return true;
}

bool make_token(char token[33]) {
    unsigned char bytes[16];
    size_t used = 0;
    while (used < sizeof(bytes)) {
        ssize_t size = getrandom(bytes + used, sizeof(bytes) - used, 0);
        if (size < 0 && errno == EINTR) continue;
        if (size <= 0) return false;
        used += (size_t)size;
    }
    const char *hex = "0123456789abcdef";
    for (int i = 0; i < 16; i++) {
        token[i * 2] = hex[bytes[i] >> 4];
        token[i * 2 + 1] = hex[bytes[i] & 15];
    }
    token[32] = '\0';
    return true;
}

bool parse_address(const char *ip, const char *port, struct sockaddr_in *address) {
    int value;
    memset(address, 0, sizeof(*address));
    address->sin_family = AF_INET;
    if (!number(port, 1, 65535, &value)) return false;
    address->sin_port = htons((unsigned short)value);
    return inet_pton(AF_INET, ip, &address->sin_addr) == 1;
}

int open_socket(const char *ip, const char *port, bool server) {
    struct sockaddr_in address;
    if (!parse_address(ip, port, &address)) { errno = EINVAL; return -1; }
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    if (fcntl(fd, F_SETFL, O_NONBLOCK) < 0) { close(fd); return -1; }
    int result;
    if (server) result = bind(fd, (struct sockaddr *)&address, sizeof(address));
    else result = connect(fd, (struct sockaddr *)&address, sizeof(address));
    if (result < 0) { close(fd); return -1; }
    return fd;
}

bool send_packet(int fd, const struct sockaddr_in *address, const char *packet) {
    size_t size = strlen(packet);
    ssize_t sent;
    if (address) sent = sendto(fd, packet, size, 0, (const struct sockaddr *)address, sizeof(*address));
    else sent = send(fd, packet, size, 0);
    return sent == (ssize_t)size;
}
