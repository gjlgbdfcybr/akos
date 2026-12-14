#include "net.h"
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef OBSERVER
#define OBSERVER 0
#endif

static char token[33], session[33];

static void reply(int fd, const char *kind, int value) {
    char packet[160];
    snprintf(packet, sizeof(packet), "%s %s %s %d", kind, token, session, value);
    send_packet(fd, NULL, packet);
}

int main(int argc, char **argv) {
    int expected = 4, id = 0;
    const char *role = "PERSON";
    if (OBSERVER) { expected = 3; role = "WATCH"; }
    if (argc != expected) {
        fprintf(stderr, "Usage: %s IP PORT", argv[0]);
        if (!OBSERVER) fprintf(stderr, " PERSON_ID");
        fprintf(stderr, "\n");
        return 1;
    }
    if (!OBSERVER && !number(argv[3], 1, 2147483647, &id)) return 1;
    setup_signals();
    if (!make_token(token)) { perror("Session token"); return 1; }
    int fd = open_socket(argv[1], argv[2], false);
    if (fd < 0) { perror("UDP socket"); return 1; }
    long long heard = now_ms(), sent = 0, ending = 0;
    int last_sequence = 0, command = 0, result = 0;
    while (!stopped) {
        long long now = now_ms();
        if (ending && now >= ending) break;
        if (!ending && now - heard >= 8000) {
            fprintf(stderr, "Server unavailable or registration rejected\n");
            result = 1;
            break;
        }
        if (now - sent >= 250 && !ending) {
            if (!session[0]) {
                char packet[128];
                snprintf(packet, sizeof(packet), "H %s %s %d", token, role, id);
                send_packet(fd, NULL, packet);
            } else {
                reply(fd, "P", 0);
                if (command) reply(fd, "C", command);
            }
            sent = now;
        }
        struct pollfd item = {fd, POLLIN, 0};
        int ready = poll(&item, 1, 50);
        if (ready < 0) {
            if (errno == EINTR) continue;
            result = 1;
            break;
        }
        if (item.revents & POLLERR) {
            char discard[PACKET_SIZE];
            recv(fd, discard, sizeof(discard), 0);
        }
        if (!(item.revents & POLLIN)) continue;
        char packet[PACKET_SIZE];
        ssize_t size = recv(fd, packet, sizeof(packet), MSG_TRUNC);
        if (size <= 0 || size >= (ssize_t)sizeof(packet) || memchr(packet, 0, (size_t)size)) continue;
        packet[size] = 0;
        char kind[8], received_token[33], received_session[33];
        int offset = 0;
        if (sscanf(packet, "%7s %32s %32s %n", kind, received_token, received_session, &offset) != 3) continue;
        if (strcmp(token, received_token) != 0 || strlen(received_session) != 32) continue;
        if (!session[0] && strcmp(kind, "W") == 0) strcpy(session, received_session);
        if (strcmp(session, received_session) != 0) continue;
        heard = now_ms();
        if (strcmp(kind, "D") != 0) continue;
        char sequence_text[32];
        int used = 0, sequence;
        if (sscanf(packet + offset, "%31s %n", sequence_text, &used) != 1 ||
            !number(sequence_text, 1, 2147483647, &sequence)) continue;
        if (sequence <= last_sequence) { reply(fd, "A", sequence); continue; }
        if (sequence != last_sequence + 1) continue;
        char *line = packet + offset + used;
        line[strcspn(line, "\r\n")] = 0;
        printf("%s\n", line);
        fflush(stdout);
        if (!OBSERVER && strncmp(line, "COMMAND ", 8) == 0) {
            char command_text[32], action[16], extra;
            int value;
            if (sscanf(line + 8, "%31s %15s %c", command_text, action, &extra) != 2 ||
                !number(command_text, 1, 2147483647, &value) ||
                (strcmp(action, "BOARD") != 0 && strcmp(action, "EXIT") != 0)) {
                result = 1;
                break;
            }
            command = value;
            reply(fd, "C", command);
        }
        if (!ending && (strcmp(line, "DONE") == 0 || strcmp(line, "STOP") == 0)) ending = now_ms() + 1000;
        last_sequence = sequence;
        reply(fd, "A", sequence);
    }
    if (session[0]) reply(fd, "B", 0);
    close(fd);
    return result;
}
